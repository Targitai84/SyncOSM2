/*
 * tiles.c -- cells of SyncOSM 2.0 maps: created on demand, built by a loader
 * thread, uploaded into one VBO each, freed when they leave the view.
 */

#include "tiles.h"
#include "smap.h"
#include "navlog.h"
#include "gl_inc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>

/* -------------------------------------------------------------------- */
/* state                                                                 */

static tile_t        **g_tiles;        /* every cell that exists now (list for sweeps) */
static int             g_ntiles, g_tcap;
static tile_t        **g_th;           /* hash (map, key) -> cell */
static int             g_thcap;
static size_t          g_budget;
static int             g_log_each;
static char            g_lang[16] = "en";

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thread;
static int             g_thread_ok;
static int             g_quit;
static tile_t        **g_stack;         /* queued cells, LIFO */
static int             g_stackcap;
static int             g_nstack;
static int             g_ready;         /* loader finished something */
static unsigned        g_frame;         /* selection counter (render thread writes, under g_mx) */

static tile_t        **g_list;          /* draw list for the current frame */
static int             g_nlist, g_listcap;

static size_t          g_gpu_bytes, g_cpu_bytes, g_lab_bytes;
static unsigned long   g_loads, g_load_ms, g_items;

/* -------------------------------------------------------------------- */
/* growable byte buffers (loader thread only)                            */

typedef struct { unsigned char *p; size_t n, cap; } buf_t;

static buf_t g_buf[STYLE_MAX_GROUPS];

static int buf_reserve(buf_t *b, size_t add)
{
    if (b->n + add <= b->cap) return 0;
    {
        size_t cap = b->cap ? b->cap : 4096;
        unsigned char *np;
        while (cap < b->n + add) cap *= 2;
        np = (unsigned char *)realloc(b->p, cap);
        if (!np) return -1;
        b->p = np;
        b->cap = cap;
    }
    return 0;
}

/* -------------------------------------------------------------------- */
/* geometry                                                              */

static void emit_line_vertex(buf_t *b, float x, float y, float ex, float ey)
{
    vtx_line_t *v = (vtx_line_t *)(b->p + b->n);
    float sx = ex * LINE_EXT_SCALE, sy = ey * LINE_EXT_SCALE;
    v->x = x;
    v->y = y;
    v->ex = (signed char)(sx < 0 ? sx - 0.5f : sx + 0.5f);
    v->ey = (signed char)(sy < 0 ? sy - 0.5f : sy + 0.5f);
    v->pad0 = v->pad1 = 0;
    b->n += sizeof(vtx_line_t);
}

static int build_line(buf_t *b, const int32_t *c, int npts, double ox, double oy)
{
    int i;
    if (buf_reserve(b, (size_t)(npts - 1) * 6 * sizeof(vtx_line_t)) != 0) return -1;
    for (i = 0; i + 1 < npts; i++) {
        double x0 = c[2 * i], y0 = c[2 * i + 1], x1 = c[2 * i + 2], y1 = c[2 * i + 3];
        double dx = x1 - x0, dy = y1 - y0;
        double len = sqrt(dx * dx + dy * dy);
        float ux, uy, nx, ny, ax, ay, bx, by;
        if (len < 1e-6) continue;
        ux = (float)(dx / len);
        uy = (float)(dy / len);
        nx = -uy;
        ny = ux;
        ax = (float)(x0 - ox); ay = (float)(y0 - oy);
        bx = (float)(x1 - ox); by = (float)(y1 - oy);
        /* square caps: the quad extends half a width past both ends, which
         * also closes the gaps at joints */
        emit_line_vertex(b, ax, ay, -ux + nx, -uy + ny);   /* A */
        emit_line_vertex(b, ax, ay, -ux - nx, -uy - ny);   /* B */
        emit_line_vertex(b, bx, by,  ux + nx,  uy + ny);   /* C */
        emit_line_vertex(b, bx, by,  ux + nx,  uy + ny);   /* C */
        emit_line_vertex(b, ax, ay, -ux - nx, -uy - ny);   /* B */
        emit_line_vertex(b, bx, by,  ux - nx,  uy - ny);   /* D */
    }
    return 0;
}

/* Triangle fan from vertex 0, wound counter-clockwise (a hole: clockwise).
 * The renderer fills it with the stencil (non-zero rule), so concave shapes
 * need no triangulation and a hole cancels the area around it. */
static int build_poly(buf_t *b, const int32_t *c, int npts, double ox, double oy, int hole)
{
    double area = 0.0;
    int i, n = npts;

    if (n >= 2 && c[0] == c[2 * (n - 1)] && c[1] == c[2 * (n - 1) + 1]) n--;   /* closing point */
    if (n < 3) return 0;
    for (i = 0; i < n; i++) {
        int j = (i + 1) % n;
        area += ((double)c[2 * i] - c[0]) * ((double)c[2 * j + 1] - c[1])
              - ((double)c[2 * j] - c[0]) * ((double)c[2 * i + 1] - c[1]);
    }
    if (area == 0.0) return 0;
    if (buf_reserve(b, (size_t)(n - 2) * 3 * sizeof(vtx_poly_t)) != 0) return -1;
    {
        vtx_poly_t *v = (vtx_poly_t *)(b->p + b->n);
        float x0 = (float)(c[0] - ox), y0 = (float)(c[1] - oy);
        for (i = 1; i + 1 < n; i++) {
            int ccw = (area > 0) != (hole != 0);
            int a = ccw ? i : n - i, d = ccw ? i + 1 : n - i - 1;
            v->x = x0; v->y = y0; v++;
            v->x = (float)(c[2 * a] - ox); v->y = (float)(c[2 * a + 1] - oy); v++;
            v->x = (float)(c[2 * d] - ox); v->y = (float)(c[2 * d + 1] - oy); v++;
        }
        b->n += (size_t)(n - 2) * 3 * sizeof(vtx_poly_t);
    }
    return 0;
}

/* -------------------------------------------------------------------- */
/* labels (loader thread)                                                */

