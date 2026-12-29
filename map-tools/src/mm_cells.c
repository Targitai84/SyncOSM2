/*
 * mapmaker: drawing cells. For each band of detail an object is simplified
 * for the band's largest zoom, objects too small to see there are dropped,
 * and the rest is cut along the quadtree down to the band's cell depth
 * (polygons: Sutherland-Hodgman per ring, lines: into runs). The crossing
 * with a cell side is computed the same way from both sides, so pieces of
 * neighbouring cells meet exactly.
 */
#include "mm.h"

/* ------------------------------------------------------------ spatial grid index */

#define OBJ_GRID_DEPTH 10
#define OBJ_GRID_SIZE  (1u << OBJ_GRID_DEPTH)

static uint32_t *g_ogrid_start;   /* per grid cell: first index in g_obj_sorted */
static uint32_t *g_ogrid_end;     /* per grid cell: past-the-end index */
static uint32_t *g_obj_sorted;    /* object indices grouped by grid cell of center */
static uint32_t *g_obj_large;     /* objects whose bbox exceeds 1 grid cell on an axis */
static size_t    g_nlarge;
static int       g_ogrid_built;

/* Large objects indexed by a coarse grid over their bboxes, so a region only
 * meets the large objects that can overlap it. An object spanning too many
 * coarse cells goes to the huge list, which is checked for every region. */
#define LARGE_GRID_DEPTH 7
#define LARGE_GRID_SIZE  (1u << LARGE_GRID_DEPTH)
#define LARGE_GRID_MAX_CELLS 64
static uint32_t *g_large_grid_start, *g_large_grid_end;  /* per coarse cell: range in g_large_sorted */
static uint32_t *g_large_sorted;   /* positions in g_obj_large, grouped by coarse cell */
static uint32_t *g_large_huge;     /* positions in g_obj_large spanning too many coarse cells */
static size_t    g_nlarge_huge;
static MM_TLS uint32_t *g_large_seen;    /* per thread: large position -> query stamp */
static MM_TLS uint32_t  g_large_gen;
static MM_TLS uint32_t *g_large_cand;    /* per thread: candidate large positions of a query */
static MM_TLS size_t    g_large_candcap;
static mm_mutex_t g_cells_stat_mu;
static int        g_cells_mu_init;

static uint32_t ogrid_cell(int32_t x, int32_t y)
{
    return sm_index(OBJ_GRID_DEPTH, y) * OBJ_GRID_SIZE + sm_index(OBJ_GRID_DEPTH, x);
}

