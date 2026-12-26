/*
 * render.c -- GLES2 drawing of cached cells.
 *
 * Areas: each cell keeps its polygons as triangle fans. For one style layer
 * all fans of all visible cells are drawn into the stencil buffer (front
 * faces increment, back faces decrement: the non-zero fill rule), then one
 * full-screen quad paints the layer colour where the stencil is non-zero and
 * clears it again. Concave polygons and polygons with many points cost no
 * CPU triangulation.
 *
 * Lines: every segment is a quad whose corners are pushed out in the vertex
 * shader by half the line width, so widths stay in pixels at any scale.
 */

#include "render.h"
#include "style.h"
#include "navlog.h"
#include "gl_inc.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "tiles.h"

static GLuint g_prog_poly, g_prog_line, g_quad;
static GLint  u_poly_off, u_poly_m, u_poly_color;
static GLint  u_line_off, u_line_m, u_line_hw, u_line_color;
static int    g_stencil;

static const char *k_vs_poly =
    "attribute vec2 a_pos;\n"
    "uniform vec2 u_off;\n"
    "uniform mat3 u_m;\n"
    "void main() { vec3 r = u_m * vec3(a_pos + u_off, 1.0); gl_Position = vec4(r.x, r.y, 0.0, r.z); }\n";

static const char *k_vs_line =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_ext;\n"
    "uniform vec2 u_off;\n"
    "uniform mat3 u_m;\n"
    "uniform float u_hw;\n"
    "void main() {\n"
    "  vec2 p = a_pos + a_ext * u_hw;\n"
    "  vec3 r = u_m * vec3(p + u_off, 1.0);\n"
    "  gl_Position = vec4(r.x, r.y, 0.0, r.z);\n"
    "}\n";

static const char *k_fs =
    "precision mediump float;\n"
    "uniform vec4 u_color;\n"
    "void main() { gl_FragColor = u_color; }\n";

double cam_zoom(const camera_t *c) { return log(MPP_Z0 / c->mpp) / log(2.0); }
void   cam_set_zoom(camera_t *c, double z) { c->mpp = MPP_Z0 / pow(2.0, z); }

/*
 * Projection. q = rotate(world - look-at) / mpp gives pixels with the
 * bearing up; then the ground plane is tilted away from the eye, which sits
 * D pixels in front of the screen:
 *   X = D qx,  Y = (D cos t - oy sin t) qy - oy D,  W = D + sin t qy
 * and the screen point is (X/W, Y/W) pixels from the centre (y up).
 */
#define CAM_EYE 1.2                      /* eye distance in screen heights */

static void cam_parts(const camera_t *c, double *cs, double *sn, double *st, double *ct, double *D)
{
    double b = c->bearing * M_PI / 180.0, t = c->tilt * M_PI / 180.0;
    *cs = cos(b); *sn = sin(b);
    *st = sin(t); *ct = cos(t);
    *D = CAM_EYE * (c->persp_h > 0 ? c->persp_h : c->h);
}

void cam_matrix(const camera_t *c, float m[9])
{
    double cs, sn, st, ct, D, K, ax = 2.0 / c->w, ay = 2.0 / c->h, im = 1.0 / c->mpp;
    cam_parts(c, &cs, &sn, &st, &ct, &D);
    K = D * ct - c->ofs_y * st;
    {
        /* rows of X, Y, W as functions of (dx, dy, 1); the picture shift
         * pp adds pp_x W to X and takes pp_y W from Y (pixels, y down) */
        double Wr[3] = { st * sn * im, st * cs * im, D };
        double Xr[3] = { D * cs * im, -D * sn * im, 0 };
        double Yr[3] = { K * sn * im, K * cs * im, -c->ofs_y * D };
        int k;
        for (k = 0; k < 3; k++) {
            m[3 * k]     = (float)(ax * (Xr[k] + c->pp_x * Wr[k]));
            m[3 * k + 1] = (float)(ay * (Yr[k] - c->pp_y * Wr[k]));
            m[3 * k + 2] = (float)Wr[k];
        }
    }
}

int cam_project(const camera_t *c, double x, double y, float *sx, float *sy)
{
    double cs, sn, st, ct, D, dx = x - c->cx, dy = y - c->cy, qx, qy, W;
    cam_parts(c, &cs, &sn, &st, &ct, &D);
    qx = (cs * dx - sn * dy) / c->mpp;
    qy = (sn * dx + cs * dy) / c->mpp;
    W = D + st * qy;
    if (W < D * 0.05) { *sx = -1e5f; *sy = -1e5f; return 0; }
    *sx = (float)(c->w * 0.5 + c->pp_x + D * qx / W);
    *sy = (float)(c->h * 0.5 + c->pp_y - ((D * ct - c->ofs_y * st) * qy - c->ofs_y * D) / W);
    return 1;
}

void cam_unproject(const camera_t *c, double sx, double sy, double *x, double *y)
{
    double cs, sn, st, ct, D, K, px = sx - c->w * 0.5 - c->pp_x, py = c->h * 0.5 + c->pp_y - sy, den, qy, qx, W;
    cam_parts(c, &cs, &sn, &st, &ct, &D);
    K = D * ct - c->ofs_y * st;
    den = K - py * st;
    if (den < K * 0.08) den = K * 0.08;        /* at / above the horizon */
    qy = D * (c->ofs_y + py) / den;
    W = D + st * qy;
    qx = px * W / D;
    *x = c->cx + (cs * qx + sn * qy) * c->mpp;
    *y = c->cy + (-sn * qx + cs * qy) * c->mpp;
}