typedef struct {
    uint8_t  kind, rank, oneway, merged;
    uint32_t text;                  /* offset in g_lt or LABEL_NO_TEXT */
    uint32_t pts;                   /* pair index into g_lp (absolute mg ints) */
    uint32_t npts;
} lab_b_t;

static lab_b_t *g_lb;  static int    g_nlb,  g_caplb;
static int32_t *g_lp;  static size_t g_nlp,  g_caplp;   /* counted in pairs */
static char    *g_lt;  static size_t g_nlt,  g_caplt;

static void *grow(void *p, size_t *cap, size_t need, size_t elem)
{
    size_t c = *cap ? *cap : 1024;
    void *np;
    if (need <= *cap) return p;
    while (c < need) c *= 2;
    np = realloc(p, c * elem);
    if (!np) return NULL;
    *cap = c;
    return np;
}

static int add_label(int kind, int rank, int oneway, const char *txt, size_t tlen,
                     const int32_t *c, int npts)
{
    lab_b_t *l;
    size_t lb_cap = (size_t)g_caplb;
    lab_b_t *nb = (lab_b_t *)grow(g_lb, &lb_cap, (size_t)g_nlb + 1, sizeof(lab_b_t));
    int32_t *np;
    if (!nb) return -1;
    g_lb = nb;
    g_caplb = (int)lb_cap;
    np = (int32_t *)grow(g_lp, &g_caplp, g_nlp + (size_t)npts, 2 * sizeof(int32_t));
    if (!np) return -1;
    g_lp = np;
    l = &g_lb[g_nlb];
    l->kind = (uint8_t)kind;
    l->rank = (uint8_t)rank;
    l->oneway = (uint8_t)oneway;
    l->merged = 0;
    l->text = LABEL_NO_TEXT;
    if (txt && tlen) {
        char *nt = (char *)grow(g_lt, &g_caplt, g_nlt + tlen + 1, 1);
        if (!nt) return -1;
        g_lt = nt;
        memcpy(g_lt + g_nlt, txt, tlen);
        g_lt[g_nlt + tlen] = '\0';
        l->text = (uint32_t)g_nlt;
        g_nlt += tlen + 1;
    }
    l->pts = (uint32_t)g_nlp;
    l->npts = (uint32_t)npts;
    memcpy(g_lp + 2 * g_nlp, c, (size_t)npts * 2 * sizeof(int32_t));
    g_nlp += (size_t)npts;
    g_nlb++;
    return 0;
}

/* append a run of points (optionally reversed, optionally without its first
 * point) to g_lp; returns the start pair index, or -1 */
static long append_run(uint32_t pts, uint32_t n, int reverse, int skip_first)
{
    size_t start = g_nlp, k;
    int32_t *np = (int32_t *)grow(g_lp, &g_caplp, g_nlp + n, 2 * sizeof(int32_t));
    if (!np) return -1;
    g_lp = np;
    for (k = skip_first ? 1 : 0; k < n; k++) {
        size_t src = reverse ? pts + (n - 1 - k) : pts + k;
        g_lp[2 * g_nlp] = g_lp[2 * src];
        g_lp[2 * g_nlp + 1] = g_lp[2 * src + 1];
        g_nlp++;
    }
    return (long)start;
}

static int same_pt(uint32_t a, uint32_t b) { return g_lp[2 * a] == g_lp[2 * b] && g_lp[2 * a + 1] == g_lp[2 * b + 1]; }

static int cmp_lab_text(const void *x, const void *y)
{
    const lab_b_t *a = &g_lb[*(const int *)x], *b = &g_lb[*(const int *)y];
    int r = strcmp(g_lt + a->text, g_lt + b->text);
    return r ? r : (int)a->oneway - (int)b->oneway;
}

/* Streets can be split at junctions: join pieces with the same name
 * that share an end point, so that the name has room along the line */
static void merge_streets(void)
{
    int *idx, n = 0, i, g0;
    idx = (int *)malloc((size_t)(g_nlb ? g_nlb : 1) * sizeof(int));
    if (!idx) return;
    for (i = 0; i < g_nlb; i++)
        if (g_lb[i].kind == LK_STREET && g_lb[i].text != LABEL_NO_TEXT && g_lb[i].npts >= 2)
            idx[n++] = i;
    qsort(idx, (size_t)n, sizeof(int), cmp_lab_text);
    for (g0 = 0; g0 < n; ) {
        int g1 = g0 + 1, a, b, joined, rounds = 0;
        while (g1 < n && !strcmp(g_lt + g_lb[idx[g1]].text, g_lt + g_lb[idx[g0]].text) &&
               g_lb[idx[g1]].oneway == g_lb[idx[g0]].oneway) g1++;
        if (g1 - g0 > 1 && g1 - g0 < 400) {
            for (a = g0; a < g1; a++) {
                lab_b_t *A = &g_lb[idx[a]];
                if (A->merged) continue;
                do {
                    joined = 0;
                    for (b = g0; b < g1 && rounds < 4000; b++) {
                        lab_b_t *B = &g_lb[idx[b]];
                        uint32_t as, ae, bs, be;
                        long run1, run2;
                        if (b == a || B->merged) continue;
                        rounds++;
                        as = A->pts; ae = A->pts + A->npts - 1;
                        bs = B->pts; be = B->pts + B->npts - 1;
                        /* one-way pieces keep their direction (the arrows depend on it) */
                        if (same_pt(ae, bs))      { run1 = append_run(A->pts, A->npts, 0, 0); run2 = append_run(B->pts, B->npts, 0, 1); }
                        else if (same_pt(as, be)) { run1 = append_run(B->pts, B->npts, 0, 0); run2 = append_run(A->pts, A->npts, 0, 1); }
                        else if (A->oneway != ONEWAY_NONE) continue;
                        else if (same_pt(ae, be)) { run1 = append_run(A->pts, A->npts, 0, 0); run2 = append_run(B->pts, B->npts, 1, 1); }
                        else if (same_pt(as, bs)) { run1 = append_run(B->pts, B->npts, 1, 0); run2 = append_run(A->pts, A->npts, 0, 1); }
                        else continue;
                        if (run1 < 0 || run2 < 0) { free(idx); return; }
                        A = &g_lb[idx[a]];          /* g_lb itself did not move, but be safe */
                        A->npts = A->npts + B->npts - 1;
                        A->pts = (uint32_t)run1;
                        B->merged = 1;
                        joined = 1;
                    }
                } while (joined && rounds < 4000);
            }
        }
        g0 = g1;
    }
    free(idx);
}