void cells_build_grid(void)
{
    size_t i, nsmall = 0, nl = 0;
    uint32_t total = OBJ_GRID_SIZE * OBJ_GRID_SIZE, c, cur = 0;
    int64_t gs = sm_side(OBJ_GRID_DEPTH);
    uint32_t *cnt;
    if (!g_cells_mu_init) { mm_mutex_init(&g_cells_stat_mu); g_cells_mu_init = 1; }
    if (g_ogrid_built || !g_nobj) return;

    cnt = (uint32_t *)xcalloc(total, 4);
    g_ogrid_start = (uint32_t *)xmalloc(total * 4);
    g_ogrid_end = (uint32_t *)xmalloc(total * 4);
    {
        int lp = -1;
        double t0 = now_s(), last_log = t0;
        char extra[128];
        mm_progress("cells grid", 0, (uint64_t)g_nobj, "count objects", &lp);
        for (i = 0; i < g_nobj; i++) {
            const obj_t *o = &g_obj[i];
            int64_t w = (int64_t)o->bb[2] - o->bb[0];
            int64_t h = (int64_t)o->bb[3] - o->bb[1];
            if (w > gs || h > gs) {
                g_nlarge++;
            } else {
                int32_t cx = (int32_t)(((int64_t)o->bb[0] + o->bb[2]) / 2);
                int32_t cy = (int32_t)(((int64_t)o->bb[1] + o->bb[3]) / 2);
                cnt[ogrid_cell(cx, cy)]++;
                nsmall++;
            }
            if ((i & 0xFFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "objects %zu/%zu, small %zu, large %zu", i, g_nobj, nsmall, g_nlarge);
                mm_progress("cells grid", i, g_nobj, extra, &lp);
                if (nt - last_log > 30) { mm_logf("[4/6] cells grid count %d%% - %s (%.0f s)", lp, extra, nt - t0); last_log = nt; }
            }
        }
        snprintf(extra, sizeof extra, "objects %zu, small %zu, large %zu", g_nobj, nsmall, g_nlarge);
        mm_progress("cells grid", (uint64_t)g_nobj, (uint64_t)g_nobj, extra, &lp);
        mm_progress_end();
        mm_logf("[4/6] cells grid counted: %s in %.1f s", extra, now_s() - t0);
    }

    for (c = 0; c < total; c++) {
        g_ogrid_start[c] = cur;
        g_ogrid_end[c] = cur;
        cur += cnt[c];
    }
    xfree(cnt);

    g_obj_sorted = (uint32_t *)xmalloc(nsmall * 4 + 4);
    g_obj_large = (uint32_t *)xmalloc(g_nlarge * 4 + 4);
    {
        int lp = -1;
        double t0 = now_s(), last_log = t0;
        char extra[128];
        mm_progress("cells grid", 0, (uint64_t)g_nobj, "fill objects", &lp);
        for (i = 0; i < g_nobj; i++) {
            const obj_t *o = &g_obj[i];
            int64_t w = (int64_t)o->bb[2] - o->bb[0];
            int64_t h = (int64_t)o->bb[3] - o->bb[1];
            if (w > gs || h > gs) {
                g_obj_large[nl++] = (uint32_t)i;
            } else {
                int32_t cx = (int32_t)(((int64_t)o->bb[0] + o->bb[2]) / 2);
                int32_t cy = (int32_t)(((int64_t)o->bb[1] + o->bb[3]) / 2);
                uint32_t cell = ogrid_cell(cx, cy);
                g_obj_sorted[g_ogrid_end[cell]++] = (uint32_t)i;
            }
            if ((i & 0xFFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "objects %zu/%zu, large %zu", i, g_nobj, nl);
                mm_progress("cells grid", i, g_nobj, extra, &lp);
                if (nt - last_log > 30) { mm_logf("[4/6] cells grid fill %d%% - %s (%.0f s)", lp, extra, nt - t0); last_log = nt; }
            }
        }
        snprintf(extra, sizeof extra, "objects %zu, large %zu", g_nobj, nl);
        mm_progress("cells grid", (uint64_t)g_nobj, (uint64_t)g_nobj, extra, &lp);
        mm_progress_end();
        mm_logf("[4/6] cells grid filled: %s in %.1f s", extra, now_s() - t0);
    }

    /* coarse grid over the large objects (see the declarations above) */
    {
        uint32_t total = LARGE_GRID_SIZE * LARGE_GRID_SIZE, c;
        uint32_t *cnt = (uint32_t *)xcalloc(total, 4);
        size_t li, nentries = 0, nhuge = 0, nl = 0;
        g_large_grid_start = (uint32_t *)xmalloc(total * 4);
        g_large_grid_end = (uint32_t *)xmalloc(total * 4);
        for (li = 0; li < g_nlarge; li++) {
            const obj_t *o = &g_obj[g_obj_large[li]];
            uint32_t gx0 = sm_index(LARGE_GRID_DEPTH, o->bb[0]), gx1 = sm_index(LARGE_GRID_DEPTH, o->bb[2]);
            uint32_t gy0 = sm_index(LARGE_GRID_DEPTH, o->bb[1]), gy1 = sm_index(LARGE_GRID_DEPTH, o->bb[3]);
            uint32_t cells = (gx1 - gx0 + 1) * (gy1 - gy0 + 1), gx, gy;
            if (cells > LARGE_GRID_MAX_CELLS) { nhuge++; continue; }
            nentries += cells;
            for (gy = gy0; gy <= gy1; gy++) for (gx = gx0; gx <= gx1; gx++) cnt[gy * LARGE_GRID_SIZE + gx]++;
        }
        cur = 0;
        for (c = 0; c < total; c++) { g_large_grid_start[c] = cur; g_large_grid_end[c] = cur; cur += cnt[c]; }
        xfree(cnt);
        g_large_sorted = (uint32_t *)xmalloc(nentries * 4 + 4);
        g_large_huge = (uint32_t *)xmalloc(nhuge * 4 + 4);
        g_nlarge_huge = nhuge;
        for (li = 0; li < g_nlarge; li++) {
            const obj_t *o = &g_obj[g_obj_large[li]];
            uint32_t gx0 = sm_index(LARGE_GRID_DEPTH, o->bb[0]), gx1 = sm_index(LARGE_GRID_DEPTH, o->bb[2]);
            uint32_t gy0 = sm_index(LARGE_GRID_DEPTH, o->bb[1]), gy1 = sm_index(LARGE_GRID_DEPTH, o->bb[3]);
            uint32_t cells = (gx1 - gx0 + 1) * (gy1 - gy0 + 1), gx, gy;
            if (cells > LARGE_GRID_MAX_CELLS) { g_large_huge[nl++] = (uint32_t)li; continue; }
            for (gy = gy0; gy <= gy1; gy++) for (gx = gx0; gx <= gx1; gx++)
                g_large_sorted[g_large_grid_end[gy * LARGE_GRID_SIZE + gx]++] = (uint32_t)li;
        }
        mm_logf("cells: large objects %zu (%zu in coarse grid, %zu entries, %zu huge)",
                g_nlarge, g_nlarge - nhuge, nentries, nhuge);
    }

    g_ogrid_built = 1;
    printf("      spatial index: %zu objects in %ux%u grid (%zu large)\n",
           g_nobj, OBJ_GRID_SIZE, OBJ_GRID_SIZE, g_nlarge);
}

void cells_free_grid(void)
{
    xfree(g_ogrid_start); g_ogrid_start = NULL;
    xfree(g_ogrid_end);   g_ogrid_end = NULL;
    xfree(g_obj_sorted);  g_obj_sorted = NULL;
    xfree(g_obj_large);   g_obj_large = NULL;
    xfree(g_large_grid_start); g_large_grid_start = NULL;
    xfree(g_large_grid_end);   g_large_grid_end = NULL;
    xfree(g_large_sorted);     g_large_sorted = NULL;
    xfree(g_large_huge);       g_large_huge = NULL;
    g_nlarge = 0; g_nlarge_huge = 0;
    g_ogrid_built = 0;
    if (g_cells_mu_init) { mm_mutex_destroy(&g_cells_stat_mu); g_cells_mu_init = 0; }
}

/* ------------------------------------------------------------ band rules */

static int class_in_band(int c, int band)
{
    float z = k_sm_classes[c].zmin;
    if (c == SC_NONE || z >= 99) return 0;
    if (band == SMB_HIGH) return z >= 15;
    if (z >= 15) return 0;
    if (band == SMB_DETAIL) return 1;
    return z < k_sm_bands[band].zmax;
}

