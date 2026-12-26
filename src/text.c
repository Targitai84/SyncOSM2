/*
 * text.c -- SDF glyph atlas, per-frame glyph quads, two-pass drawing.
 */

#include "text.h"
#include "navlog.h"
#include "gl_inc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

text_class_t g_text_classes[TC_COUNT] = {
    /*  px    halo  weight  fill        halo        */
    { 11.0f, 1.6f, 0.10f, 0xFF606060u, 0xF0FFFFFFu },   /* TC_HOUSE  */
    { 13.0f, 1.3f, 0.25f, 0xFF808080u, 0xD0FFFFFFu },   /* TC_ARROW  */
    { 13.0f, 1.8f, 0.15f, 0xFF303030u, 0xF0FFFFFFu },   /* TC_STREET */
    { 13.0f, 1.6f, 0.10f, 0xFF3A6EA5u, 0xE8FFFFFFu },   /* TC_RIVER  */
    { 14.0f, 2.0f, 0.20f, 0xFF333333u, 0xF0FFFFFFu },   /* TC_TOWN_S */
    { 17.0f, 2.2f, 0.35f, 0xFF222222u, 0xF0FFFFFFu },   /* TC_TOWN_M */
    { 22.0f, 2.6f, 0.45f, 0xFF111111u, 0xF0FFFFFFu },   /* TC_TOWN_L */
};

typedef struct {
    uint32_t cp;
    uint16_t x, y, w, h;
    int16_t  xoff, yoff;
    float    adv;
} glyph_t;

typedef struct {
    float    x, y;
    uint16_t u, v;
    uint8_t  fill[4], halo[4];
} tvert_t;                                  /* 20 bytes */

static glyph_t *g_glyphs;
static int      g_nglyphs;
static int      g_aw, g_ah, g_render_px, g_spread;
static GLuint   g_tex, g_prog, g_vbo;
static GLint    u_screen, u_pass, u_edge, u_soft, u_tex, u_xa, u_xb;
static int      g_last_nv[TC_COUNT], g_last_total;   /* what the VBO holds */
static int      g_ready;

static tvert_t *g_v[TC_COUNT];
static int      g_nv[TC_COUNT], g_capv[TC_COUNT];
static tvert_t *g_all;
static int      g_capall;

static const char *k_vs =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "attribute vec4 a_fill;\n"
    "attribute vec4 a_halo;\n"
    "uniform vec2 u_screen;\n"
    "uniform vec3 u_xa;\n"          /* pixel affine: x' = xa.x*x + xa.y*y + xa.z */
    "uniform vec3 u_xb;\n"          /*               y' = xb.x*x + xb.y*y + xb.z */
    "uniform float u_pass;\n"
    "varying vec2 v_uv;\n"
    "varying vec4 v_col;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  v_col = u_pass > 0.5 ? a_fill : a_halo;\n"
    "  vec2 p = vec2(dot(u_xa, vec3(a_pos, 1.0)), dot(u_xb, vec3(a_pos, 1.0)));\n"
    "  gl_Position = vec4(p.x * 2.0 / u_screen.x - 1.0, 1.0 - p.y * 2.0 / u_screen.y, 0.0, 1.0);\n"
    "}\n";

static const char *k_fs =
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_edge;\n"
    "uniform float u_soft;\n"
    "varying vec2 v_uv;\n"
    "varying vec4 v_col;\n"
    "void main() {\n"
    "  float d = texture2D(u_tex, v_uv).a;\n"
    "  float a = smoothstep(u_edge - u_soft, u_edge + u_soft, d);\n"
    "  gl_FragColor = vec4(v_col.rgb, v_col.a * a);\n"
    "}\n";