void cam_view_bbox(const camera_t *c, double *x0, double *y0, double *x1, double *y1)
{
    static const double fx[8] = { 0, 0.5, 1, 1, 1, 0.5, 0, 0 }, fy[8] = { 0, 0, 0, 0.5, 1, 1, 1, 0.5 };
    int i;
    *x0 = *y0 = 1e30;
    *x1 = *y1 = -1e30;
    for (i = 0; i < 8; i++) {
        double x, y;
        cam_unproject(c, fx[i] * c->w, fy[i] * c->h, &x, &y);
        if (x < *x0) *x0 = x;
        if (y < *y0) *y0 = y;
        if (x > *x1) *x1 = x;
        if (y > *y1) *y1 = y;
    }
}

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        GLsizei n = 0;
        glGetShaderInfoLog(s, sizeof(log) - 1, &n, log);
        log[n > 0 ? n : 0] = '\0';
        navlog("GL: shader compile failed: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_prog(const char *vs, const char *fs, int line)
{
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs), p;
    GLint ok = 0;
    if (!v || !f) return 0;
    p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "a_pos");
    if (line) glBindAttribLocation(p, 1, "a_ext");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        GLsizei n = 0;
        glGetProgramInfoLog(p, sizeof(log) - 1, &n, log);
        log[n > 0 ? n : 0] = '\0';
        navlog("GL: program link failed: %s", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

int render_init(int has_stencil)
{
    static const float quad[] = { -1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1 };
    GLint sbits = 0;

    navlog("GL: vendor '%s' renderer '%s' version '%s'",
           (const char *)glGetString(GL_VENDOR), (const char *)glGetString(GL_RENDERER),
           (const char *)glGetString(GL_VERSION));
    {
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        navlog("GL: extensions: %.900s", ext ? ext : "(none)");
    }
    glGetIntegerv(GL_STENCIL_BITS, &sbits);
    g_stencil = has_stencil && sbits > 0;
    navlog("GL: stencil bits %d -> area fill %s", (int)sbits,
           g_stencil ? "stencil (exact)" : "plain fans (concave areas may look wrong)");

    g_prog_poly = link_prog(k_vs_poly, k_fs, 0);
    g_prog_line = link_prog(k_vs_line, k_fs, 1);
    if (!g_prog_poly || !g_prog_line) return -1;
    u_poly_off = glGetUniformLocation(g_prog_poly, "u_off");
    u_poly_m = glGetUniformLocation(g_prog_poly, "u_m");
    u_poly_color = glGetUniformLocation(g_prog_poly, "u_color");
    u_line_off = glGetUniformLocation(g_prog_line, "u_off");
    u_line_m = glGetUniformLocation(g_prog_line, "u_m");
    u_line_hw = glGetUniformLocation(g_prog_line, "u_hw");
    u_line_color = glGetUniformLocation(g_prog_line, "u_color");

    glGenBuffers(1, &g_quad);
    glBindBuffer(GL_ARRAY_BUFFER, g_quad);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_DITHER);
    return glGetError() == GL_NO_ERROR ? 0 : -1;
}

void render_shutdown(void)
{
    if (g_quad) glDeleteBuffers(1, &g_quad);
    if (g_prog_poly) glDeleteProgram(g_prog_poly);
    if (g_prog_line) glDeleteProgram(g_prog_line);
    g_quad = g_prog_poly = g_prog_line = 0;
}