/* drawing order inside a cell: lower first */
static int draw_order(int c)
{
    static const uint8_t ord[SC_COUNT] = {
        0,
        /* water green urban industrial cemetery airport pedarea parking building */
        8, 5, 2, 3, 6, 4, 7, 7, 9,     /* green over urban/industrial (parks inside a residential area) */
        /* motorway trunk primary secondary tertiary unclassified residential living service track pedestrian */
        48, 47, 46, 45, 44, 42, 42, 41, 40, 39, 39,
        /* ferry rail river stream coastline runway border */
        36, 37, 31, 30, 32, 35, 50,
    };
    if (c >= SC_FIRST_POINT) return 60 + c;
    return ord[c];
}

/* ------------------------------------------------------------ cells being filled */

typedef struct {
    uint64_t key;
    buf_t    data;                 /* encoded objects */
    uint32_t *off;                 /* object start in data; order in ord */
    uint8_t  *ord;
    uint32_t nobj, objcap;
    uint32_t *labels;              /* global string ids, local index = position */
    uint32_t nlab, labcap;
} cell_t;

static MM_TLS cell_t  *g_cells;
static MM_TLS size_t   g_ncells, g_cellcap;
static MM_TLS uint32_t *g_ch;            /* hash key -> cell + 1 */
static MM_TLS size_t   g_chcap;
static long g_stat_objs[SM_NBANDS], g_stat_pieces[SM_NBANDS], g_stat_drop[SM_NBANDS];
static double g_stat_bytes[SM_NBANDS];
static MM_TLS long g_tls_objs, g_tls_pieces, g_tls_drop;
static MM_TLS double g_tls_bytes;
/* step 5 time buckets, thread-seconds summed over all threads:
 * 0 geometry load + simplify, 1 descend/clip/encode into cells,
 * 2 cell encode, 3 compress + write callback, 4 cells sort */
static double g_tm[5];
static MM_TLS double g_tls_tm[5];
/* fine buckets: 5 load geometry, 6 simplify, 7 clip, 8 cell_put */
static double g_tmf[4];
static MM_TLS double g_tls_tmf[4];

static size_t ch_slot(uint64_t key)
{
    return (size_t)((key * 0x9E3779B97F4A7C15ULL) >> 24) & (g_chcap - 1);
}

static cell_t *cell_get(uint64_t key)
{
    size_t k;
    if ((g_ncells + 1) * 2 > g_chcap) {
        size_t nc = g_chcap ? g_chcap * 2 : 4096, i;
        xfree(g_ch);
        g_chcap = nc;
        g_ch = (uint32_t *)xcalloc(nc, 4);
        for (i = 0; i < g_ncells; i++) {
            k = ch_slot(g_cells[i].key);
            while (g_ch[k]) k = (k + 1) & (g_chcap - 1);
            g_ch[k] = (uint32_t)i + 1;
        }
    }
    k = ch_slot(key);
    while (g_ch[k]) {
        if (g_cells[g_ch[k] - 1].key == key) return &g_cells[g_ch[k] - 1];
        k = (k + 1) & (g_chcap - 1);
    }
    GROW(g_cells, g_ncells, g_cellcap, 1024);
    memset(&g_cells[g_ncells], 0, sizeof(cell_t));
    g_cells[g_ncells].key = key;
    g_ch[k] = (uint32_t)g_ncells + 1;
    return &g_cells[g_ncells++];
}

static void cells_reset(void)
{
    size_t i;
    for (i = 0; i < g_ncells; i++) {
        buf_free(&g_cells[i].data);
        xfree(g_cells[i].off); xfree(g_cells[i].ord); xfree(g_cells[i].labels);
    }
    g_ncells = 0;
    if (g_ch) memset(g_ch, 0, g_chcap * 4);
}

/* ------------------------------------------------------------ geometry in doubles */

typedef struct { double *p; int n, cap; } ring_t;     /* x,y pairs */
typedef struct { ring_t *r; int n, cap; } geo_t;      /* rings (areas) or runs (lines) */

static void ring_push(ring_t *r, double x, double y)
{
    if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 64; r->p = (double *)xrealloc(r->p, (size_t)r->cap * 16); }
    r->p[2 * r->n] = x; r->p[2 * r->n + 1] = y;
    r->n++;
}
static ring_t *geo_new_ring(geo_t *g)
{
    if (g->n == g->cap) {
        int i, oc = g->cap;
        g->cap = g->cap ? g->cap * 2 : 4;
        g->r = (ring_t *)xrealloc(g->r, (size_t)g->cap * sizeof(ring_t));
        for (i = oc; i < g->cap; i++) memset(&g->r[i], 0, sizeof(ring_t));
    }
    g->r[g->n].n = 0;
    return &g->r[g->n++];
}

/* the crossing of p-q with the line x = v (axis 0) or y = v (axis 1): the
 * same result for p-q and q-p */
static void isect(double px, double py, double qx, double qy, int axis, double v, double *ox, double *oy)
{
    double t;
    if ((axis == 0 && px > qx) || (axis == 1 && py > qy)) { double tx = px, ty = py; px = qx; py = qy; qx = tx; qy = ty; }
    if (axis == 0) { t = (v - px) / (qx - px); *ox = v; *oy = py + t * (qy - py); }
    else           { t = (v - py) / (qy - py); *oy = v; *ox = px + t * (qx - px); }
}