static unsigned rd16(const unsigned char *p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }
static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        GLsizei n = 0;
        glGetShaderInfoLog(s, sizeof(log) - 1, &n, log);
        log[n > 0 ? n : 0] = '\0';
        navlog("text: shader compile failed: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static int load_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long len;
    int i;
    size_t gl_off, atlas_off;

    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 20) { fclose(f); return -1; }
    buf = (unsigned char *)malloc((size_t)len);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(buf); return -1; }
    fclose(f);
    if (memcmp(buf, "NGF1", 4) != 0) {
        navlog("text: %s is not a syncosm font file", path);
        free(buf);
        return -1;
    }
    g_aw = (int)rd16(buf + 4);
    g_ah = (int)rd16(buf + 6);
    g_nglyphs = (int)rd16(buf + 8);
    g_render_px = (int)rd16(buf + 10);
    g_spread = (int)rd16(buf + 12);
    gl_off = 20;
    atlas_off = gl_off + (size_t)g_nglyphs * 20;
    if (g_aw > 16384 || g_ah > 16384 || (size_t)len < atlas_off ||
        (size_t)g_aw * (size_t)g_ah > (size_t)len - atlas_off || g_render_px <= 0 || g_spread <= 0) {
        navlog("text: %s is truncated", path);
        free(buf);
        return -1;
    }
    if (!g_aw || !g_ah || !g_nglyphs ||
        !(g_glyphs = (glyph_t *)calloc((size_t)g_nglyphs, sizeof(glyph_t)))) {
        free(buf);
        return -1;
    }
    for (i = 0; i < g_nglyphs; i++) {
        const unsigned char *p = buf + gl_off + (size_t)i * 20;
        g_glyphs[i].cp = rd32(p);
        g_glyphs[i].x = (uint16_t)rd16(p + 4);
        g_glyphs[i].y = (uint16_t)rd16(p + 6);
        g_glyphs[i].w = (uint16_t)rd16(p + 8);
        g_glyphs[i].h = (uint16_t)rd16(p + 10);
        g_glyphs[i].xoff = (int16_t)rd16(p + 12);
        g_glyphs[i].yoff = (int16_t)rd16(p + 14);
        g_glyphs[i].adv = (float)rd16(p + 16) / 64.0f;
    }

    glGenTextures(1, &g_tex);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, g_aw, g_ah, 0, GL_ALPHA, GL_UNSIGNED_BYTE, buf + atlas_off);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    free(buf);
    if (glGetError() != GL_NO_ERROR) {
        navlog("text: atlas texture %dx%d upload failed", g_aw, g_ah);
        if (g_tex) glDeleteTextures(1, &g_tex);
        g_tex = 0;
        free(g_glyphs); g_glyphs = NULL; g_nglyphs = 0;
        return -1;
    }
    navlog("text: font %s, %d glyphs, atlas %dx%d", path, g_nglyphs, g_aw, g_ah);
    return 0;
}

int text_init(const char *const *paths, int npaths)
{
    GLuint v, f;
    GLint ok = 0;
    int i;

    for (i = 0; i < npaths; i++) {
        if (paths[i] && load_file(paths[i]) == 0) break;
    }
    if (i == npaths) {
        navlog("text: no syncosm_font.bin found - labels are off");
        return -1;
    }
    v = compile(GL_VERTEX_SHADER, k_vs);
    f = compile(GL_FRAGMENT_SHADER, k_fs);
    if (!v || !f) {
        if (v) glDeleteShader(v);
        if (f) glDeleteShader(f);
        text_shutdown();
        return -1;
    }
    g_prog = glCreateProgram();
    glAttachShader(g_prog, v);
    glAttachShader(g_prog, f);
    glBindAttribLocation(g_prog, 0, "a_pos");
    glBindAttribLocation(g_prog, 1, "a_uv");
    glBindAttribLocation(g_prog, 2, "a_fill");
    glBindAttribLocation(g_prog, 3, "a_halo");
    glLinkProgram(g_prog);
    glDeleteShader(v);
    glDeleteShader(f);
    glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    if (!ok) { navlog("text: program link failed"); text_shutdown(); return -1; }
    u_screen = glGetUniformLocation(g_prog, "u_screen");
    u_pass = glGetUniformLocation(g_prog, "u_pass");
    u_edge = glGetUniformLocation(g_prog, "u_edge");
    u_soft = glGetUniformLocation(g_prog, "u_soft");
    u_tex = glGetUniformLocation(g_prog, "u_tex");
    u_xa = glGetUniformLocation(g_prog, "u_xa");
    u_xb = glGetUniformLocation(g_prog, "u_xb");
    glGenBuffers(1, &g_vbo);
    g_ready = 1;
    return 0;
}

int text_ready(void) { return g_ready; }