/* ---- SyncOSM 2.0 cell reader (smformat.h, SMB_CELL) */

typedef struct { const uint8_t *p, *e; int bad; } rd_t;
static uint64_t rd_varint(rd_t *r)
{
    uint64_t v = 0;
    int sh = 0;
    while (r->p < r->e) {
        uint8_t c = *r->p++;
        v |= (uint64_t)(c & 0x7F) << sh;
        if (!(c & 0x80)) return v;
        sh += 7;
        if (sh > 63) break;
    }
    r->bad = 1;
    return 0;
}
static int64_t rd_zz(rd_t *r) { uint64_t v = rd_varint(r); return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }

static int32_t *g_cp;               /* decoded points of one object (all rings) */
static size_t   g_cpcap;
static int     *g_rl;               /* ring lengths */
static size_t   g_rlcap;

/* the shown part of a 0x1F-separated name: the UI language, the native name,
 * English, or the first non-empty part */
static const char *name_part(const char *s, size_t len, int map, const char *lang, size_t *out_len)
{
    return smap_name_pick(s, len, map, lang, out_len);
}

/* point-in-ring (even-odd) */
static int ring_has_point(const int32_t *c, int n, double x, double y)
{
    int i, j, in = 0;
    for (i = 0, j = n - 1; i < n; j = i++) {
        double yi = c[2 * i + 1], yj = c[2 * j + 1];
        if ((yi > y) != (yj > y)) {
            double xi = c[2 * i], xj = c[2 * j];
            if (x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
        }
    }
    return in;
}

/* signed 2*area of a ring and its bounding box */
static double ring_area_bbox(const int32_t *c, int n, double *bb)
{
    double area = 0.0;
    double x0 = c[0], y0 = c[1], x1 = x0, y1 = y0;
    int i;
    for (i = 0; i < n; i++) {
        int j = (i + 1 == n) ? 0 : i + 1;
        double xi = c[2 * i], yi = c[2 * i + 1];
        double xj = c[2 * j], yj = c[2 * j + 1];
        if (xi < x0) x0 = xi;
        if (xi > x1) x1 = xi;
        if (yi < y0) y0 = yi;
        if (yi > y1) y1 = yi;
        area += (xi - c[0]) * (yj - c[1]) - (xj - c[0]) * (yi - c[1]);
    }
    bb[0] = x0; bb[1] = y0; bb[2] = x1; bb[3] = y1;
    return area;
}

/* find a point strictly inside ring c (avoiding vertices and boundary edges) */
static int ring_interior_point(const int32_t *c, int n, const double *bb, double *px, double *py)
{
    double ym = 0.5 * (bb[1] + bb[3]), y_lo = bb[1], y_test;
    double xs_stack[64], *xs = xs_stack;
    int i, nx = 0;
    for (i = 0; i < n; i++) {
        double y = c[2 * i + 1];
        if (y < ym && y > y_lo) y_lo = y;
    }
    y_test = 0.5 * (y_lo + ym);
    if (n > 64) {
        xs = (double *)malloc((size_t)n * sizeof(double));
        if (!xs) { *px = c[0] + 0.25; *py = c[1] + 0.25; return 0; }
    }
    for (i = 0; i < n; i++) {
        int j = (i + 1 == n) ? 0 : i + 1;
        double yi = c[2 * i + 1], yj = c[2 * j + 1];
        if ((yi > y_test) != (yj > y_test)) {
            double xi = c[2 * i], xj = c[2 * j];
            xs[nx++] = xi + (xj - xi) * (y_test - yi) / (yj - yi);
        }
    }
    if (nx >= 2) {
        int m, best = 0;
        double bestw = -1.0;
        for (i = 1; i < nx; i++) {
            double v = xs[i];
            int k = i - 1;
            while (k >= 0 && xs[k] > v) { xs[k + 1] = xs[k]; k--; }
            xs[k + 1] = v;
        }
        for (m = 0; m + 1 < nx; m += 2) {
            double w = xs[m + 1] - xs[m];
            if (w > bestw) { bestw = w; best = m; }
        }
        if (bestw > 0.0) {
            *px = 0.5 * (xs[best] + xs[best + 1]);
            *py = y_test;
            if (xs != xs_stack) free(xs);
            return 1;
        }
    }
    if (xs != xs_stack) free(xs);
    *px = c[0] + 0.25;
    *py = c[1] + 0.25;
    return 0;
}

/*
 * Walk the objects of a cell. pass 0: bbox of drawn coordinates; pass 1:
 * emit geometry and collect labels. Returns the number of used objects,
 * -1 on error.
 */
static int walk_cell(const unsigned char *data, size_t len, int64_t cx0, int64_t cy0, int pass,
                     double *bx0, double *by0, double *bx1, double *by1,
                     double ox, double oy, int map, const char *lang, int *bad)
{
    rd_t r;
    const uint8_t **ls;
    size_t *ll;
    uint64_t nl, no, i;
    int used = 0;
    r.p = data; r.e = data + len; r.bad = 0;
    nl = rd_varint(&r);
    if (nl > len) { *bad = 1; return 0; }
    ls = (const uint8_t **)malloc((size_t)(nl ? nl : 1) * sizeof(*ls));
    ll = (size_t *)malloc((size_t)(nl ? nl : 1) * sizeof(*ll));
    if (!ls || !ll) { free(ls); free(ll); return -1; }
    for (i = 0; i < nl && !r.bad; i++) {
        uint64_t l = rd_varint(&r);
        if (l > (uint64_t)(r.e - r.p)) { r.bad = 1; break; }
        ls[i] = r.p; ll[i] = (size_t)l;
        r.p += l;
    }
    no = rd_varint(&r);
    for (i = 0; i < no && !r.bad; i++) {
        int cls, fl, g, k, nr = 1, total = 0, lkind = -1;
        uint64_t lab = (uint64_t)-1;
        if (r.p + 2 > r.e) { r.bad = 1; break; }
        cls = *r.p++; fl = *r.p++;
        if (fl & SOF_LABEL) { lab = rd_varint(&r); if (lab >= nl) { r.bad = 1; break; } }
        if (fl & SOF_RINGS) nr = (int)rd_varint(&r);
        if (nr < 1 || nr > 100000) { r.bad = 1; break; }
        if ((size_t)nr > g_rlcap) { g_rlcap = (size_t)nr * 2; g_rl = (int *)realloc(g_rl, g_rlcap * sizeof(int)); if (!g_rl) { g_rlcap = 0; return -1; } }
        for (k = 0; k < nr && !r.bad; k++) {
            uint64_t np = rd_varint(&r), j;
            int64_t x, y;
            if (np == 0 || np > 10000000) { r.bad = 1; break; }
            if ((size_t)(total + np) > g_cpcap) {
                g_cpcap = (size_t)(total + np) * 2;
                g_cp = (int32_t *)realloc(g_cp, g_cpcap * 2 * sizeof(int32_t));
                if (!g_cp) { g_cpcap = 0; return -1; }
            }
            x = cx0 + rd_zz(&r); y = cy0 + rd_zz(&r);
            g_cp[2 * total] = (int32_t)x; g_cp[2 * total + 1] = (int32_t)y;
            for (j = 1; j < np; j++) {
                x += rd_zz(&r); y += rd_zz(&r);
                g_cp[2 * (total + j)] = (int32_t)x; g_cp[2 * (total + j) + 1] = (int32_t)y;
            }
            g_rl[k] = (int)np;
            total += (int)np;
        }
        if (r.bad) break;
        if (cls <= SC_NONE || cls >= SC_COUNT) continue;

        /* point labels: towns and house numbers */
        if (sc_is_point(cls)) {
            if (cls == SC_CITY) lkind = LK_TOWN_L;
            else if (cls == SC_TOWN) lkind = LK_TOWN_M;
            else if (cls == SC_VILLAGE || cls == SC_HAMLET || cls == SC_SUBURB) lkind = LK_TOWN_S;
            else if (cls == SC_HOUSENUM) lkind = LK_HOUSE;
            else if (cls >= SC_POI_FUEL && cls <= SC_POI_CARWASH) lkind = LK_POI;   /* icon, name if any */
            if (lkind < 0 || (lab == (uint64_t)-1 && lkind != LK_POI)) continue;
            if (pass == 0) {
                double x = g_cp[0], y = g_cp[1];
                if (x < *bx0) *bx0 = x;
                if (y < *by0) *by0 = y;
                if (x > *bx1) *bx1 = x;
                if (y > *by1) *by1 = y;
            } else {
                size_t tl = 0;
                const char *t = lab != (uint64_t)-1 ? name_part((const char *)ls[lab], ll[lab], map, lang, &tl) : NULL;
                if (lkind == LK_POI) {
                    if (add_label(lkind, cls, 0, t, tl, g_cp, 1) != 0) { free(ls); free(ll); return -1; }
                } else if (tl && add_label(lkind, 0, 0, t, tl, g_cp, 1) != 0) { free(ls); free(ll); return -1; }
            }
            used++;
            continue;
        }
        g = style_group_of_type((fl & SOF_RAMP) && style_group_of_type(SC_COUNT) >= 0 ? SC_COUNT : (uint32_t)cls);
        if (g < 0) continue;
        if (pass == 0) {
            for (k = 0; k < total; k++) {
                double x = g_cp[2 * k], y = g_cp[2 * k + 1];
                if (x < *bx0) *bx0 = x;
                if (y < *by0) *by0 = y;
                if (x > *bx1) *bx1 = x;
                if (y > *by1) *by1 = y;
            }
        } else if (g_style_groups[g].kind == GEOM_LINE) {
            int rank = style_road_rank(g), off = 0;
            for (k = 0; k < nr; k++) {
                const int32_t *c = g_cp + 2 * off;
                int n = g_rl[k];
                off += n;
                if (n < 2) continue;
                if (build_line(&g_buf[g], c, n, ox, oy) != 0) { free(ls); free(ll); return -1; }
                if (rank > 0) {
                    size_t tl = 0;
                    const char *t = lab != (uint64_t)-1 ? name_part((const char *)ls[lab], ll[lab], map, lang, &tl) : NULL;
                    int ow = (fl & SOF_ONEWAY) ? ONEWAY_FWD : ONEWAY_NONE;
                    if (((t && tl) || ow) && add_label(LK_STREET, rank, ow, t, tl, c, n) != 0) { free(ls); free(ll); return -1; }
                } else if (style_is_waterway(g) && lab != (uint64_t)-1) {
                    size_t tl;
                    const char *t = name_part((const char *)ls[lab], ll[lab], map, lang, &tl);
                    if (tl && add_label(LK_RIVER, 0, 0, t, tl, c, n) != 0) { free(ls); free(ll); return -1; }
                }
            }
        } else {
            int off = 0;
            if (nr == 1) {
                if (g_rl[0] >= 3 && build_poly(&g_buf[g], g_cp, g_rl[0], ox, oy, 0) != 0) { free(ls); free(ll); return -1; }
            } else {
                double area_stack[32], bb_stack[32 * 4];
                int off_stack[32];
                double *r_area = nr <= 32 ? area_stack : (double *)malloc((size_t)nr * sizeof(double));
                double *r_bb   = nr <= 32 ? bb_stack   : (double *)malloc((size_t)nr * 4 * sizeof(double));
                int    *r_off  = nr <= 32 ? off_stack  : (int *)malloc((size_t)nr * sizeof(int));
                if (!r_area || !r_bb || !r_off) {
                    if (nr > 32) { free(r_area); free(r_bb); free(r_off); }
                    free(ls); free(ll); return -1;
                }
                for (k = 0; k < nr; k++) {
                    r_off[k] = off;
                    if (g_rl[k] >= 3) r_area[k] = fabs(ring_area_bbox(g_cp + 2 * off, g_rl[k], r_bb + 4 * k));
                    else { r_area[k] = 0.0; r_bb[4 * k] = r_bb[4 * k + 1] = r_bb[4 * k + 2] = r_bb[4 * k + 3] = 0.0; }
                    off += g_rl[k];
                }
                for (k = 0; k < nr; k++) {
                    const int32_t *c = g_cp + 2 * r_off[k];
                    int n = g_rl[k], hole = 0, q;
                    double px, py, ak = r_area[k];
                    if (n < 3 || ak == 0.0) continue;
                    ring_interior_point(c, n, r_bb + 4 * k, &px, &py);
                    for (q = 0; q < nr; q++) {
                        double aq = r_area[q];
                        if (q == k || g_rl[q] < 3 || aq == 0.0) continue;
                        if (aq < ak - 1e-6) continue;
                        if (fabs(aq - ak) <= 1e-6 && q > k) continue;
                        if (px < r_bb[4 * q] || px > r_bb[4 * q + 2] || py < r_bb[4 * q + 1] || py > r_bb[4 * q + 3]) continue;
                        if (ring_has_point(g_cp + 2 * r_off[q], g_rl[q], px, py)) hole = !hole;
                    }
                    if (build_poly(&g_buf[g], c, n, ox, oy, hole) != 0) {
                        if (nr > 32) { free(r_area); free(r_bb); free(r_off); }
                        free(ls); free(ll); return -1;
                    }
                }
                if (nr > 32) { free(r_area); free(r_bb); free(r_off); }
            }
        }
        used++;
    }
    if (r.bad) *bad = 1;
    free(ls); free(ll);
    return used;
}

/* loader thread: cell -> vertex block + labels. */
static int build_tile(tile_t *t, const unsigned char *data, size_t len, int *items)
{
    int dep = SM_KEY_DEPTH(t->key);
    int64_t cx0 = sm_x0(dep, SM_KEY_IX(t->key)), cy0 = sm_x0(dep, SM_KEY_IY(t->key));
    double bx0 = 1e30, by0 = 1e30, bx1 = -1e30, by1 = -1e30;
    int bad = 0, g, used, k, nl;
    size_t total = 0, off = 0, npts = 0, ntext = 0;
    char lang[16];

    pthread_mutex_lock(&g_mx);
    snprintf(lang, sizeof(lang), "%s", g_lang);
    pthread_mutex_unlock(&g_mx);
    used = walk_cell(data, len, cx0, cy0, 0, &bx0, &by0, &bx1, &by1, 0, 0, t->map, lang, &bad);
    *items = used;
    if (bad) navlog("cell %s: malformed item data (stopped early)", t->name);
    if (used <= 0) return 0;

    t->ox = floor((bx0 + bx1) * 0.5);
    t->oy = floor((by0 + by1) * 0.5);
    for (g = 0; g < g_style_ngroups; g++) g_buf[g].n = 0;
    g_nlb = 0; g_nlp = 0; g_nlt = 0;
    bad = 0;
    if (walk_cell(data, len, cx0, cy0, 1, &bx0, &by0, &bx1, &by1, t->ox, t->oy, t->map, lang, &bad) < 0) {
        navlog("cell %s: out of memory while building geometry", t->name);
        return -1;
    }
    merge_streets();

    for (g = 0; g < g_style_ngroups; g++) total += g_buf[g].n;
    for (k = 0, nl = 0; k < g_nlb; k++) if (!g_lb[k].merged) { nl++; npts += g_lb[k].npts; }
    if (total == 0 && nl == 0) return 0;

    if (total) {
        t->cpu = (unsigned char *)malloc(total);
        if (!t->cpu) { navlog("cell %s: out of memory (%lu bytes)", t->name, (unsigned long)total); return -1; }
    }
    for (g = 0; g < g_style_ngroups; g++) {
        size_t vs = g_style_groups[g].kind == GEOM_LINE ? sizeof(vtx_line_t) : sizeof(vtx_poly_t);
        t->boff[g] = (uint32_t)off;
        t->cnt[g] = (uint32_t)(g_buf[g].n / vs);
        if (g_buf[g].n) memcpy(t->cpu + off, g_buf[g].p, g_buf[g].n);
        off += g_buf[g].n;
        if (g_style_groups[g].kind != GEOM_LINE && g_buf[g].n) {   /* extent, for the scissor */
            const vtx_poly_t *v = (const vtx_poly_t *)g_buf[g].p;
            size_t q, nv = g_buf[g].n / sizeof(vtx_poly_t);
            float *b = t->gbox[g];
            b[0] = b[1] = 1e30f; b[2] = b[3] = -1e30f;
            for (q = 0; q < nv; q++) {
                if (v[q].x < b[0]) b[0] = v[q].x;
                if (v[q].y < b[1]) b[1] = v[q].y;
                if (v[q].x > b[2]) b[2] = v[q].x;
                if (v[q].y > b[3]) b[3] = v[q].y;
            }
        }
    }
    t->bytes = total;
    {
        int wg = style_group_of_type(SC_WATER);
        int only_w = (wg >= 0 && t->cnt[wg] == 6 && nl == 0);
        if (only_w) {
            for (g = 0; g < g_style_ngroups; g++)
                if (g != wg && t->cnt[g] != 0) { only_w = 0; break; }
        }
        t->water_only_full = (uint8_t)only_w;
    }

    if (nl) {
        size_t lp = 0;
        int li = 0;
        ntext = g_nlt;
        t->labels = (label_t *)malloc((size_t)nl * sizeof(label_t));
        t->lpts = (float *)malloc(npts * 2 * sizeof(float));
        t->ltext = (char *)malloc(ntext ? ntext : 1);
        if (!t->labels || !t->lpts || !t->ltext) {
            free(t->labels); free(t->lpts); free(t->ltext);
            t->labels = NULL; t->lpts = NULL; t->ltext = NULL;
            navlog("cell %s: out of memory for labels", t->name);
        } else {
            if (ntext) memcpy(t->ltext, g_lt, ntext);
            for (k = 0; k < g_nlb; k++) {
                const lab_b_t *b = &g_lb[k];
                label_t *L;
                uint32_t q;
                if (b->merged) continue;
                L = &t->labels[li++];
                L->kind = b->kind; L->rank = b->rank; L->oneway = b->oneway; L->pad = 0;
                L->text = b->text;
                L->pts = (uint32_t)lp;
                L->npts = b->npts;
                for (q = 0; q < b->npts; q++) {
                    t->lpts[2 * lp] = (float)(g_lp[2 * (b->pts + q)] - t->ox);
                    t->lpts[2 * lp + 1] = (float)(g_lp[2 * (b->pts + q) + 1] - t->oy);
                    lp++;
                }
            }
            t->nlabels = nl;
            t->lbytes = (size_t)nl * sizeof(label_t) + npts * 2 * sizeof(float) + ntext;
        }
    }
    return 1;
}

static void free_labels(tile_t *t)
{
    free(t->labels); free(t->lpts); free(t->ltext);
    t->labels = NULL; t->lpts = NULL; t->ltext = NULL;
    t->nlabels = 0;
    g_lab_bytes -= t->lbytes;
    t->lbytes = 0;
}

static void *loader_main(void *arg)
{
    (void)arg;
    for (;;) {
        tile_t *t;
        int items = 0, rc, had_data;
        char name[sizeof(t->name)];
        size_t bytes;
        unsigned char *data;
        size_t len;
        long long t0, ms;

        pthread_mutex_lock(&g_mx);
        while (!g_quit && g_nstack == 0) pthread_cond_wait(&g_cv, &g_mx);
        if (g_quit) { pthread_mutex_unlock(&g_mx); break; }
        t = g_stack[--g_nstack];
        if (t->state != T_QUEUED) { pthread_mutex_unlock(&g_mx); continue; }
        if (t->last_wanted != g_frame) {          /* scrolled away meanwhile */
            t->state = T_NONE;
            pthread_mutex_unlock(&g_mx);
            continue;
        }
        t->state = T_LOADING;
        pthread_mutex_unlock(&g_mx);

        t0 = navlog_now_ms();
        data = smap_read(t->map, SMB_CELL, t->key, &len);
        had_data = data != NULL;
        rc = -1;
        if (data) {
            rc = build_tile(t, data, len, &items);
            free(data);
        } else if (len == 0) rc = 0;              /* the map has nothing there */
        ms = navlog_now_ms() - t0;

        pthread_mutex_lock(&g_mx);
        if (rc > 0) { t->state = T_CPU; g_cpu_bytes += t->bytes; g_lab_bytes += t->lbytes; }
        else if (rc == 0) t->state = T_EMPTY;
        else t->state = T_FAIL;
        if (had_data || rc < 0) {
            g_loads++;
            g_load_ms += (unsigned long)ms;
            g_items += (unsigned long)items;
        }
        g_ready = 1;
        /* The tile may be evicted after unlocking. */
        memcpy(name, t->name, sizeof(name));
        bytes = t->bytes;
        pthread_mutex_unlock(&g_mx);

        if ((g_log_each && had_data) || ms > 400)
            navlog("cell %s: %d objects, %lu KB vertices, %lld ms%s",
                   name, items, (unsigned long)(bytes / 1024), ms, rc < 0 ? " FAILED" : "");
    }
    return NULL;
}

/* -------------------------------------------------------------------- */

int tiles_band_for_zoom(double z)
{
    int b;
    for (b = SMB_OV8; b <= SMB_DETAIL; b++) if (z < k_sm_bands[b].zmax) return b;
    return SMB_DETAIL;
}

static void drop_gpu(tile_t *t);

void tiles_set_language(const char *lang)
{
    int i;
    pthread_mutex_lock(&g_mx);
    snprintf(g_lang, sizeof(g_lang), "%s", lang && *lang ? lang : "en");
    for (i = 0; i < g_ntiles; i++) {     /* labels carry the chosen language: build again */
        tile_t *t = g_tiles[i];
        if (t->state == T_CPU) { free(t->cpu); t->cpu = NULL; g_cpu_bytes -= t->bytes; free_labels(t); t->state = T_NONE; }
        else if (t->state == T_GPU) { drop_gpu(t); free_labels(t); t->state = T_NONE; }
    }
    pthread_mutex_unlock(&g_mx);
}

int tiles_init(size_t budget_bytes, int log_each)
{
    g_budget = budget_bytes;
    g_log_each = log_each;
    if (pthread_create(&g_thread, NULL, loader_main, NULL) != 0) {
        navlog("tiles: cannot start loader thread");
        return -1;
    }
    g_thread_ok = 1;
    navlog("tiles: cells on demand, cache budget %lu MB", (unsigned long)(budget_bytes >> 20));
    return 0;
}

static void drop_gpu(tile_t *t)
{
    if (t->vbo) {
        GLuint b = t->vbo;
        glDeleteBuffers(1, &b);
        t->vbo = 0;
        g_gpu_bytes -= t->bytes;
    }
}

/* ---- the cell table (caller holds g_mx) */

static unsigned th_hash(int map, uint64_t key)
{
    uint64_t h = (key ^ ((uint64_t)map << 59)) * 0x9E3779B97F4A7C15ULL;
    return (unsigned)(h >> 32);
}

static tile_t *th_find(int map, uint64_t key)
{
    unsigned i;
    if (!g_thcap) return NULL;
    i = th_hash(map, key) & (unsigned)(g_thcap - 1);
    while (g_th[i]) {
        if (g_th[i]->map == map && g_th[i]->key == key) return g_th[i];
        i = (i + 1) & (unsigned)(g_thcap - 1);
    }
    return NULL;
}

static void th_rebuild(int cap)
{
    int k;
    free(g_th);
    g_thcap = cap;
    g_th = (tile_t **)calloc((size_t)cap, sizeof(tile_t *));
    for (k = 0; k < g_ntiles; k++) {
        unsigned i = th_hash(g_tiles[k]->map, g_tiles[k]->key) & (unsigned)(cap - 1);
        while (g_th[i]) i = (i + 1) & (unsigned)(cap - 1);
        g_th[i] = g_tiles[k];
    }
}

static tile_t *tile_new(int map, uint64_t key)
{
    tile_t *t = (tile_t *)calloc(1, sizeof(tile_t));
    if (!t) return NULL;
    t->map = map;
    t->key = key;
    snprintf(t->name, sizeof(t->name), "%d/b%d/%u/%u,%u", map, SM_KEY_BAND(key), (unsigned)SM_KEY_DEPTH(key),
             (unsigned)SM_KEY_IX(key), (unsigned)SM_KEY_IY(key));
    if (g_ntiles == g_tcap) {
        int nc = g_tcap ? g_tcap * 2 : 256;
        tile_t **nl = (tile_t **)realloc(g_tiles, (size_t)nc * sizeof(tile_t *));
        if (!nl) { free(t); return NULL; }
        g_tiles = nl;
        g_tcap = nc;
    }
    t->slot = g_ntiles;
    g_tiles[g_ntiles++] = t;
    if (g_ntiles * 2 > g_thcap) th_rebuild(g_thcap ? g_thcap * 2 : 512);
    else {
        unsigned i = th_hash(map, key) & (unsigned)(g_thcap - 1);
        while (g_th[i]) i = (i + 1) & (unsigned)(g_thcap - 1);
        g_th[i] = t;
    }
    return t;
}

/* forget a cell completely (not queued, not loading) */
static void tile_free(tile_t *t)
{
    int s = t->slot;
    if (t->state == T_GPU) drop_gpu(t);
    else if (t->state == T_CPU) { free(t->cpu); g_cpu_bytes -= t->bytes; }
    free_labels(t);
    g_tiles[s] = g_tiles[--g_ntiles];
    g_tiles[s]->slot = s;
    free(t);
    th_rebuild(g_thcap);                 /* open addressing: rebuild instead of tombstones */
}

void tiles_shutdown(void)
{
    if (g_thread_ok) {
        pthread_mutex_lock(&g_mx);
        g_quit = 1;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mx);
        pthread_join(g_thread, NULL);
        g_thread_ok = 0;
    }
    pthread_mutex_lock(&g_mx);
    while (g_ntiles) {
        tile_t *t = g_tiles[g_ntiles - 1];
        free(t->cpu); t->cpu = NULL;
        free_labels(t);
        g_ntiles--;
        free(t);
    }
    free(g_tiles); free(g_th); free(g_stack); free(g_list);
    g_tiles = NULL; g_th = NULL; g_stack = NULL; g_list = NULL;
    g_tcap = g_thcap = g_stackcap = g_listcap = 0;
    free(g_lb); free(g_lp); free(g_lt);
    g_lb = NULL; g_lp = NULL; g_lt = NULL;
    g_caplb = 0; g_caplp = g_caplt = 0;
    pthread_mutex_unlock(&g_mx);
    {
        int i;
        for (i = 0; i < STYLE_MAX_GROUPS; i++) { free(g_buf[i].p); g_buf[i].p = NULL; g_buf[i].n = g_buf[i].cap = 0; }
    }
}