/* rect r = x0,y0,x1,y1; plane k: 0 x>=x0, 1 x<=x1, 2 y>=y0, 3 y<=y1 */
static int inside_pl(double x, double y, const double *r, int k)
{
    switch (k) {
    case 0: return x >= r[0];
    case 1: return x <= r[2];
    case 2: return y >= r[1];
    default: return y <= r[3];
    }
}

static void clip_ring(const ring_t *in, const double *r, ring_t *out, ring_t *tmp)
{
    int k;
    const ring_t *src = in;
    ring_t *dst = tmp;
    for (k = 0; k < 4; k++) {
        int i;
        dst->n = 0;
        for (i = 0; i < src->n; i++) {
            int j = i + 1 == src->n ? 0 : i + 1;
            double ax = src->p[2 * i], ay = src->p[2 * i + 1], bx = src->p[2 * j], by = src->p[2 * j + 1];
            int ia = inside_pl(ax, ay, r, k), ib = inside_pl(bx, by, r, k);
            if (ia) ring_push(dst, ax, ay);
            if (ia != ib) {
                double ox, oy;
                isect(ax, ay, bx, by, k < 2 ? 0 : 1, k == 0 ? r[0] : k == 1 ? r[2] : k == 2 ? r[1] : r[3], &ox, &oy);
                ring_push(dst, ox, oy);
            }
        }
        src = dst;
        dst = dst == tmp ? out : tmp;
        if (src->n < 3) { out->n = 0; return; }
    }
    if (src != out) { out->n = 0; { int i; for (i = 0; i < src->n; i++) ring_push(out, src->p[2 * i], src->p[2 * i + 1]); } }
}

/* runs of a line inside the rect */
static void clip_line(const ring_t *in, const double *r, geo_t *out)
{
    int i;
    ring_t *cur = NULL;
    for (i = 0; i + 1 < in->n; i++) {
        double ax = in->p[2 * i], ay = in->p[2 * i + 1], bx = in->p[2 * i + 2], by = in->p[2 * i + 3];
        double t0 = 0, t1 = 1, dx = bx - ax, dy = by - ay;
        double pp[4] = { -dx, dx, -dy, dy }, qq[4] = { ax - r[0], r[2] - ax, ay - r[1], r[3] - ay };
        static const int axis[4] = { 0, 0, 1, 1 };
        int k, ok = 1, k0 = -1, k1 = -1;
        for (k = 0; k < 4 && ok; k++) {
            if (pp[k] == 0) { if (qq[k] < 0) ok = 0; }
            else {
                double t = qq[k] / pp[k];
                if (pp[k] < 0) { if (t > t1) ok = 0; else if (t > t0) { t0 = t; k0 = k; } }
                else { if (t < t0) ok = 0; else if (t < t1) { t1 = t; k1 = k; } }
            }
        }
        if (!ok || t0 >= t1) { cur = NULL; continue; }
        {
            double sx = ax + t0 * dx, sy = ay + t0 * dy, ex = ax + t1 * dx, ey = ay + t1 * dy;
            /* exact crossings with the side that cut (the same from both cells) */
            if (k0 >= 0) isect(ax, ay, bx, by, axis[k0], k0 == 0 ? r[0] : k0 == 1 ? r[2] : k0 == 2 ? r[1] : r[3], &sx, &sy);
            if (k1 >= 0) isect(ax, ay, bx, by, axis[k1], k1 == 0 ? r[0] : k1 == 1 ? r[2] : k1 == 2 ? r[1] : r[3], &ex, &ey);
            if (!cur || t0 > 0) { cur = geo_new_ring(out); ring_push(cur, sx, sy); }
            ring_push(cur, ex, ey);
            if (t1 < 1) cur = NULL;
        }
    }
}

/* ------------------------------------------------------------ emitting */

static MM_TLS int  g_band;
static MM_TLS int  g_cell_depth;

static int is_full_cell_ring(const ring_t *r, int64_t x0, int64_t y0, int64_t x1, int64_t y1)
{
    int k, mask = 0;
    if (r->n < 4 || r->n > 5) return 0;
    for (k = 0; k < r->n; k++) {
        int32_t x = (int32_t)floor(r->p[2 * k] + 0.5), y = (int32_t)floor(r->p[2 * k + 1] + 0.5);
        int bx = (x == x0) ? 0 : (x == x1) ? 1 : -1;
        int by = (y == y0) ? 0 : (y == y1) ? 2 : -1;
        if (bx < 0 || by < 0) return 0;
        mask |= 1 << (bx | by);
    }
    return mask == 0xF;
}