static void set_color(GLint loc, uint32_t rgb)
{
    glUniform4f(loc, ((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f, 1.0f);
}

void render_frame(const camera_t *cam, tile_t **tiles, int n, render_stats_t *st)
{
    const float zoom = (float)cam_zoom(cam);
    static const float ident[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    float cm[9];
    const uint32_t bg = style_background();
    long long t0 = navlog_now_ms();
    int li, i, draws = 0;
    long vd = 0, vl = 0;

    for (i = 0; i < n; i++) {
        int g;
        for (g = 0; g < STYLE_MAX_GROUPS; g++) vl += tiles[i]->cnt[g];
    }
    glViewport(0, 0, cam->w, cam->h);
    glClearColor(((bg >> 16) & 255) / 255.0f, ((bg >> 8) & 255) / 255.0f, (bg & 255) / 255.0f, 1.0f);
    glClearStencil(0);
    glStencilMask(0xFF);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnableVertexAttribArray(0);
    cam_matrix(cam, cm);

    for (li = 0; li < g_style_nlayers; li++) {
        const style_layer_t *L = &g_style_layers[li];
        const int g = L->group;
        int any = 0;

        if (zoom < L->zmin) continue;
        for (i = 0; i < n; i++) if (tiles[i]->cnt[g]) { any = 1; break; }
        if (!any) continue;

        if (L->pass == PASS_FILL) {
            glUseProgram(g_prog_poly);
            glUniformMatrix3fv(u_poly_m, 1, GL_FALSE, cm);
            glDisableVertexAttribArray(1);
            if (g_stencil) {
                glEnable(GL_STENCIL_TEST);
                glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
                glStencilFunc(GL_ALWAYS, 0, 0xFF);
                glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR_WRAP);
                glStencilOpSeparate(GL_BACK, GL_KEEP, GL_KEEP, GL_DECR_WRAP);
            } else {
                set_color(u_poly_color, style_color(L, zoom));
            }
            for (i = 0; i < n; i++) {
                const tile_t *t = tiles[i];
                if (!t->cnt[g]) continue;
                glBindBuffer(GL_ARRAY_BUFFER, t->vbo);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(vtx_poly_t),
                                      (const void *)(size_t)t->boff[g]);
                glUniform2f(u_poly_off, (float)(t->ox - cam->cx), (float)(t->oy - cam->cy));
                glDrawArrays(GL_TRIANGLES, 0, (GLsizei)t->cnt[g]);
                draws++;
                vd += t->cnt[g];
            }
            if (g_stencil) {
                /* paint only where this layer's areas can be: the projected
                 * extent of its geometry (often a small part of the screen) */
                int sx0 = cam->w, sy0 = cam->h, sx1 = 0, sy1 = 0, full = 0;
                for (i = 0; i < n && !full; i++) {
                    const tile_t *t = tiles[i];
                    const float *b = t->gbox[g];
                    int c;
                    if (!t->cnt[g]) continue;
                    for (c = 0; c < 4; c++) {
                        float px, py;
                        double wx = t->ox + (c & 1 ? b[2] : b[0]), wy = t->oy + (c & 2 ? b[3] : b[1]);
                        if (!cam_project(cam, wx, wy, &px, &py)) { full = 1; break; }
                        if (px < sx0) sx0 = (int)floor(px);
                        if (py < sy0) sy0 = (int)floor(py);
                        if (px > sx1) sx1 = (int)ceil(px);
                        if (py > sy1) sy1 = (int)ceil(py);
                    }
                }
                if (full) { sx0 = 0; sy0 = 0; sx1 = cam->w; sy1 = cam->h; }
                if (sx0 < 0) sx0 = 0;
                if (sy0 < 0) sy0 = 0;
                if (sx1 > cam->w) sx1 = cam->w;
                if (sy1 > cam->h) sy1 = cam->h;
                glEnable(GL_SCISSOR_TEST);
                if (sx1 > sx0 && sy1 > sy0) glScissor(sx0, cam->h - sy1, sx1 - sx0, sy1 - sy0);
                else glScissor(0, 0, 0, 0);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glStencilFunc(GL_NOTEQUAL, 0, 0xFF);
                glStencilOp(GL_ZERO, GL_ZERO, GL_ZERO);
                set_color(u_poly_color, style_color(L, zoom));
                glUniformMatrix3fv(u_poly_m, 1, GL_FALSE, ident);
                glUniform2f(u_poly_off, 0.0f, 0.0f);
                glBindBuffer(GL_ARRAY_BUFFER, g_quad);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
                glDrawArrays(GL_TRIANGLES, 0, 6);
                glDisable(GL_STENCIL_TEST);
                glDisable(GL_SCISSOR_TEST);
                draws++;
            }
        } else {
            float w = style_line_width(L, zoom);
            if (L->pass == PASS_CASING) {
                const style_layer_t *F = &g_style_layers[L->fill_layer];
                if (zoom < F->zmin) continue;
            }
            glUseProgram(g_prog_line);
            glUniformMatrix3fv(u_line_m, 1, GL_FALSE, cm);
            glUniform1f(u_line_hw, (float)(0.5 * w * cam->mpp / LINE_EXT_SCALE));
            set_color(u_line_color, style_color(L, zoom));
            glEnableVertexAttribArray(1);
            for (i = 0; i < n; i++) {
                const tile_t *t = tiles[i];
                if (!t->cnt[g]) continue;
                glBindBuffer(GL_ARRAY_BUFFER, t->vbo);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(vtx_line_t),
                                      (const void *)(size_t)t->boff[g]);
                glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, sizeof(vtx_line_t),
                                      (const void *)(size_t)(t->boff[g] + 8));
                glUniform2f(u_line_off, (float)(t->ox - cam->cx), (float)(t->oy - cam->cy));
                glDrawArrays(GL_TRIANGLES, 0, (GLsizei)t->cnt[g]);
                draws++;
                vd += t->cnt[g];
            }
            glDisableVertexAttribArray(1);
        }
    }

    if (getenv("SYNCOSM_GROUPSTATS")) {          /* tests: vertices per group */
        int g;
        for (g = 0; g < STYLE_MAX_GROUPS; g++) {
            long c = 0;
            for (i = 0; i < n; i++) c += tiles[i]->cnt[g];
            if (c > 2000) fprintf(stderr, "group %2d %-16s %8ld verts\n", g, g < g_style_ngroups ? g_style_groups[g].name : "?", c);
        }
    }
    if (st) {
        st->draws = draws;
        st->tiles = n;
        st->verts_drawn = vd;
        st->verts_loaded = vl;
        st->ms = (double)(navlog_now_ms() - t0);
    }
}

/* arrow outline, pixels, pointing to +y (north), centre of rotation at 0,0 */
static const float k_arrow[4][2] = { { 0.0f, 19.0f }, { 13.0f, -13.0f }, { 0.0f, -5.0f }, { -13.0f, -13.0f } };

static void car_triangles(float *v, float scale, double heading, double mpp)
{
    /* two triangles: tip-right-notch, tip-notch-left */
    static const int idx[6] = { 0, 1, 2, 0, 2, 3 };
    double a = heading * 3.14159265358979323846 / 180.0;
    double ca = cos(a), sa = sin(a);
    int k;
    for (k = 0; k < 6; k++) {
        double px = k_arrow[idx[k]][0] * scale, py = k_arrow[idx[k]][1] * scale;
        /* rotate clockwise by the heading: north-up map, x east, y north */
        double rx = px * ca + py * sa, ry = -px * sa + py * ca;
        v[2 * k] = (float)(rx * mpp);
        v[2 * k + 1] = (float)(ry * mpp);
    }
}

void render_car(const camera_t *cam, double x, double y, double heading, int stale)
{
    static GLuint vbo;
    float v[24], cm[9];
    uint32_t fill, outline, grey;

    style_car_colors(&fill, &outline, &grey);
    car_triangles(v, 1.32f, heading, cam->mpp);         /* outline: same shape, bigger */
    car_triangles(v + 12, 1.0f, heading, cam->mpp);
    if (!vbo) glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_DYNAMIC_DRAW);
    glUseProgram(g_prog_poly);
    glDisable(GL_STENCIL_TEST);
    glEnableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    cam_matrix(cam, cm);
    glUniformMatrix3fv(u_poly_m, 1, GL_FALSE, cm);
    glUniform2f(u_poly_off, (float)(x - cam->cx), (float)(y - cam->cy));
    set_color(u_poly_color, outline & 0xFFFFFFu);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    set_color(u_poly_color, (stale ? grey : fill) & 0xFFFFFFu);
    glDrawArrays(GL_TRIANGLES, 6, 6);
}

/* ---------------------------------------------------------------- route */

static GLuint   g_route_vbo;
static int      g_route_nv;              /* vertices: 6 per piece */
static double   g_route_ox, g_route_oy;
static double  *g_route_pts;
static int      g_route_npts;