#define UNUSED_MS 4000          /* a cell not in the view this long is freed */

static void evict_locked(void)
{
    long long now = navlog_now_ms();
    static long long last_sweep;
    int i;
    /* cells that left the view go back soon, also below the budget: the
     * head unit shares RAM and GPU memory with everything else */
    if (now - last_sweep >= 500) {
        last_sweep = now;
        for (i = g_ntiles - 1; i >= 0; i--) {
            tile_t *t = g_tiles[i];
            if (t->state == T_QUEUED || t->state == T_LOADING || t->last_wanted == g_frame) continue;
            if (now - t->last_wanted_ms > UNUSED_MS || t->state == T_NONE) tile_free(t);
        }
    }
    while (g_gpu_bytes + g_cpu_bytes + g_lab_bytes > g_budget) {
        tile_t *victim = NULL;
        for (i = 0; i < g_ntiles; i++) {
            tile_t *t = g_tiles[i];
            if ((t->state == T_GPU || t->state == T_CPU) && t->last_wanted != g_frame) {
                unsigned age_t = t->state == T_GPU ? t->last_used : t->last_wanted;
                unsigned age_v = victim ? (victim->state == T_GPU ? victim->last_used : victim->last_wanted) : 0;
                if (!victim || age_t < age_v) victim = t;
            }
        }
        if (!victim) break;
        tile_free(victim);
    }
}