static void cell_put(uint64_t key, const obj_t *o, const geo_t *g, int is_area)
{
    double tcp = now_s();
    cell_t *c = cell_get(key);
    int64_t x0 = sm_x0(g_cell_depth, SM_KEY_IX(key)), y0 = sm_x0(g_cell_depth, SM_KEY_IY(key));
    int64_t side = sm_side(g_cell_depth);
    int i, nr = 0, nfull = 0, keep_full = 0, flags = o->flags;
    uint32_t lab = 0;
    static MM_TLS int32_t *ip;
    static MM_TLS int ipcap;
    /* rings as integers, repeated points dropped; cancelling full-cell pairs dropped */
    for (i = 0; i < g->n; i++) {
        if (g->r[i].n < (is_area ? 3 : (sc_is_point(o->cls) ? 1 : 2))) continue;
        if (is_area && g->n > 1 && is_full_cell_ring(&g->r[i], x0, y0, x0 + side, y0 + side)) nfull++;
        else nr++;
    }
    keep_full = (nfull & 1);
    nr += keep_full;
    if (!nr) { g_tls_tmf[3] += now_s() - tcp; return; }
    if (c->nobj >= c->objcap) {
        size_t nc = c->objcap ? c->objcap * 2 : 64;
        while (nc <= c->nobj) nc *= 2;
        c->off = (uint32_t *)xrealloc(c->off, nc * 4);
        c->ord = (uint8_t *)xrealloc(c->ord, nc);
        c->objcap = (uint32_t)nc;
    }
    c->off[c->nobj] = (uint32_t)c->data.n;
    c->ord[c->nobj] = (uint8_t)draw_order(o->cls);
    c->nobj++;
    if (o->label && (flags & SOF_LABEL) && !(g_band <= SMB_OV10 && sc_is_line(o->cls))) {
        uint32_t k;
        for (k = 0; k < c->nlab && c->labels[k] != o->label; k++) {}
        if (k == c->nlab) { GROW(c->labels, c->nlab, c->labcap, 32); c->labels[c->nlab++] = o->label; }
        lab = k;
    } else flags &= ~SOF_LABEL;
    if (nr > 1) flags |= SOF_RINGS; else flags &= ~SOF_RINGS;
    buf_u8(&c->data, (unsigned)o->cls);
    buf_u8(&c->data, (unsigned)flags);
    if (flags & SOF_LABEL) buf_varint(&c->data, lab);
    if (flags & SOF_RINGS) buf_varint(&c->data, (uint64_t)nr);
    for (i = 0; i < g->n; i++) {
        const ring_t *r = &g->r[i];
        int k, m = 0;
        if (r->n < (is_area ? 3 : (sc_is_point(o->cls) ? 1 : 2))) continue;
        if (is_area && g->n > 1 && is_full_cell_ring(r, x0, y0, x0 + side, y0 + side)) {
            if (!keep_full) continue;
            keep_full = 0;
        }
        if (r->n > ipcap) { ipcap = r->n * 2; ip = (int32_t *)xrealloc(ip, (size_t)ipcap * 8); }
        for (k = 0; k < r->n; k++) {
            int32_t x = (int32_t)floor(r->p[2 * k] + 0.5), y = (int32_t)floor(r->p[2 * k + 1] + 0.5);
            if (m && ip[2 * m - 2] == x && ip[2 * m - 1] == y) continue;
            ip[2 * m] = x; ip[2 * m + 1] = y;
            m++;
        }
        if (is_area && m > 1 && ip[0] == ip[2 * m - 2] && ip[1] == ip[2 * m - 1]) m--;
        if (m < 1) m = 1;
        buf_varint(&c->data, (uint64_t)m);
        buf_zz(&c->data, ip[0] - x0);
        buf_zz(&c->data, ip[1] - y0);
        for (k = 1; k < m; k++) { buf_zz(&c->data, (int64_t)ip[2 * k] - ip[2 * k - 2]); buf_zz(&c->data, (int64_t)ip[2 * k + 1] - ip[2 * k - 1]); }
    }
    g_tls_pieces++;
    g_tls_tmf[3] += now_s() - tcp;
}

static MM_TLS geo_t *g_lv[32];           /* scratch geometry per depth */
static MM_TLS ring_t g_tmp;

/* Clip geometry to a square, including when the starting region is already
   at the drawing cell depth. The destination must not alias the input. */
static void clip_geo_rect(const geo_t *g, const double *r, geo_t *out, int is_area)
{
    int i;
    out->n = 0;
    for (i = 0; i < g->n; i++) {
        if (is_area) {
            ring_t *rr = geo_new_ring(out);
            clip_ring(&g->r[i], r, rr, &g_tmp);
            if (rr->n < 3) out->n--;
        } else if (g->r[i].n == 1) {
            if (g->r[i].p[0] >= r[0] && g->r[i].p[0] < r[2] &&
                g->r[i].p[1] >= r[1] && g->r[i].p[1] < r[3]) {
                ring_t *rr = geo_new_ring(out);
                ring_push(rr, g->r[i].p[0], g->r[i].p[1]);
            }
        } else clip_line(&g->r[i], r, out);
    }
}

static void descend(const obj_t *o, int is_area, int d, uint32_t ix, uint32_t iy, const geo_t *g, const double *bb)
{
    int q;
    if (d == g_cell_depth) { cell_put(SM_KEY(g_band, d, ix, iy), o, g, is_area); return; }
    for (q = 0; q < 4; q++) {
        uint32_t cx = ix * 2 + (uint32_t)(q & 1), cy = iy * 2 + (uint32_t)(q >> 1);
        double r[4], cb[4];
        geo_t *out;
        int i, j;
        r[0] = (double)sm_x0(d + 1, cx); r[1] = (double)sm_x0(d + 1, cy);
        r[2] = r[0] + (double)sm_side(d + 1); r[3] = r[1] + (double)sm_side(d + 1);
        if (bb[2] < r[0] || bb[0] > r[2] || bb[3] < r[1] || bb[1] > r[3]) continue;
        if (bb[0] >= r[0] && bb[2] < r[2] && bb[1] >= r[1] && bb[3] < r[3]) {   /* all inside: no cutting */
            descend(o, is_area, d + 1, cx, cy, g, bb);
            continue;
        }
        if (!g_lv[d + 1]) g_lv[d + 1] = (geo_t *)xcalloc(1, sizeof(geo_t));
        out = g_lv[d + 1];
        {
            double tcl = now_s();
            clip_geo_rect(g, r, out, is_area);
            g_tls_tmf[2] += now_s() - tcl;
        }
        if (!out->n) continue;
        cb[0] = cb[1] = 1e18; cb[2] = cb[3] = -1e18;
        for (i = 0; i < out->n; i++) for (j = 0; j < out->r[i].n; j++) {
            double x = out->r[i].p[2 * j], y = out->r[i].p[2 * j + 1];
            if (x < cb[0]) cb[0] = x;
            if (x > cb[2]) cb[2] = x;
            if (y < cb[1]) cb[1] = y;
            if (y > cb[3]) cb[3] = y;
        }
        descend(o, is_area, d + 1, cx, cy, out, cb);    /* deeper levels use g_lv[d + 2 ...] */
    }
}