static void line_quad(vtx_line_t *v, double ax, double ay, double bx, double by)
{
    double dx = bx - ax, dy = by - ay, len = sqrt(dx * dx + dy * dy);
    float ux, uy, nx, ny;
    static const float sgn[6][2] = { { -1, 1 }, { -1, -1 }, { 1, 1 }, { 1, 1 }, { -1, -1 }, { 1, -1 } };
    int k;
    if (len < 1e-6) { memset(v, 0, 6 * sizeof(vtx_line_t)); return; }
    ux = (float)(dx / len); uy = (float)(dy / len);
    nx = -uy; ny = ux;
    for (k = 0; k < 6; k++) {
        int end = sgn[k][0] > 0;
        float ex = sgn[k][0] * ux + sgn[k][1] * nx, ey = sgn[k][0] * uy + sgn[k][1] * ny;
        v[k].x = (float)((end ? bx : ax) - g_route_ox);
        v[k].y = (float)((end ? by : ay) - g_route_oy);
        v[k].ex = (signed char)(ex * 63.0f);
        v[k].ey = (signed char)(ey * 63.0f);
        v[k].pad0 = v[k].pad1 = 0;
    }
}

void render_route_set(const double *pts, int npts)
{
    vtx_line_t *v;
    int i;
    free(g_route_pts);
    g_route_pts = NULL;
    g_route_npts = 0;
    g_route_nv = 0;
    if (!pts || npts < 2) return;
    g_route_pts = (double *)malloc((size_t)npts * 2 * sizeof(double));
    v = (vtx_line_t *)malloc((size_t)(npts - 1) * 6 * sizeof(vtx_line_t));
    if (!g_route_pts || !v) { free(v); free(g_route_pts); g_route_pts = NULL; return; }
    memcpy(g_route_pts, pts, (size_t)npts * 2 * sizeof(double));
    g_route_npts = npts;
    g_route_ox = pts[0];
    g_route_oy = pts[1];
    for (i = 0; i + 1 < npts; i++)
        line_quad(v + 6 * i, pts[2 * i], pts[2 * i + 1], pts[2 * i + 2], pts[2 * i + 3]);
    if (!g_route_vbo) glGenBuffers(1, &g_route_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_route_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)(npts - 1) * 6 * sizeof(vtx_line_t)), v, GL_STATIC_DRAW);
    g_route_nv = (npts - 1) * 6;
    free(v);
}

void render_route(const camera_t *cam, int from_piece, double fx, double fy, uint32_t fill, uint32_t casing)
{
    static GLuint head_vbo;
    vtx_line_t head[6];
    float cm[9];
    int pass, first;
    double z = cam_zoom(cam);
    double wpx = z >= 17 ? 12 : z >= 15 ? 10 : z >= 13 ? 8 : 6;
    if (!g_route_nv || from_piece < 0 || from_piece >= g_route_npts - 1) return;
    first = from_piece + 1;                      /* whole pieces after the car */
    line_quad(head, fx, fy, g_route_pts[2 * first], g_route_pts[2 * first + 1]);
    if (!head_vbo) glGenBuffers(1, &head_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, head_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(head), head, GL_DYNAMIC_DRAW);

    cam_matrix(cam, cm);
    glUseProgram(g_prog_line);
    glDisable(GL_STENCIL_TEST);
    glUniformMatrix3fv(u_line_m, 1, GL_FALSE, cm);
    glUniform2f(u_line_off, (float)(g_route_ox - cam->cx), (float)(g_route_oy - cam->cy));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    for (pass = 0; pass < 2; pass++) {
        double w = pass == 0 ? wpx + 4 : wpx;
        glUniform1f(u_line_hw, (float)(0.5 * w * cam->mpp / LINE_EXT_SCALE));
        set_color(u_line_color, (pass == 0 ? casing : fill) & 0xFFFFFFu);
        glBindBuffer(GL_ARRAY_BUFFER, head_vbo);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(vtx_line_t), (const void *)0);
        glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, sizeof(vtx_line_t), (const void *)8);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        if (first < g_route_npts - 1) {
            glBindBuffer(GL_ARRAY_BUFFER, g_route_vbo);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(vtx_line_t), (const void *)0);
            glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, sizeof(vtx_line_t), (const void *)8);
            glDrawArrays(GL_TRIANGLES, first * 6, g_route_nv - first * 6);
        }
    }
    glDisableVertexAttribArray(1);
}

/* ---------------------------------------------------------------- haze */