#define MAX_VIEW_CELLS 160      /* per band per map: a far 3D view is cut off */

static int want_cell(int map, uint64_t key, long long now, int *queued)
{
    tile_t *t = th_find(map, key);
    if (!t) {
        t = tile_new(map, key);
        if (!t) return 0;
    }
    t->last_wanted = g_frame;
    t->last_wanted_ms = now;
    switch (t->state) {
    case T_NONE:
        if (g_nstack == g_stackcap) {
            int nc = g_stackcap ? g_stackcap * 2 : 256;
            tile_t **ns = (tile_t **)realloc(g_stack, (size_t)nc * sizeof(tile_t *));
            if (!ns) return 0;
            g_stack = ns;
            g_stackcap = nc;
        }
        t->state = T_QUEUED;
        g_stack[g_nstack++] = t;
        (*queued)++;
        return 1;
    case T_QUEUED:
    case T_LOADING:
        return 1;
    case T_CPU: {
        GLuint b = 0;
        GLenum err;
        if (t->bytes == 0) {            /* labels only (house numbers, towns) */
            t->vbo = 0;
            t->state = T_GPU;
            break;
        }
        while ((err = glGetError()) != GL_NO_ERROR) {   /* not ours: clear it */
            static int told;
            if (!told++) navlog("GL: stale error 0x%04x before upload (ignored)", (unsigned)err);
        }
        glGenBuffers(1, &b);
        glBindBuffer(GL_ARRAY_BUFFER, b);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)t->bytes, t->cpu, GL_STATIC_DRAW);
        if ((err = glGetError()) != GL_NO_ERROR) {
            navlog("cell %s: VBO upload of %lu bytes failed, GL error 0x%04x",
                   t->name, (unsigned long)t->bytes, (unsigned)err);
            glDeleteBuffers(1, &b);
            return 0;           /* keep CPU data, retry next frame */
        }
        t->vbo = b;
        free(t->cpu);
        t->cpu = NULL;
        g_cpu_bytes -= t->bytes;
        g_gpu_bytes += t->bytes;
        t->state = T_GPU;
        break;
    }
    case T_GPU:
        break;
    default:
        return 0;
    }
    t->last_used = g_frame;
    if (g_nlist == g_listcap) {
        int nc = g_listcap ? g_listcap * 2 : 256;
        tile_t **nl = (tile_t **)realloc(g_list, (size_t)nc * sizeof(tile_t *));
        if (!nl) return 0;
        g_list = nl;
        g_listcap = nc;
    }
    g_list[g_nlist++] = t;
    return 0;
}