/* one object into the cells of the current band below the start square */
static MM_TLS geo_t g_src;
static MM_TLS int32_t *g_simp;
static MM_TLS size_t g_simpcap;

static void put_object(const obj_t *o, int start_depth, uint32_t sx, uint32_t sy,
                      const int32_t *loaded_pts)
{
    int is_area = sc_is_area(o->cls), i;
    double tz = k_sm_bands[g_band].zmax < 18 ? k_sm_bands[g_band].zmax : 18;
    double mpp = mpp_at(tz), bb[4];
    const int32_t *pts;
    uint32_t r, off = 0;
    int kept = 0;
        double tgeo;
    g_src.n = 0;
    if (g_band <= SMB_OV12 && !sc_is_point(o->cls)) {		/* too small to see in this band */
        double w = (double)o->bb[2] - o->bb[0], h = (double)o->bb[3] - o->bb[1];
        if (is_area ? w * h < 36.0 * mpp * mpp : sqrt(w * w + h * h) < 2.0 * mpp) { g_tls_drop++; return; }
    }
    tgeo = now_s();
    pts = loaded_pts ? loaded_pts : obj_points_load(o);
    {
        double tl = now_s();
        g_tls_tmf[0] += tl - tgeo;
        g_tls_tm[0] += tl - tgeo;
        tgeo = tl;
    }
    for (r = 0; r < o->nrings; r++) {
        int n = o->nrings > 1 ? (int)g_ringlen[o->rings + r] : (int)o->npts, m;
        ring_t *rr;
        GROW(g_simp, (size_t)n * 2, g_simpcap, 4096);
        memcpy(g_simp, pts + 2 * off, (size_t)n * 8);
        off += (uint32_t)n;
        m = sc_is_point(o->cls) ? 1 : is_area ? simplify_ring(g_simp, n, 1.0 * mpp) : simplify_line(g_simp, n, 0.6 * mpp);
        if (is_area && (m < 3 || fabs(ring_area2(g_simp, m)) * 0.5 < (g_band <= SMB_OV12 ? 36.0 * mpp * mpp : 0))) continue;
        if (!is_area && !sc_is_point(o->cls) && m < 2) continue;
        rr = geo_new_ring(&g_src);
        for (i = 0; i < m; i++) ring_push(rr, g_simp[2 * i], g_simp[2 * i + 1]);
        kept++;
    }
    if (!kept) { double tn = now_s(); g_tls_tm[0] += tn - tgeo; g_tls_tmf[1] += tn - tgeo; g_tls_drop++; return; }
    bb[0] = o->bb[0]; bb[1] = o->bb[1]; bb[2] = o->bb[2]; bb[3] = o->bb[3];
    g_tls_objs++;
    {
        double td = now_s();
        g_tls_tmf[1] += td - tgeo;
        g_tls_tm[0] += td - tgeo;
        if (start_depth == g_cell_depth) {
            /* Region depth can equal the OV12 cell depth. In that case
               descend() would emit the original, uncut object immediately. */
            double rbox[4];
            geo_t *out;
            rbox[0] = (double)sm_x0(start_depth, sx);
            rbox[1] = (double)sm_x0(start_depth, sy);
            rbox[2] = rbox[0] + (double)sm_side(start_depth);
            rbox[3] = rbox[1] + (double)sm_side(start_depth);
            if (!g_lv[start_depth]) g_lv[start_depth] = (geo_t *)xcalloc(1, sizeof(geo_t));
            out = g_lv[start_depth];
            clip_geo_rect(&g_src, rbox, out, is_area);
            if (out->n) cell_put(SM_KEY(g_band, start_depth, sx, sy), o, out, is_area);
        } else descend(o, is_area, start_depth, sx, sy, &g_src, bb);
        g_tls_tm[1] += now_s() - td;
    }
}

/* ------------------------------------------------------------ writing a band */

static int cmp_cellkey(const void *a, const void *b)
{
    uint64_t x = ((const cell_t *)a)->key, y = ((const cell_t *)b)->key;
    return x < y ? -1 : x > y;
}