/* pseudo 3D: fade the far, dense part of the map into the background */
void render_haze(const camera_t *cam)
{
    static const float ident[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    float v[12 * 8];
    uint32_t bg = style_background();
    int k, n = 0;
    const int bands = 8;
    float top = 1.0f, bot = 1.0f - 2.0f * 0.32f;       /* top 32 % of the screen */
    if (cam->tilt < 1.0) return;
    glUseProgram(g_prog_poly);
    glDisable(GL_STENCIL_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUniformMatrix3fv(u_poly_m, 1, GL_FALSE, ident);
    glUniform2f(u_poly_off, 0.0f, 0.0f);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    for (k = 0; k < bands; k++) {
        float y0 = top - (top - bot) * k / bands, y1 = top - (top - bot) * (k + 1) / bands;
        float a = (float)(cam->tilt / 45.0) * 0.9f * (1.0f - (k + 0.5f) / bands);
        float q[12];
        q[0] = -1; q[1] = y1; q[2] = 1; q[3] = y1; q[4] = -1; q[5] = y0;
        q[6] = -1; q[7] = y0; q[8] = 1; q[9] = y1; q[10] = 1; q[11] = y0;
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
        glUniform4f(u_poly_color, ((bg >> 16) & 255) / 255.0f, ((bg >> 8) & 255) / 255.0f, (bg & 255) / 255.0f,
                    a > 1 ? 1 : a);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        (void)v; (void)n;
    }
    glDisable(GL_BLEND);
}

/* ------------------------------------------------------------------ pin */

void render_pin(const camera_t *cam, double x, double y, uint32_t color)
{
    static GLuint vbo;
    float v[2 * 3 * 20], m[9];
    float sx, sy;
    int k, n = 0;
    const float r = 11.0f, hgt = 30.0f;
    if (!cam_project(cam, x, y, &sx, &sy)) return;
    /* screen pixels, y up from the tip of the pin */
    for (k = 0; k < 16; k++) {                   /* head: circle as a fan of triangles */
        double a0 = k * 2 * M_PI / 16, a1 = (k + 1) * 2 * M_PI / 16;
        v[n++] = 0; v[n++] = hgt;
        v[n++] = (float)(r * cos(a0)); v[n++] = (float)(hgt + r * sin(a0));
        v[n++] = (float)(r * cos(a1)); v[n++] = (float)(hgt + r * sin(a1));
    }
    v[n++] = 0; v[n++] = 0;                      /* point */
    v[n++] = -r * 0.62f; v[n++] = hgt - r * 0.75f;
    v[n++] = r * 0.62f; v[n++] = hgt - r * 0.75f;
    /* pixels -> clip: x' = (px + sx - w/2) * 2/w, y' = (py + h/2 - sy) * 2/h */
    m[0] = 2.0f / cam->w; m[1] = 0; m[2] = 0;
    m[3] = 0; m[4] = 2.0f / cam->h; m[5] = 0;
    m[6] = (sx - cam->w * 0.5f) * 2.0f / cam->w; m[7] = (cam->h * 0.5f - sy) * 2.0f / cam->h; m[8] = 1;
    if (!vbo) glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n * sizeof(float)), v, GL_DYNAMIC_DRAW);
    glUseProgram(g_prog_poly);
    glDisable(GL_STENCIL_TEST);
    glEnableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    glUniformMatrix3fv(u_poly_m, 1, GL_FALSE, m);
    glUniform2f(u_poly_off, 0.0f, 0.0f);
    set_color(u_poly_color, color & 0xFFFFFFu);
    glDrawArrays(GL_TRIANGLES, 0, n / 2);
    {   /* white dot in the head */
        float d[2 * 3 * 12];
        int q = 0;
        for (k = 0; k < 12; k++) {
            double a0 = k * 2 * M_PI / 12, a1 = (k + 1) * 2 * M_PI / 12;
            d[q++] = 0; d[q++] = hgt;
            d[q++] = (float)(4.5 * cos(a0)); d[q++] = (float)(hgt + 4.5 * sin(a0));
            d[q++] = (float)(4.5 * cos(a1)); d[q++] = (float)(hgt + 4.5 * sin(a1));
        }
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(q * sizeof(float)), d, GL_DYNAMIC_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
        set_color(u_poly_color, 0xFFFFFFu);
        glDrawArrays(GL_TRIANGLES, 0, q / 2);
    }
}

/* -------------------------------------------------------------- cameras */

/* speed camera signs at screen points (pixels, y down): white ring, blue
 * disc, white camcorder. All cameras of the frame in three draw calls. */
#define CAM_MAX 64
static int disc(float *v, int n, float cx, float cy, float r)
{
    int k;
    for (k = 0; k < 12; k++) {
        double a0 = k * 2 * M_PI / 12, a1 = (k + 1) * 2 * M_PI / 12;
        v[n++] = cx; v[n++] = cy;
        v[n++] = cx + (float)(r * cos(a0)); v[n++] = cy + (float)(r * sin(a0));
        v[n++] = cx + (float)(r * cos(a1)); v[n++] = cy + (float)(r * sin(a1));
    }
    return n;
}

static int rect(float *v, int n, float x0, float y0, float x1, float y1)
{
    v[n++] = x0; v[n++] = y0; v[n++] = x1; v[n++] = y0; v[n++] = x0; v[n++] = y1;
    v[n++] = x0; v[n++] = y1; v[n++] = x1; v[n++] = y0; v[n++] = x1; v[n++] = y1;
    return n;
}

void render_cameras(const camera_t *cam, const float *sxy, int count)
{
    static GLuint vbo;
    static float ring[CAM_MAX * 72], blue[CAM_MAX * 72], body[CAM_MAX * 30];
    float m[9];
    int k, nr = 0, nb = 0, nw = 0;
    if (count <= 0) return;
    if (count > CAM_MAX) count = CAM_MAX;
    for (k = 0; k < count; k++) {
        float x = sxy[2 * k], y = sxy[2 * k + 1];
        nr = disc(ring, nr, x, y, 13.0f);
        nb = disc(blue, nb, x, y, 10.5f);
        nw = rect(body, nw, x - 6.5f, y - 3.5f, x + 2.5f, y + 3.5f);
        body[nw++] = x + 2.0f; body[nw++] = y;                 /* lens: triangle to the right */
        body[nw++] = x + 7.0f; body[nw++] = y - 4.0f;
        body[nw++] = x + 7.0f; body[nw++] = y + 4.0f;
        nw = rect(body, nw, x - 4.5f, y - 6.0f, x - 1.0f, y - 3.5f);   /* top: cassette */
    }
    /* pixels (y down) -> clip */
    m[0] = 2.0f / cam->w; m[1] = 0; m[2] = 0;
    m[3] = 0; m[4] = -2.0f / cam->h; m[5] = 0;
    m[6] = -1.0f; m[7] = 1.0f; m[8] = 1;
    if (!vbo) glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glUseProgram(g_prog_poly);
    glDisable(GL_STENCIL_TEST);
    glEnableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glUniformMatrix3fv(u_poly_m, 1, GL_FALSE, m);
    glUniform2f(u_poly_off, 0.0f, 0.0f);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nr * sizeof(float)), ring, GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    set_color(u_poly_color, 0xFFFFFFu);
    glDrawArrays(GL_TRIANGLES, 0, nr / 2);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nb * sizeof(float)), blue, GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    set_color(u_poly_color, 0x1565C0u);
    glDrawArrays(GL_TRIANGLES, 0, nb / 2);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nw * sizeof(float)), body, GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    set_color(u_poly_color, 0xFFFFFFu);
    glDrawArrays(GL_TRIANGLES, 0, nw / 2);
}