int tiles_prepare(const tiles_view_t *v, tile_t ***list, int *n)
{
    int m, pending = 0, queued = 0, bi;
    long long now = navlog_now_ms();
    pthread_mutex_lock(&g_mx);
    g_frame++;
    g_nlist = 0;
    for (bi = 0; bi < 2; bi++) {
        int band = bi == 0 ? v->band : SMB_HIGH;
        int d = k_sm_bands[band].depth;
        if (bi == 1 && (!v->hi || v->band != SMB_DETAIL)) break;
        for (m = 0; m < smap_count(); m++) {
            int32_t bb[4];
            double x0 = v->x0, y0 = v->y0, x1 = v->x1, y1 = v->y1;
            uint32_t ix0, ix1, iy0, iy1, ix, iy;
            int cnt = 0;
            smap_bbox(m, bb);
            if (x1 < bb[0] || x0 > bb[2] || y1 < bb[1] || y0 > bb[3]) continue;
            if (x0 < bb[0]) x0 = bb[0];
            if (y0 < bb[1]) y0 = bb[1];
            if (x1 > bb[2]) x1 = bb[2];
            if (y1 > bb[3]) y1 = bb[3];
            ix0 = sm_index(d, (int64_t)x0); ix1 = sm_index(d, (int64_t)x1);
            iy0 = sm_index(d, (int64_t)y0); iy1 = sm_index(d, (int64_t)y1);
            /* nearest rows first (the view centre), so a cut keeps the middle */
            {
                uint32_t cy = sm_index(d, (int64_t)((v->y0 + v->y1) * 0.5)), cx = sm_index(d, (int64_t)((v->x0 + v->x1) * 0.5));
                uint32_t r, rmax = 0;
                if (cy - iy0 > rmax) rmax = cy - iy0;
                if (iy1 - cy > rmax) rmax = iy1 - cy;
                if (cx - ix0 > rmax) rmax = cx - ix0;
                if (ix1 - cx > rmax) rmax = ix1 - cx;
                if (cy < iy0 || cy > iy1 || cx < ix0 || cx > ix1) { cy = (iy0 + iy1) / 2; cx = (ix0 + ix1) / 2; rmax = (ix1 - ix0) + (iy1 - iy0); }
                for (r = 0; r <= rmax && cnt < MAX_VIEW_CELLS; r++) {
                    for (iy = cy >= r ? cy - r : 0; iy <= cy + r && cnt < MAX_VIEW_CELLS; iy++) {
                        if (iy < iy0 || iy > iy1) continue;
                        for (ix = cx >= r ? cx - r : 0; ix <= cx + r; ix++) {
                            if (ix < ix0 || ix > ix1) continue;
                            if (iy != cy - r && iy != cy + r && ix != cx - r && ix != cx + r) continue;   /* the ring only */
                            pending += want_cell(m, SM_KEY(band, d, ix, iy), now, &queued);
                            if (++cnt >= MAX_VIEW_CELLS) break;
                        }
                    }
                }
            }
        }
    }
    /* the stack is LIFO: reverse the new requests so the view centre comes first */
    if (queued > 1) {
        int a = g_nstack - queued, b = g_nstack - 1;
        while (a < b) { tile_t *t = g_stack[a]; g_stack[a] = g_stack[b]; g_stack[b] = t; a++; b--; }
    }
    if (smap_count() > 1 && g_nlist > 1) {
        int i, j, w = 0;
        for (i = 0; i < g_nlist; i++) {
            tile_t *t = g_list[i];
            int drop = 0;
            if (t->water_only_full) {
                for (j = 0; j < g_nlist; j++) {
                    if (j != i && g_list[j]->key == t->key && !g_list[j]->water_only_full) { drop = 1; break; }
                }
            }
            if (!drop) g_list[w++] = t;
        }
        g_nlist = w;
    }
    evict_locked();
    if (queued) pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mx);

    *list = g_list;
    *n = g_nlist;
    return pending;
}

