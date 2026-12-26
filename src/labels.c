/*
 * labels.c -- choosing and placing map labels for one frame.
 */

#include "labels.h"
#include "text.h"
#include "navlog.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define CELL       8            /* collision grid cell, px */
#define MAX_GLYPHS 6000         /* per frame */
#define SAME_NAME_DIST 300.0f   /* px between two labels of one street */
#define SAME_HOUSE_DIST 70.0f   /* deduplicate house numbers on address points and buildings */
#define ARROW_STEP 150.0f       /* px between one-way arrows */
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* zoom from which each kind of label is shown */
#define Z_TOWN_L   6.0f
#define Z_TOWN_M   9.0f
#define Z_TOWN_S  11.5f
#define Z_RIVER   13.0f
#define Z_ARROW   16.0f
#define Z_HOUSE   17.0f
#define Z_POI_NAME 17.0f
#define POI_R     13.0f        /* icon radius, px */
#define POI_MAX   160

static float street_zmin(int rank)
{
    if (rank >= 4) return 14.0f;
    if (rank == 3) return 15.0f;
    if (rank == 2) return 15.5f;
    return 16.5f;
}

/* ---------------------------------------------------------------- grid */

static unsigned char *g_grid;
static int g_gw, g_gh, g_gcap;
static int g_sw, g_sh;
static int g_glyphs;

static void grid_reset(int w, int h)
{
    g_gw = (w + CELL - 1) / CELL;
    g_gh = (h + CELL - 1) / CELL;
    if (g_gw * g_gh > g_gcap) {
        unsigned char *new_grid = (unsigned char *)realloc(g_grid, (size_t)(g_gw * g_gh));
        if (new_grid) {
            g_grid = new_grid;
            g_gcap = g_gw * g_gh;
        } else {
            g_gw = g_gh = 0;
            g_sw = w;
            g_sh = h;
            return;
        }
    }
    if (g_grid) memset(g_grid, 0, (size_t)(g_gw * g_gh));
    g_sw = w;
    g_sh = h;
}

/* 1 if the box is on screen and free */
static int box_free(float x0, float y0, float x1, float y1)
{
    int cx0, cy0, cx1, cy1, x, y;
    if (!g_grid || !g_gw || !g_gh) return 0;
    if (x0 < 0 || y0 < 0 || x1 > g_sw || y1 > g_sh) return 0;
    cx0 = (int)(x0 / CELL); cy0 = (int)(y0 / CELL);
    cx1 = (int)(x1 / CELL); cy1 = (int)(y1 / CELL);
    if (cx1 >= g_gw) cx1 = g_gw - 1;
    if (cy1 >= g_gh) cy1 = g_gh - 1;
    for (y = cy0; y <= cy1; y++)
        for (x = cx0; x <= cx1; x++)
            if (g_grid[y * g_gw + x]) return 0;
    return 1;
}

static void box_mark(float x0, float y0, float x1, float y1)
{
    int cx0, cy0, cx1, cy1, x, y;
    if (!g_grid) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    cx0 = (int)(x0 / CELL); cy0 = (int)(y0 / CELL);
    cx1 = (int)(x1 / CELL); cy1 = (int)(y1 / CELL);
    if (cx1 >= g_gw) cx1 = g_gw - 1;
    if (cy1 >= g_gh) cy1 = g_gh - 1;
    for (y = cy0; y <= cy1; y++)
        for (x = cx0; x <= cx1; x++)
            g_grid[y * g_gw + x] = 1;
}

/* ------------------------------------------------- same-name spacing */

#define NAME_SLOTS 4096
static struct { const char *name; float x[8], y[8]; int n; } g_names[NAME_SLOTS];