/* POI icons (tools: same shapes as app/PoiIcon.qml): px from the centre, y down */
typedef struct { char k; float a[6]; } poi_prim_t;
static const struct { uint32_t color; int n; poi_prim_t p[8]; } k_poi_icons[SC_POI_CARWASH - SC_POI_FUEL + 1] = {
    { 0xEF6C00u, 4, { { 'r', { -5.0f, -6.0f, 1.0f, 7.0f, 0.0f, 0.0f } }, { 'r', { 1.0f, -4.0f, 4.0f, -2.5f, 0.0f, 0.0f } }, { 'r', { 2.5f, -4.0f, 4.0f, 4.0f, 0.0f, 0.0f } }, { 'r', { 1.0f, 3.0f, 4.0f, 4.5f, 0.0f, 0.0f } } } },   /* poi_fuel */
    { 0x2E7D32u, 2, { { 't', { 1.5f, -7.0f, -5.0f, 1.0f, 0.5f, 1.0f } }, { 't', { -0.5f, -1.0f, 5.0f, -1.0f, -1.5f, 7.0f } } } },   /* poi_charging */
    { 0x1565C0u, 6, { { 'r', { -4.0f, -6.0f, -1.6f, 7.0f, 0.0f, 0.0f } }, { 'r', { -4.0f, -6.0f, 3.0f, -3.8f, 0.0f, 0.0f } }, { 'r', { 2.2f, -5.0f, 4.6f, 0.0f, 0.0f, 0.0f } }, { 'r', { -4.0f, -0.8f, 3.0f, 1.4f, 0.0f, 0.0f } }, { 'r', { 2.2f, -5.2f, 3.6f, -3.8f, 0.0f, 0.0f } }, { 'r', { 2.2f, -0.8f, 3.6f, 0.6f, 0.0f, 0.0f } } } },   /* poi_parking */
    { 0xD32F2Fu, 2, { { 'r', { -1.8f, -6.0f, 1.8f, 6.0f, 0.0f, 0.0f } }, { 'r', { -6.0f, -1.8f, 6.0f, 1.8f, 0.0f, 0.0f } } } },   /* poi_hospital */
    { 0x00897Bu, 2, { { 'r', { -1.8f, -6.0f, 1.8f, 6.0f, 0.0f, 0.0f } }, { 'r', { -6.0f, -1.8f, 6.0f, 1.8f, 0.0f, 0.0f } } } },   /* poi_pharmacy */
    { 0x283593u, 2, { { 'r', { -5.0f, -6.0f, 5.0f, 1.0f, 0.0f, 0.0f } }, { 't', { -5.0f, 1.0f, 5.0f, 1.0f, 0.0f, 7.0f } } } },   /* poi_police */
    { 0x6A1B9Au, 4, { { 'r', { -6.0f, -4.0f, -4.0f, 6.0f, 0.0f, 0.0f } }, { 'r', { -4.0f, 1.0f, 6.0f, 3.5f, 0.0f, 0.0f } }, { 'r', { -3.5f, -2.0f, -0.5f, 0.5f, 0.0f, 0.0f } }, { 'r', { 4.5f, 3.5f, 6.0f, 6.0f, 0.0f, 0.0f } } } },   /* poi_hotel */
    { 0xC2185Bu, 4, { { 'r', { -5.0f, -2.0f, 5.0f, 6.0f, 0.0f, 0.0f } }, { 'r', { -3.0f, -6.0f, -1.5f, -2.0f, 0.0f, 0.0f } }, { 'r', { 1.5f, -6.0f, 3.0f, -2.0f, 0.0f, 0.0f } }, { 'r', { -3.0f, -6.0f, 3.0f, -4.5f, 0.0f, 0.0f } } } },   /* poi_shop */
    { 0xF9A825u, 7, { { 'r', { -4.5f, -1.0f, -3.0f, 6.0f, 0.0f, 0.0f } }, { 'r', { -6.0f, -6.0f, -5.0f, -1.0f, 0.0f, 0.0f } }, { 'r', { -4.25f, -6.0f, -3.25f, -1.0f, 0.0f, 0.0f } }, { 'r', { -2.5f, -6.0f, -1.5f, -1.0f, 0.0f, 0.0f } }, { 'r', { -6.0f, -2.0f, -1.5f, -0.5f, 0.0f, 0.0f } }, { 'r', { 2.0f, -6.0f, 3.5f, 6.0f, 0.0f, 0.0f } }, { 'r', { 2.0f, -6.0f, 5.0f, 0.0f, 0.0f, 0.0f } } } },   /* poi_food */
    { 0x546E7Au, 3, { { 't', { -3.87f, 6.13f, -6.13f, 3.87f, 3.13f, -0.87f } }, { 't', { -6.13f, 3.87f, 0.87f, -3.13f, 3.13f, -0.87f } }, { 'c', { 3.0f, -3.0f, 3.4f, 0.0f, 0.0f, 0.0f } } } },   /* poi_car_repair */
    { 0x0288D1u, 2, { { 't', { 0.0f, -7.0f, -4.5f, 0.5f, 4.5f, 0.5f } }, { 'c', { 0.0f, 1.5f, 4.6f, 0.0f, 0.0f, 0.0f } } } },   /* poi_car_wash */
};

static int disc16(float *v, int n, float cx, float cy, float r)
{
    int k;
    for (k = 0; k < 16; k++) {
        double a0 = k * 2 * M_PI / 16, a1 = (k + 1) * 2 * M_PI / 16;
        v[n++] = cx; v[n++] = cy;
        v[n++] = cx + (float)(r * cos(a0)); v[n++] = cy + (float)(r * sin(a0));
        v[n++] = cx + (float)(r * cos(a1)); v[n++] = cy + (float)(r * sin(a1));
    }
    return n;
}