void text_shutdown(void)
{
    int c;
    if (g_tex) glDeleteTextures(1, &g_tex);
    if (g_vbo) glDeleteBuffers(1, &g_vbo);
    if (g_prog) glDeleteProgram(g_prog);
    g_tex = g_vbo = g_prog = 0;
    for (c = 0; c < TC_COUNT; c++) { free(g_v[c]); g_v[c] = NULL; g_nv[c] = g_capv[c] = 0; }
    free(g_all); g_all = NULL; g_capall = 0;
    free(g_glyphs); g_glyphs = NULL; g_nglyphs = 0;
    g_ready = 0;
}

int text_decode(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    int c;
    if (!*p) return 0;
    if (p[0] < 0x80) { c = p[0]; *s += 1; return c; }
    if ((p[0] & 0xE0) == 0xC0 && p[1]) { c = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); *s += 2; return c; }
    if ((p[0] & 0xF0) == 0xE0 && p[1] && p[2]) {
        c = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); *s += 3; return c;
    }
    if ((p[0] & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
        c = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); *s += 4; return c;
    }
    *s += 1;                                /* broken byte: skip */
    return '?';
}

static const glyph_t *find(int cp)
{
    int lo = 0, hi = g_nglyphs - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if ((int)g_glyphs[mid].cp == cp) return &g_glyphs[mid];
        if ((int)g_glyphs[mid].cp < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

/* letters missing from the atlas: a few Romanian/Cyrillic look-alikes */
static const glyph_t *find_or_fallback(int cp)
{
    const glyph_t *g = find(cp);
    if (g) return g;
    switch (cp) {
    case 0x218: cp = 0x15E; break;      /* Ș -> Ş */
    case 0x219: cp = 0x15F; break;
    case 0x21A: cp = 0x162; break;      /* Ț -> Ţ */
    case 0x21B: cp = 0x163; break;
    default: cp = '?'; break;
    }
    return find(cp);
}

float text_advance(int cp, float px)
{
    const glyph_t *g;
    if (!g_ready) return 0.0f;
    g = find_or_fallback(cp);
    return g ? g->adv * px / (float)g_render_px : px * 0.5f;
}

float text_width(const char *s, float px)
{
    float w = 0.0f;
    int cp;
    if (!g_ready || !s) return 0.0f;
    while ((cp = text_decode(&s)) != 0) w += text_advance(cp, px);
    return w;
}

void text_begin(void)
{
    int c;
    for (c = 0; c < TC_COUNT; c++) g_nv[c] = 0;
}

static void put_color(uint8_t *d, uint32_t argb)
{
    d[0] = (uint8_t)(argb >> 16);
    d[1] = (uint8_t)(argb >> 8);
    d[2] = (uint8_t)argb;
    d[3] = (uint8_t)(argb >> 24);
}

void text_glyph(int cls, int cp, float cx, float cy, float angle)
{
    const text_class_t *tc = &g_text_classes[cls];
    const glyph_t *g;
    float s, lx0, ly0, lx1, ly1, ca, sa, base;
    float qx[4], qy[4];
    uint16_t u0, v0, u1, v1;
    tvert_t *v;
    int k;
    static const int order[6] = { 0, 1, 2, 2, 1, 3 };

    if (!g_ready) return;
    g = find_or_fallback(cp);
    if (!g || g->w == 0) return;
    if (g_nv[cls] + 6 > g_capv[cls]) {
        int cap = g_capv[cls] ? g_capv[cls] * 2 : 1536;
        tvert_t *nv = (tvert_t *)realloc(g_v[cls], (size_t)cap * sizeof(tvert_t));
        if (!nv) return;
        g_v[cls] = nv;
        g_capv[cls] = cap;
    }
    s = tc->px / (float)g_render_px;
    base = 0.36f * tc->px;                  /* baseline below the centre line */
    lx0 = ((float)g->xoff - g->adv * 0.5f) * s;
    ly0 = (float)g->yoff * s + base;
    lx1 = lx0 + (float)g->w * s;
    ly1 = ly0 + (float)g->h * s;
    ca = (float)cos(angle);
    sa = (float)sin(angle);
    qx[0] = lx0; qy[0] = ly0;
    qx[1] = lx0; qy[1] = ly1;
    qx[2] = lx1; qy[2] = ly0;
    qx[3] = lx1; qy[3] = ly1;
    u0 = (uint16_t)((double)g->x * 65535.0 / g_aw);
    v0 = (uint16_t)((double)g->y * 65535.0 / g_ah);
    u1 = (uint16_t)((double)(g->x + g->w) * 65535.0 / g_aw);
    v1 = (uint16_t)((double)(g->y + g->h) * 65535.0 / g_ah);
    v = g_v[cls] + g_nv[cls];
    for (k = 0; k < 6; k++) {
        int q = order[k];
        v[k].x = cx + qx[q] * ca - qy[q] * sa;
        v[k].y = cy + qx[q] * sa + qy[q] * ca;
        v[k].u = (q & 2) ? u1 : u0;
        v[k].v = (q & 1) ? v1 : v0;
        put_color(v[k].fill, tc->fill);
        put_color(v[k].halo, tc->halo);
    }
    g_nv[cls] += 6;
}

void text_string(int cls, const char *s, float cx, float cy)
{
    float px = g_text_classes[cls].px;
    float x = cx - text_width(s, px) * 0.5f;
    int cp;
    while ((cp = text_decode(&s)) != 0) {
        float a = text_advance(cp, px);
        text_glyph(cls, cp, x + a * 0.5f, cy, 0.0f);
        x += a;
    }
}

/* draws what the VBO holds, shifted by (dx, dy) pixels */
static void draw_batch(int sw, int sh, const float *m)
{
    int c, off = 0;
    glUseProgram(g_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glUniform1i(u_tex, 0);
    glUniform2f(u_screen, (float)sw, (float)sh);
    glUniform3f(u_xa, m[0], m[1], m[2]);
    glUniform3f(u_xb, m[3], m[4], m[5]);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(tvert_t), (const void *)0);
    glVertexAttribPointer(1, 2, GL_UNSIGNED_SHORT, GL_TRUE, sizeof(tvert_t), (const void *)8);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(tvert_t), (const void *)12);
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(tvert_t), (const void *)16);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    for (c = 0; c < TC_COUNT; c++) {
        const text_class_t *tc = &g_text_classes[c];
        /* distance-field units (0..1) per screen pixel at this size */
        float e = ((float)g_render_px / tc->px) * (127.0f / (float)g_spread) / 255.0f;
        float soft = 0.7f * e;
        if (!g_last_nv[c]) continue;
        if (soft < 0.015f) soft = 0.015f;
        glUniform1f(u_soft, soft);
        glUniform1f(u_pass, 0.0f);
        glUniform1f(u_edge, 0.502f - tc->halo_px * e);
        glDrawArrays(GL_TRIANGLES, off, g_last_nv[c]);
        glUniform1f(u_pass, 1.0f);
        glUniform1f(u_edge, 0.502f - tc->weight * e);
        glDrawArrays(GL_TRIANGLES, off, g_last_nv[c]);
        off += g_last_nv[c];
    }

    glDisable(GL_BLEND);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glDisableVertexAttribArray(1);
}

void text_draw(int sw, int sh)
{
    int c, total = 0, off = 0;
    if (!g_ready) return;
    for (c = 0; c < TC_COUNT; c++) total += g_nv[c];
    g_last_total = 0;
    for (c = 0; c < TC_COUNT; c++) g_last_nv[c] = 0;
    if (!total) return;
    if (total > g_capall) {
        tvert_t *na = (tvert_t *)realloc(g_all, (size_t)total * sizeof(tvert_t));
        if (!na) return;
        g_all = na;
        g_capall = total;
    }
    for (c = 0; c < TC_COUNT; c++) {
        if (g_nv[c]) memcpy(g_all + off, g_v[c], (size_t)g_nv[c] * sizeof(tvert_t));
        off += g_nv[c];
        g_last_nv[c] = g_nv[c];
    }
    g_last_total = total;
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)total * sizeof(tvert_t)), g_all, GL_DYNAMIC_DRAW);
    {
        static const float ident[6] = { 1, 0, 0, 0, 1, 0 };
        draw_batch(sw, sh, ident);
    }
}

void text_redraw(int sw, int sh, const float *m)
{
    if (!g_ready || !g_last_total) return;
    draw_batch(sw, sh, m);
}