static unsigned name_hash(const char *s)
{
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static int name_slot(const char *s)
{
    unsigned h = name_hash(s) & (NAME_SLOTS - 1);
    int k;
    for (k = 0; k < NAME_SLOTS; k++) {
        int i = (int)((h + (unsigned)k) & (NAME_SLOTS - 1));
        if (!g_names[i].name) { g_names[i].name = s; g_names[i].n = 0; return i; }
        if (!strcmp(g_names[i].name, s)) return i;
    }
    return -1;
}

static int name_near_d(const char *s, float x, float y, float dist)
{
    int i = name_slot(s), k;
    if (i < 0) return 1;
    for (k = 0; k < g_names[i].n; k++) {
        float dx = g_names[i].x[k] - x, dy = g_names[i].y[k] - y;
        if (dx * dx + dy * dy < dist * dist) return 1;
    }
    return 0;
}

static int name_near(const char *s, float x, float y) { return name_near_d(s, x, y, SAME_NAME_DIST); }

static void name_add(const char *s, float x, float y)
{
    int i = name_slot(s);
    if (i < 0) return;
    if (g_names[i].n < 8) {
        g_names[i].x[g_names[i].n] = x;
        g_names[i].y[g_names[i].n] = y;
        g_names[i].n++;
    }
}

/* ----------------------------------------------------- screen polyline */

static float *g_px, *g_py, *g_cum;
static int g_pcap;

static float g_min_y;           /* pseudo 3D: no labels in the haze at the top */

static void to_screen(const camera_t *cam, const tile_t *t, float lx, float ly, float *sx, float *sy)
{
    cam_project(cam, t->ox + lx, t->oy + ly, sx, sy);
}

/*
 * Project a label's line and keep the longest run of consecutive points
 * whose segments touch the screen. Returns the number of points (g_px/g_py,
 * cumulative length in g_cum).
 */
static int project_run(const camera_t *cam, const tile_t *t, const label_t *L)
{
    const float *p = t->lpts + 2 * L->pts;
    int n = (int)L->npts, i, best0 = 0, best1 = -1, cur0 = -1, m, k;
    float margin = 40.0f, bestlen = -1.0f, curlen = 0.0f;

    if (n > g_pcap) {
        int cap = n * 2;
        float *a = (float *)realloc(g_px, (size_t)cap * sizeof(float));
        float *b, *c;
        if (!a) return 0;
        g_px = a;
        b = (float *)realloc(g_py, (size_t)cap * sizeof(float));
        if (!b) return 0;
        g_py = b;
        c = (float *)realloc(g_cum, (size_t)cap * sizeof(float));
        if (!c) return 0;
        g_cum = c;
        g_pcap = cap;
    }
    /* project into g_px/g_py, then keep the chosen run in place */
    for (i = 0; i < n; i++) to_screen(cam, t, p[2 * i], p[2 * i + 1], &g_px[i], &g_py[i]);
    for (i = 0; i + 1 < n; i++) {
        float ax = g_px[i], ay = g_py[i], bx = g_px[i + 1], by = g_py[i + 1];
        int vis = !((ax < -margin && bx < -margin) || (ax > g_sw + margin && bx > g_sw + margin) ||
                    (ay < g_min_y - margin && by < g_min_y - margin) || (ay > g_sh + margin && by > g_sh + margin)) &&
                  ay > g_min_y && by > g_min_y;
        float dx = bx - ax, dy = by - ay;
        if (vis) {
            if (cur0 < 0) { cur0 = i; curlen = 0.0f; }
            curlen += (float)sqrt(dx * dx + dy * dy);
            if (curlen > bestlen) { bestlen = curlen; best0 = cur0; best1 = i + 1; }
        } else {
            cur0 = -1;
        }
    }
    if (best1 < 0) return 0;
    m = best1 - best0 + 1;
    for (k = 0; k < m; k++) { g_px[k] = g_px[best0 + k]; g_py[k] = g_py[best0 + k]; }
    g_cum[0] = 0.0f;
    for (k = 1; k < m; k++) {
        float dx = g_px[k] - g_px[k - 1], dy = g_py[k] - g_py[k - 1];
        g_cum[k] = g_cum[k - 1] + (float)sqrt(dx * dx + dy * dy);
    }
    return m;
}

/* point and direction at arc length s along the run */
static void at_length(int m, float s, float *x, float *y, float *ang)
{
    int i = 1;
    float f, dx, dy;
    while (i < m - 1 && g_cum[i] < s) i++;
    dx = g_px[i] - g_px[i - 1];
    dy = g_py[i] - g_py[i - 1];
    f = g_cum[i] > g_cum[i - 1] ? (s - g_cum[i - 1]) / (g_cum[i] - g_cum[i - 1]) : 0.0f;
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    *x = g_px[i - 1] + dx * f;
    *y = g_py[i - 1] + dy * f;
    *ang = (float)atan2(dy, dx);
}

static float wrap_pi(float a)
{
    while (a > (float)M_PI) a -= 2.0f * (float)M_PI;
    while (a < -(float)M_PI) a += 2.0f * (float)M_PI;
    return a;
}

/* ------------------------------------------------------------ placing */

typedef struct { int cp; float x, y, a; } pglyph_t;
static pglyph_t g_pg[256];

/* name along the run, centred at arc length mid; 1 if placed */
static int place_along(int cls, const char *txt, int m, float mid)
{
    const float px = g_text_classes[cls].px;
    float tw = text_width(txt, px), s0, pen = 0.0f, prev = 0.0f, x0, y0, x1, y1, a;
    int reverse, n = 0, k, cp;
    const char *s = txt;

    if (tw <= 0.0f || g_cum[m - 1] < tw + 16.0f) return 0;
    s0 = mid - tw * 0.5f;
    if (s0 < 4.0f || s0 + tw > g_cum[m - 1] - 4.0f) return 0;
    at_length(m, s0, &x0, &y0, &a);
    at_length(m, s0 + tw, &x1, &y1, &a);
    reverse = x1 < x0;                      /* keep the text readable left to right */

    while ((cp = text_decode(&s)) != 0 && n < 256) {
        float adv = text_advance(cp, px), sx, sy, ang;
        float sl = reverse ? s0 + tw - (pen + adv * 0.5f) : s0 + pen + adv * 0.5f;
        at_length(m, sl, &sx, &sy, &ang);
        if (reverse) ang = wrap_pi(ang + (float)M_PI);
        if (n > 0 && fabs(wrap_pi(ang - prev)) > 0.55f) return 0;     /* too curved */
        prev = ang;
        g_pg[n].cp = cp; g_pg[n].x = sx; g_pg[n].y = sy; g_pg[n].a = ang;
        n++;
        pen += adv;
    }
    if (g_glyphs + n > MAX_GLYPHS) return 0;
    for (k = 0; k < n; k++) {
        float h = px * 0.55f;
        if (!box_free(g_pg[k].x - h, g_pg[k].y - h, g_pg[k].x + h, g_pg[k].y + h)) return 0;
    }
    for (k = 0; k < n; k++) {
        float h = px * 0.55f;
        box_mark(g_pg[k].x - h, g_pg[k].y - h, g_pg[k].x + h, g_pg[k].y + h);
        text_glyph(cls, g_pg[k].cp, g_pg[k].x, g_pg[k].y, g_pg[k].a);
    }
    g_glyphs += n;
    return 1;
}

static int place_point(int cls, const char *txt, float x, float y, float pad)
{
    const float px = g_text_classes[cls].px;
    float tw = text_width(txt, px), x0, y0, x1, y1;
    int n = 0;
    const char *s = txt;
    if (tw <= 0.0f) return 0;
    while (text_decode(&s)) n++;
    if (g_glyphs + n > MAX_GLYPHS) return 0;
    x0 = x - tw * 0.5f - pad; x1 = x + tw * 0.5f + pad;
    y0 = y - px * 0.6f - pad; y1 = y + px * 0.6f + pad;
    if (!box_free(x0, y0, x1, y1)) return 0;
    box_mark(x0, y0, x1, y1);
    text_string(cls, txt, x, y);
    g_glyphs += n;
    return 1;
}

static void place_arrows(int m, int rev)
{
    float s;
    float h = g_text_classes[TC_ARROW].px * 0.5f;
    for (s = ARROW_STEP * 0.5f; s < g_cum[m - 1] - 10.0f; s += ARROW_STEP) {
        float x, y, a;
        if (g_glyphs + 1 > MAX_GLYPHS) return;
        at_length(m, s, &x, &y, &a);
        if (rev) a = wrap_pi(a + (float)M_PI);
        if (!box_free(x - h, y - h, x + h, y + h)) continue;
        box_mark(x - h, y - h, x + h, y + h);
        text_glyph(TC_ARROW, 0x2192, x, y, a);
        g_glyphs++;
    }
}

/* --------------------------------------------------- street candidates */

typedef struct { tile_t *t; const label_t *l; float key; } cand_t;
static cand_t *g_cand;
static int g_ncand, g_ccap;

static int cmp_cand(const void *a, const void *b)
{
    float x = ((const cand_t *)a)->key, y = ((const cand_t *)b)->key;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void add_cand(tile_t *t, const label_t *l, float key)
{
    if (g_ncand >= g_ccap) {
        int cap = g_ccap ? g_ccap * 2 : 1024;
        cand_t *nc = (cand_t *)realloc(g_cand, (size_t)cap * sizeof(cand_t));
        if (!nc) return;
        g_cand = nc;
        g_ccap = cap;
    }
    g_cand[g_ncand].t = t;
    g_cand[g_ncand].l = l;
    g_cand[g_ncand].key = key;
    g_ncand++;
}

/* rough length in pixels, used only to sort */
static float tile_len_px(const tile_t *t, const label_t *l, double mpp)
{
    const float *p = t->lpts + 2 * l->pts;
    double len = 0;
    uint32_t i;
    for (i = 0; i + 1 < l->npts; i++) {
        double dx = p[2 * i + 2] - p[2 * i], dy = p[2 * i + 3] - p[2 * i + 1];
        len += sqrt(dx * dx + dy * dy);
    }
    return (float)(len / mpp);
}

static int point_on_screen(const camera_t *cam, const tile_t *t, const label_t *l, float *x, float *y)
{
    to_screen(cam, t, t->lpts[2 * l->pts], t->lpts[2 * l->pts + 1], x, y);
    return *x >= 0 && *y >= g_min_y && *x < cam->w && *y < cam->h;
}

/* ------------------------------------------------------------ POI icons */

static float g_poi_xy[2 * POI_MAX];
static unsigned char g_poi_cls[POI_MAX];
static const char *g_poi_txt[POI_MAX];
static int g_npoi;

int labels_pois(const float **sxy, const unsigned char **cls)
{
    *sxy = g_poi_xy;
    *cls = g_poi_cls;
    return g_npoi;
}

/* --------------------------------------------------------------- frame */

void labels_frame(const camera_t *cam, tile_t **tiles, int n, int *placed)
{
    const float zoom = (float)cam_zoom(cam);
    int i, k, cls, kind;
    int count = 0;

    if (placed) *placed = 0;
    g_npoi = 0;
    if (!text_ready()) return;
    g_min_y = cam->tilt > 1.0 ? (float)(cam->h * 0.2) : 0.0f;
    text_begin();
    grid_reset(cam->w, cam->h);
    memset(g_names, 0, sizeof(g_names));
    g_glyphs = 0;

    /* 1. towns, biggest first */
    for (kind = LK_TOWN_L; kind >= LK_TOWN_S; kind--) {
        float zmin = kind == LK_TOWN_L ? Z_TOWN_L : kind == LK_TOWN_M ? Z_TOWN_M : Z_TOWN_S;
        cls = kind == LK_TOWN_L ? TC_TOWN_L : kind == LK_TOWN_M ? TC_TOWN_M : TC_TOWN_S;
        if (zoom < zmin) continue;
        for (i = 0; i < n; i++) {
            tile_t *t = tiles[i];
            for (k = 0; k < t->nlabels; k++) {
                const label_t *l = &t->labels[k];
                float x, y;
                if (l->kind != kind || l->text == LABEL_NO_TEXT) continue;
                if (!point_on_screen(cam, t, l, &x, &y)) continue;
                if (name_near(t->ltext + l->text, x, y)) continue;
                if (place_point(cls, t->ltext + l->text, x, y, 4.0f)) {
                    name_add(t->ltext + l->text, x, y);
                    count++;
                }
            }
        }
    }

    /* 1b. POI icons (the name comes later, below the street names) */
    g_npoi = 0;
    if (zoom >= 15.0f) {
        for (i = 0; i < n && g_npoi < POI_MAX; i++) {
            tile_t *t = tiles[i];
            for (k = 0; k < t->nlabels && g_npoi < POI_MAX; k++) {
                const label_t *l = &t->labels[k];
                float x, y;
                if (l->kind != LK_POI || l->rank >= SC_COUNT || zoom < k_sm_classes[l->rank].zmin) continue;
                if (!point_on_screen(cam, t, l, &x, &y)) continue;
                if (!box_free(x - POI_R, y - POI_R, x + POI_R, y + POI_R)) continue;
                box_mark(x - POI_R, y - POI_R, x + POI_R, y + POI_R);
                g_poi_xy[2 * g_npoi] = x;
                g_poi_xy[2 * g_npoi + 1] = y;
                g_poi_cls[g_npoi] = l->rank;
                g_poi_txt[g_npoi] = l->text != LABEL_NO_TEXT ? t->ltext + l->text : NULL;
                g_npoi++;
                count++;
            }
        }
    }

    /* 2. street names, important and long ones first */
    g_ncand = 0;
    for (i = 0; i < n; i++) {
        tile_t *t = tiles[i];
        for (k = 0; k < t->nlabels; k++) {
            const label_t *l = &t->labels[k];
            if (l->kind != LK_STREET || l->text == LABEL_NO_TEXT || l->npts < 2) continue;
            if (zoom < street_zmin(l->rank)) continue;
            add_cand(t, l, (float)l->rank * 100000.0f + tile_len_px(t, l, cam->mpp));
        }
    }
    qsort(g_cand, (size_t)g_ncand, sizeof(cand_t), cmp_cand);
    for (i = 0; i < g_ncand; i++) {
        const char *txt = g_cand[i].t->ltext + g_cand[i].l->text;
        int m = project_run(cam, g_cand[i].t, g_cand[i].l);
        float len, cx, cy, a;
        int tries;
        if (m < 2) continue;
        len = g_cum[m - 1];
        for (tries = 0; tries < 3; tries++) {
            float mid = tries == 0 ? len * 0.5f : tries == 1 ? len * 0.25f : len * 0.75f;
            at_length(m, mid, &cx, &cy, &a);
            if (name_near(txt, cx, cy)) continue;
            if (place_along(TC_STREET, txt, m, mid)) {
                name_add(txt, cx, cy);
                count++;
                break;
            }
            if (len < 500.0f) break;
        }
    }

    /* 3. rivers */
    if (zoom >= Z_RIVER) {
        for (i = 0; i < n; i++) {
            tile_t *t = tiles[i];
            for (k = 0; k < t->nlabels; k++) {
                const label_t *l = &t->labels[k];
                int m;
                float cx, cy, a;
                if (l->kind != LK_RIVER || l->text == LABEL_NO_TEXT) continue;
                m = project_run(cam, t, l);
                if (m < 2) continue;
                at_length(m, g_cum[m - 1] * 0.5f, &cx, &cy, &a);
                if (name_near(t->ltext + l->text, cx, cy)) continue;
                if (place_along(TC_RIVER, t->ltext + l->text, m, g_cum[m - 1] * 0.5f)) {
                    name_add(t->ltext + l->text, cx, cy);
                    count++;
                }
            }
        }
    }

    /* 4. one-way arrows */
    if (zoom >= Z_ARROW) {
        for (i = 0; i < n; i++) {
            tile_t *t = tiles[i];
            for (k = 0; k < t->nlabels; k++) {
                const label_t *l = &t->labels[k];
                int m;
                if (l->kind != LK_STREET || l->oneway == ONEWAY_NONE) continue;
                m = project_run(cam, t, l);
                if (m >= 2) place_arrows(m, l->oneway == ONEWAY_REV);
            }
        }
    }

    /* 4b. POI names under their icons */
    if (zoom >= Z_POI_NAME) {
        for (i = 0; i < g_npoi; i++) {
            const char *txt = g_poi_txt[i];
            float off = POI_R + g_text_classes[TC_STREET].px * 0.6f + CELL + 2.0f;   /* below the icon's grid cells */
            if (!txt || !txt[0]) continue;
            if (name_near_d(txt, g_poi_xy[2 * i], g_poi_xy[2 * i + 1], 200.0f)) continue;
            if (place_point(TC_STREET, txt, g_poi_xy[2 * i], g_poi_xy[2 * i + 1] + off, 1.0f))
                name_add(txt, g_poi_xy[2 * i], g_poi_xy[2 * i + 1]);
        }
    }

    /* 5. house numbers */
    if (zoom >= Z_HOUSE) {
        for (i = 0; i < n; i++) {
            tile_t *t = tiles[i];
            for (k = 0; k < t->nlabels; k++) {
                const label_t *l = &t->labels[k];
                float x, y;
                if (l->kind != LK_HOUSE || l->text == LABEL_NO_TEXT) continue;
                if (!point_on_screen(cam, t, l, &x, &y)) continue;
                if (name_near_d(t->ltext + l->text, x, y, SAME_HOUSE_DIST)) continue;
                if (place_point(TC_HOUSE, t->ltext + l->text, x, y, 1.0f)) {
                    name_add(t->ltext + l->text, x, y);
                    count++;
                }
            }
        }
    }

    text_draw(cam->w, cam->h);
    if (placed) *placed = count;
}

void labels_shutdown(void)
{
    free(g_grid); g_grid = NULL; g_gcap = 0;
    free(g_px); free(g_py); free(g_cum);
    g_px = g_py = g_cum = NULL; g_pcap = 0;
    free(g_cand); g_cand = NULL; g_ncand = g_ccap = 0;
}