#define POI_DRAW_MAX 160
void render_pois(const camera_t *cam, const float *sxy, const unsigned char *cls, int count)
{
    static GLuint vbo;
    static float ring[POI_DRAW_MAX * 96], fill[POI_DRAW_MAX * 96], pict[POI_DRAW_MAX * 8 * 96];
    float m[9];
    int k, j, c, nr = 0, nw = 0;
    if (count <= 0) return;
    if (count > POI_DRAW_MAX) count = POI_DRAW_MAX;
    for (k = 0; k < count; k++) {
        float x = sxy[2 * k], y = sxy[2 * k + 1];
        int ic = cls[k] - SC_POI_FUEL;
        if (ic < 0 || ic > SC_POI_CARWASH - SC_POI_FUEL) continue;
        nr = disc16(ring, nr, x, y, 12.5f);
        for (j = 0; j < k_poi_icons[ic].n; j++) {
            const poi_prim_t *p = &k_poi_icons[ic].p[j];
            const float *a = p->a;
            if (p->k == 'r') nw = rect(pict, nw, x + a[0], y + a[1], x + a[2], y + a[3]);
            else if (p->k == 'c') nw = disc16(pict, nw, x + a[0], y + a[1], a[2]);
            else {
                pict[nw++] = x + a[0]; pict[nw++] = y + a[1];
                pict[nw++] = x + a[2]; pict[nw++] = y + a[3];
                pict[nw++] = x + a[4]; pict[nw++] = y + a[5];
            }
        }
    }
    m[0] = 2.0f / cam->w; m[1] = 0; m[2] = 0;
    m[3] = 0; m[4] = -2.0f / cam->h; m[5] = 0;
    m[6] = -1.0f; m[7] = 1.0f; m[8] = 1;
    if (!vbo) glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glUseProgram(g_prog_poly);
    glDisable(GL_STENCIL_TEST);
    glEnableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glUniformMatrix3fv(u_poly_m, 1, GL_FALSE, m);
    glUniform2f(u_poly_off, 0.0f, 0.0f);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nr * sizeof(float)), ring, GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    set_color(u_poly_color, 0xFFFFFFu);
    glDrawArrays(GL_TRIANGLES, 0, nr / 2);
    for (c = 0; c <= SC_POI_CARWASH - SC_POI_FUEL; c++) {      /* the coloured discs, one call per class */
        int nf = 0;
        for (k = 0; k < count; k++) if (cls[k] - SC_POI_FUEL == c) nf = disc16(fill, nf, sxy[2 * k], sxy[2 * k + 1], 10.5f);
        if (!nf) continue;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nf * sizeof(float)), fill, GL_DYNAMIC_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
        set_color(u_poly_color, k_poi_icons[c].color);
        glDrawArrays(GL_TRIANGLES, 0, nf / 2);
    }
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nw * sizeof(float)), pict, GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
    set_color(u_poly_color, 0xFFFFFFu);
    glDrawArrays(GL_TRIANGLES, 0, nw / 2);
}

/* ------------------------------------------------------------ map cache */

/* The map layer (cells: areas and lines) is drawn into a texture larger
 * than the screen once in a while; every frame draws that texture through
 * the current camera. The texture shows the flat ground as the cache
 * camera saw it, so the screen gets it back through a grid of ground
 * points: exact for a move, a turn, a tilt or a zoom of the camera (up to
 * the grid's straight pieces). */
#define CACHE_GRID 16

static const char *k_vs_tex =
    "uniform mat3 u_m;\n"
    "uniform vec2 u_off;\n"
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_ext;\n"           /* texture coordinate (location 1) */
    "varying vec2 v_t;\n"
    "void main() { vec3 r = u_m * vec3(a_pos + u_off, 1.0); v_t = a_ext; gl_Position = vec4(r.x, r.y, 0.0, r.z); }\n";
static const char *k_fs_tex =
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "varying vec2 v_t;\n"
    "void main() { gl_FragColor = texture2D(u_tex, v_t); }\n";

typedef void (*fbtex_ms_fn)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei);
typedef void (*rbstore_ms_fn)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);

static struct {
    int     tried, broken;          /* broken: FBOs do not work here, draw directly */
    GLuint  prog, fbo, tex, rb, grid_vbo;
    GLint   u_m, u_off, u_tex;
    int     w, h, msaa, valid;
    camera_t cam;
    fbtex_ms_fn   fbtex_ms;         /* GL_IMG_multisampled_render_to_texture */
    rbstore_ms_fn rbstore_ms;
} C;

#define GL_DEPTH24_STENCIL8_OES_ 0x88F0

static void cache_free(void)
{
    if (C.fbo) glDeleteFramebuffers(1, &C.fbo);
    if (C.tex) glDeleteTextures(1, &C.tex);
    if (C.rb) glDeleteRenderbuffers(1, &C.rb);
    C.fbo = C.tex = C.rb = 0;
    C.w = C.h = 0;
    C.valid = 0;
}

/* (re)create the texture and its stencil for w x h; 0 on success */
static int cache_alloc(int w, int h)
{
    static const GLenum stencil_formats[2] = { GL_STENCIL_INDEX8, GL_DEPTH24_STENCIL8_OES_ };
    int f, ms;
    cache_free();
    for (ms = C.fbtex_ms ? 1 : 0; ms >= 0; ms--) {
        for (f = 0; f < 2; f++) {
            GLenum st;
            glGenTextures(1, &C.tex);
            glBindTexture(GL_TEXTURE_2D, C.tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glGenRenderbuffers(1, &C.rb);
            glBindRenderbuffer(GL_RENDERBUFFER, C.rb);
            glGenFramebuffers(1, &C.fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, C.fbo);
            if (ms) {
                C.rbstore_ms(GL_RENDERBUFFER, 4, stencil_formats[f], w, h);
                C.fbtex_ms(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, C.tex, 0, 4);
            } else {
                glRenderbufferStorage(GL_RENDERBUFFER, stencil_formats[f], w, h);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, C.tex, 0);
            }
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, C.rb);
            if (f == 1) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, C.rb);
            st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (st == GL_FRAMEBUFFER_COMPLETE) {
                C.w = w; C.h = h; C.msaa = ms;
                navlog("cache: map texture %dx%d, stencil %s%s", w, h, f ? "D24S8" : "S8", ms ? ", 4x MSAA" : "");
                while (glGetError() != GL_NO_ERROR) {}
                return 0;
            }
            navlog("cache: framebuffer %dx%d (%s%s) incomplete: 0x%04x", w, h, f ? "D24S8" : "S8", ms ? ", MSAA" : "", (unsigned)st);
            cache_free();
        }
    }
    while (glGetError() != GL_NO_ERROR) {}
    return -1;
}