static void flush_cells(void (*put)(uint64_t key, const buf_t *b))
{
    size_t i;
    int m;
    buf_t out = { 0, 0, 0 };
    uint32_t *idx = NULL;
    size_t idxcap = 0;
    {
        double ts = now_s();
        qsort(g_cells, g_ncells, sizeof(cell_t), cmp_cellkey);
        g_tls_tm[4] += now_s() - ts;
    }
    for (i = 0; i < g_ncells; i++) {
        cell_t *c = &g_cells[i];
        uint32_t k;
        double te;
        if (!c->nobj) continue;
        te = now_s();
        out.n = 0;
        buf_varint(&out, c->nlab);
        for (k = 0; k < c->nlab; k++) {
            const char *s = str_get(c->labels[k]);
            size_t l = strlen(s);
            buf_varint(&out, l);
            buf_put(&out, s, l);
        }
        buf_varint(&out, c->nobj);
        GROW(idx, c->nobj, idxcap, 1024);
        {
            /* stable counting sort by draw order */
            uint32_t cnt[256], pos[256], b, sum = 0, maxb = 0;
            for (k = 0; k < c->nobj; k++) if (c->ord[k] > maxb) maxb = c->ord[k];
            memset(cnt, 0, (maxb + 1) * sizeof(cnt[0]));
            for (k = 0; k < c->nobj; k++) cnt[c->ord[k]]++;
            for (b = 0; b <= maxb; b++) { pos[b] = sum; sum += cnt[b]; }
            for (k = 0; k < c->nobj; k++) idx[pos[c->ord[k]]++] = (uint32_t)k;
        }
        for (k = 0; k < c->nobj; k++) {
            uint32_t j = idx[k], end = j + 1 < c->nobj ? c->off[j + 1] : (uint32_t)c->data.n;
            buf_put(&out, c->data.p + c->off[j], end - c->off[j]);
        }
        g_tls_bytes += (double)out.n;
        te = now_s() - te;
        g_tls_tm[2] += te;
        te = now_s();
        put(c->key, &out);
        g_tls_tm[3] += now_s() - te;
    }
    xfree(idx);
    buf_free(&out);
    cells_reset();
    if (g_cells_mu_init) mm_mutex_lock(&g_cells_stat_mu);
    g_stat_objs[g_band] += g_tls_objs;
    g_stat_pieces[g_band] += g_tls_pieces;
    g_stat_drop[g_band] += g_tls_drop;
    g_stat_bytes[g_band] += g_tls_bytes;
    for (m = 0; m < 5; m++) { g_tm[m] += g_tls_tm[m]; g_tls_tm[m] = 0; }
    for (m = 0; m < 4; m++) { g_tmf[m] += g_tls_tmf[m]; g_tls_tmf[m] = 0; }
    if (g_cells_mu_init) mm_mutex_unlock(&g_cells_stat_mu);
}

static void cells_put_region_obj(const obj_t *o, int band, uint64_t region_key, int region_depth,
                                 int64_t rx0, int64_t ry0, int64_t rs)
{
    const int32_t *pts = NULL;
    if (!class_in_band(o->cls, band)) return;
    if (o->bb[2] < rx0 || o->bb[0] >= rx0 + rs || o->bb[3] < ry0 || o->bb[1] >= ry0 + rs) return;
    if (sc_is_point(o->cls)) {
        pts = obj_points_load(o);
        if (!in_square(pts[0], pts[1], region_key)) return;
    }
    put_object(o, region_depth, SM_KEY_IX(region_key), SM_KEY_IY(region_key), pts);
}