int tiles_take_ready(void)
{
    int r;
    pthread_mutex_lock(&g_mx);
    r = g_ready;
    g_ready = 0;
    pthread_mutex_unlock(&g_mx);
    return r;
}

void tiles_get_stats(tiles_stats_t *s)
{
    int i;
    memset(s, 0, sizeof(*s));
    pthread_mutex_lock(&g_mx);
    s->total = g_ntiles;
    for (i = 0; i < g_ntiles; i++) {
        switch (g_tiles[i]->state) {
        case T_GPU: s->gpu++; break;
        case T_CPU: s->cpu++; break;
        case T_QUEUED: s->queued++; break;
        case T_LOADING: s->loading++; break;
        default: break;
        }
    }
    s->gpu_bytes = g_gpu_bytes;
    s->cpu_bytes = g_cpu_bytes;
    s->label_bytes = g_lab_bytes;
    s->loads = g_loads;
    s->load_ms_total = g_load_ms;
    s->items_total = g_items;
    pthread_mutex_unlock(&g_mx);
}

void tiles_release_gpu(void)
{
    int i;
    pthread_mutex_lock(&g_mx);
    for (i = 0; i < g_ntiles; i++) {
        tile_t *t = g_tiles[i];
        if (t->state == T_GPU) { drop_gpu(t); free_labels(t); t->state = T_NONE; }
    }
    pthread_mutex_unlock(&g_mx);
}