static int cache_setup(void)
{
    if (C.tried) return C.broken ? -1 : 0;
    C.tried = 1;
    C.prog = link_prog(k_vs_tex, k_fs_tex, 1);
    if (!C.prog) { C.broken = 1; return -1; }
    C.u_m = glGetUniformLocation(C.prog, "u_m");
    C.u_off = glGetUniformLocation(C.prog, "u_off");
    C.u_tex = glGetUniformLocation(C.prog, "u_tex");
    {
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        if (ext && strstr(ext, "GL_IMG_multisampled_render_to_texture") && !getenv("SYNCOSM_NO_CACHE_MSAA")) {
            C.fbtex_ms = (fbtex_ms_fn)eglGetProcAddress("glFramebufferTexture2DMultisampleIMG");
            C.rbstore_ms = (rbstore_ms_fn)eglGetProcAddress("glRenderbufferStorageMultisampleIMG");
            if (!C.fbtex_ms || !C.rbstore_ms) C.fbtex_ms = NULL, C.rbstore_ms = NULL;
        }
    }
    glGenBuffers(1, &C.grid_vbo);
    return 0;
}

/* margins around the screen: room to move before the texture must be
 * drawn again (turning in 2D needs the corners: ~ the half diagonal) */
static void cache_camera(const camera_t *s, camera_t *c)
{
    int mx, my;
    if (s->tilt > 1.0) { mx = 160; my = 96; }
    else { mx = 200; my = 200; }
    *c = *s;
    c->w = s->w + 2 * mx;
    c->h = s->h + 2 * my;
    c->persp_h = s->persp_h > 0 ? s->persp_h : s->h;   /* the same perspective as the screen */
}

int render_cache_begin(const camera_t *screen, camera_t *fbo_cam)
{
    camera_t c;
    if (cache_setup() != 0) return -1;
    cache_camera(screen, &c);
    if (c.w != C.w || c.h != C.h) {
        GLint maxt = 0, maxr = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxt);
        glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &maxr);
        if ((maxt && (c.w > maxt || c.h > maxt)) || (maxr && (c.w > maxr || c.h > maxr)) || cache_alloc(c.w, c.h) != 0) {
            navlog("cache: no map texture (%dx%d, max %d/%d) - drawing directly", c.w, c.h, (int)maxt, (int)maxr);
            C.broken = 1;
            return -1;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, C.fbo);
    C.cam = c;
    *fbo_cam = c;
    return 0;
}

void render_cache_end(void)
{
    /* the grid: texture corners and inner points -> ground points */
    float v[(CACHE_GRID + 1) * (CACHE_GRID + 1) * 4], g[CACHE_GRID * CACHE_GRID * 6 * 4];
    int i, j, n = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (j = 0; j <= CACHE_GRID; j++)
        for (i = 0; i <= CACHE_GRID; i++) {
            double sx = (double)i / CACHE_GRID * C.cam.w, sy = (double)j / CACHE_GRID * C.cam.h, wx, wy;
            float *p = v + 4 * (j * (CACHE_GRID + 1) + i);
            cam_unproject(&C.cam, sx, sy, &wx, &wy);
            p[0] = (float)(wx - C.cam.cx);
            p[1] = (float)(wy - C.cam.cy);
            p[2] = (float)i / CACHE_GRID;
            p[3] = 1.0f - (float)j / CACHE_GRID;       /* texture rows go up */
        }
    for (j = 0; j < CACHE_GRID; j++)
        for (i = 0; i < CACHE_GRID; i++) {
            static const int corner[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 0, 1 }, { 1, 0 }, { 1, 1 } };
            int k;
            for (k = 0; k < 6; k++) {
                memcpy(g + 4 * n, v + 4 * ((j + corner[k][1]) * (CACHE_GRID + 1) + i + corner[k][0]), 4 * sizeof(float));
                n++;
            }
        }
    glBindBuffer(GL_ARRAY_BUFFER, C.grid_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n * 4 * sizeof(float)), g, GL_STATIC_DRAW);
    C.valid = 1;
}

int render_cache_valid(void) { return C.valid && !C.broken; }
int render_cache_usable(void) { return !C.broken; }
const camera_t *render_cache_cam(void) { return &C.cam; }

/* every screen point that is not under the haze must come from inside the
 * texture (a few pixels in from its edge) */
int render_cache_covers(const camera_t *s)
{
    int i, j;
    double y0 = s->tilt > 1.0 ? 0.18 : 0.0;
    if (!C.valid) return 0;
    for (j = 0; j <= 4; j++)
        for (i = 0; i <= 4; i++) {
            double sx = i / 4.0 * s->w, sy = (y0 + (1.0 - y0) * j / 4.0) * s->h, wx, wy;
            float tx, ty;
            if (i > 0 && i < 4 && j > 0 && j < 4) continue;       /* the border is enough */
            cam_unproject(s, sx, sy, &wx, &wy);
            if (!cam_project(&C.cam, wx, wy, &tx, &ty)) return 0;
            if (tx < 2 || ty < 2 || tx > C.cam.w - 2 || ty > C.cam.h - 2) return 0;
        }
    return 1;
}

void render_cache_draw(const camera_t *s)
{
    float m[9];
    GLboolean blend;
    if (!C.valid) return;
    cam_matrix(s, m);
    glViewport(0, 0, s->w, s->h);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    blend = glIsEnabled(GL_BLEND);
    glDisable(GL_BLEND);                /* the texture is opaque map */
    glUseProgram(C.prog);
    glUniformMatrix3fv(C.u_m, 1, GL_FALSE, m);
    glUniform2f(C.u_off, (float)(C.cam.cx - s->cx), (float)(C.cam.cy - s->cy));
    glUniform1i(C.u_tex, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, C.tex);
    glBindBuffer(GL_ARRAY_BUFFER, C.grid_vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)(2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLES, 0, CACHE_GRID * CACHE_GRID * 6);
    glDisableVertexAttribArray(1);
    if (blend) glEnable(GL_BLEND);
}

/* clear the screen to the map background */
void render_clear(const camera_t *cam)
{
    const uint32_t bg = style_background();
    glViewport(0, 0, cam->w, cam->h);
    glClearColor(((bg >> 16) & 255) / 255.0f, ((bg >> 8) & 255) / 255.0f, (bg & 255) / 255.0f, 1.0f);
    glClearStencil(0);
    glStencilMask(0xFF);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}