static int cmp_large_pos(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* index bands: region_key 0 = the whole map; region bands: the region square */
void cells_write_band(int band, uint64_t region_key, int region_depth, void (*put)(uint64_t key, const buf_t *b))
{
    size_t i;
    g_band = band;
    g_cell_depth = k_sm_bands[band].depth;
    g_tls_objs = 0; g_tls_pieces = 0; g_tls_drop = 0; g_tls_bytes = 0;
    if (region_key && g_ogrid_built) {
        int64_t rx0 = sm_x0(region_depth, SM_KEY_IX(region_key));
        int64_t ry0 = sm_x0(region_depth, SM_KEY_IY(region_key));
        int64_t rs = sm_side(region_depth);
        int64_t gs = sm_side(OBJ_GRID_DEPTH);
        uint32_t gx0 = sm_index(OBJ_GRID_DEPTH, rx0 - gs);
        uint32_t gy0 = sm_index(OBJ_GRID_DEPTH, ry0 - gs);
        uint32_t gx1 = sm_index(OBJ_GRID_DEPTH, rx0 + rs - 1 + gs);
        uint32_t gy1 = sm_index(OBJ_GRID_DEPTH, ry0 + rs - 1 + gs);
        uint32_t gx, gy;
        for (gy = gy0; gy <= gy1; gy++) {
            for (gx = gx0; gx <= gx1; gx++) {
                uint32_t cell = gy * OBJ_GRID_SIZE + gx;
                uint32_t s = g_ogrid_start[cell], e = g_ogrid_end[cell];
                for (i = s; i < e; i++)
                    cells_put_region_obj(&g_obj[g_obj_sorted[i]], band, region_key, region_depth, rx0, ry0, rs);
            }
        }
        /* large objects that can overlap this region, in the original order:
         * coarse-grid candidates (each once) merged with the huge list */
        {
            size_t ncand = 0, ci = 0, hi2 = 0;
            uint32_t gx0l = sm_index(LARGE_GRID_DEPTH, rx0), gx1l = sm_index(LARGE_GRID_DEPTH, rx0 + rs - 1);
            uint32_t gy0l = sm_index(LARGE_GRID_DEPTH, ry0), gy1l = sm_index(LARGE_GRID_DEPTH, ry0 + rs - 1);
            uint32_t gx, gy;
            if (!g_large_seen) g_large_seen = (uint32_t *)xcalloc(g_nlarge ? g_nlarge : 1, 4);
            if (++g_large_gen == 0) { memset(g_large_seen, 0, g_nlarge * 4); g_large_gen = 1; }
            for (gy = gy0l; gy <= gy1l; gy++) for (gx = gx0l; gx <= gx1l; gx++) {
                uint32_t cell = gy * LARGE_GRID_SIZE + gx, s = g_large_grid_start[cell], e = g_large_grid_end[cell];
                for (i = s; i < e; i++) {
                    uint32_t li = g_large_sorted[i];
                    if (g_large_seen[li] == g_large_gen) continue;
                    g_large_seen[li] = g_large_gen;
                    GROW(g_large_cand, ncand, g_large_candcap, 256);
                    g_large_cand[ncand++] = li;
                }
            }
            if (ncand > 1) qsort(g_large_cand, ncand, 4, cmp_large_pos);
            while (ci < ncand || hi2 < g_nlarge_huge) {
                uint32_t li;
                if (hi2 >= g_nlarge_huge || (ci < ncand && g_large_cand[ci] < g_large_huge[hi2])) li = g_large_cand[ci++];
                else li = g_large_huge[hi2++];
                cells_put_region_obj(&g_obj[g_obj_large[li]], band, region_key, region_depth, rx0, ry0, rs);
            }
        }
    } else {
        int lp = -1;
        double t0 = now_s(), last_log = t0;
        char extra[128];
        if (!region_key) mm_progress("index cells", 0, (uint64_t)g_nobj, "start", &lp);
        for (i = 0; i < g_nobj; i++) {
            const obj_t *o = &g_obj[i];
            int d;
            uint32_t ix, iy;
            if (!region_key && (i & 0xFFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "objects %zu/%zu, band %d", i, g_nobj, band);
                mm_progress("index cells", i, g_nobj, extra, &lp);
                if (nt - last_log > 30) { mm_logf("[6/6] index band %d cells %d%% (%zu/%zu objects, %.0f s)", band, lp, i, g_nobj, nt - t0); last_log = nt; }
            }
            if (!class_in_band(o->cls, band)) continue;
            if (region_key) {
                int64_t x0 = sm_x0(region_depth, SM_KEY_IX(region_key)), y0 = sm_x0(region_depth, SM_KEY_IY(region_key));
                int64_t s = sm_side(region_depth);
                if (o->bb[2] < x0 || o->bb[0] >= x0 + s || o->bb[3] < y0 || o->bb[1] >= y0 + s) continue;
                const int32_t *pts = NULL;
                if (sc_is_point(o->cls)) {
                    pts = obj_points_load(o);
                    if (!in_square(pts[0], pts[1], region_key)) continue;
                }
                put_object(o, region_depth, SM_KEY_IX(region_key), SM_KEY_IY(region_key), pts);
                continue;
            }
            /* the deepest square (not below the cell depth) holding the whole object */
            for (d = g_cell_depth; d > 0; d--) {
                if (sm_index(d, o->bb[0]) == sm_index(d, o->bb[2]) && sm_index(d, o->bb[1]) == sm_index(d, o->bb[3])) break;
            }
            ix = sm_index(d, o->bb[0]); iy = sm_index(d, o->bb[1]);
            put_object(o, d, ix, iy, NULL);
        }
        if (!region_key) {
            snprintf(extra, sizeof extra, "objects %zu, band %d", g_nobj, band);
            mm_progress("index cells", (uint64_t)g_nobj, (uint64_t)g_nobj, extra, &lp);
            mm_progress_end();
            mm_logf("[6/6] index band %d cells done: %zu objects in %.1f s", band, g_nobj, now_s() - t0);
        }
    }
    flush_cells(put);
}

void cells_tls_free(void)
{
    int i, j;
    cells_reset();
    xfree(g_cells); g_cells = NULL; g_cellcap = 0;
    xfree(g_ch); g_ch = NULL; g_chcap = 0;
    for (i = 0; i < 32; i++) if (g_lv[i]) {
        for (j = 0; j < g_lv[i]->cap; j++) xfree(g_lv[i]->r[j].p);
        xfree(g_lv[i]->r);
        xfree(g_lv[i]);
        g_lv[i] = NULL;
    }
    xfree(g_tmp.p); g_tmp.p = NULL; g_tmp.n = g_tmp.cap = 0;
    for (j = 0; j < g_src.cap; j++) xfree(g_src.r[j].p);
    xfree(g_src.r); g_src.r = NULL; g_src.n = g_src.cap = 0;
    xfree(g_simp); g_simp = NULL; g_simpcap = 0;
    xfree(g_large_seen); g_large_seen = NULL; g_large_gen = 0;
    xfree(g_large_cand); g_large_cand = NULL; g_large_candcap = 0;
    obj_points_tls_free();
}

void cells_stats(void)
{
    int b;
    for (b = 0; b < SM_NBANDS; b++)
        printf("      band %d (zoom %4.1f-%4.1f): %8ld objects, %8ld pieces, %7ld too small, %7.1f MB raw\n",
               b, k_sm_bands[b].zmin, k_sm_bands[b].zmax > 50 ? 20.0 : k_sm_bands[b].zmax,
               g_stat_objs[b], g_stat_pieces[b], g_stat_drop[b], g_stat_bytes[b] / 1048576.0);
    mm_logf("cells time (thread-sum s): geometry %.1f, descend %.1f, cell sort %.1f, encode %.1f, compress+write %.1f",
            g_tm[0], g_tm[1], g_tm[4], g_tm[2], g_tm[3]);
    mm_logf("cells detail (thread-sum s): load %.1f, simplify %.1f, clip %.1f, cell_put %.1f",
            g_tmf[0], g_tmf[1], g_tmf[2], g_tmf[3]);
    printf("      cells time (sum over threads): geometry %.1f s, descend %.1f s, cell sort %.1f s, encode %.1f s, compress+write %.1f s\n",
           g_tm[0], g_tm[1], g_tm[4], g_tm[2], g_tm[3]);
}
