/*
 * mapmaker: reading .osm.pbf. Three passes over every file: relations
 * (which ways they need), nodes, ways. Several extracts become one map:
 * what is in more than one file (the strip along a border) is taken once,
 * by OSM id, so roads join into one graph.
 */
#include "mm.h"
#include <zlib.h>

#define MAXTAGS 256

/* ------------------------------------------------------------ protobuf */

typedef struct { const uint8_t *p, *e; } pb_t;

static uint64_t pb_varint(pb_t *b)
{
    uint64_t v = 0;
    int s = 0;
    while (b->p < b->e) {
        uint8_t c = *b->p++;
        v |= (uint64_t)(c & 0x7F) << s;
        if (!(c & 0x80)) return v;
        s += 7;
        if (s > 63) break;
    }
    return v;
}
static int64_t pb_zz(uint64_t v) { return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }
static int pb_next(pb_t *b, int *wt)
{
    uint64_t k;
    if (b->p >= b->e) return 0;
    k = pb_varint(b);
    *wt = (int)(k & 7);
    return (int)(k >> 3);
}
static pb_t pb_bytes(pb_t *b)
{
    pb_t r;
    uint64_t n = pb_varint(b);
    if (n > (uint64_t)(b->e - b->p)) n = (uint64_t)(b->e - b->p);
    r.p = b->p; r.e = b->p + n;
    b->p += n;
    return r;
}
static void pb_skip(pb_t *b, int wt)
{
    switch (wt) {
    case 0: pb_varint(b); break;
    case 1: b->p += 8; break;
    case 2: pb_bytes(b); break;
    case 5: b->p += 4; break;
    default: b->p = b->e; break;
    }
    if (b->p > b->e) b->p = b->e;
}

static int zinflate(uint8_t *out, size_t *olen, const uint8_t *in, size_t ilen)
{
    z_stream zs;
    int rc;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit(&zs) != Z_OK) return -1;
    zs.next_in = (Bytef *)in; zs.avail_in = (uInt)ilen;
    zs.next_out = out; zs.avail_out = (uInt)*olen;
    rc = inflate(&zs, Z_FINISH);
    *olen = zs.total_out;
    inflateEnd(&zs);
    return rc == Z_STREAM_END ? 0 : -1;
}

/* ------------------------------------------------------------ pbf header bbox */

/* one HeaderBBox message: left=1, right=2, top=3, bottom=4 (sint64 nanodegrees) */
static int hdr_bbox_parse(const uint8_t *p, size_t n, double bb[4])
{
    pb_t g = { p, p + n };
    int f, wt, found = 0;
    while ((f = pb_next(&g, &wt))) {
        if (f == 1 && wt == 2) {
            pb_t x = pb_bytes(&g);
            int bf, bwt, hl = 0, hr = 0, ht = 0, hb = 0;
            int64_t l = 0, r = 0, tt = 0, b = 0;
            double la0, lo0, la1, lo1;
            while ((bf = pb_next(&x, &bwt))) {
                if (bf == 1) { l = pb_zz(pb_varint(&x)); hl = 1; }
                else if (bf == 2) { r = pb_zz(pb_varint(&x)); hr = 1; }
                else if (bf == 3) { tt = pb_zz(pb_varint(&x)); ht = 1; }
                else if (bf == 4) { b = pb_zz(pb_varint(&x)); hb = 1; }
                else pb_skip(&x, bwt);
            }
            if (!(hl && hr && ht && hb)) continue;
            la0 = 1e-9 * (double)b; lo0 = 1e-9 * (double)l;
            la1 = 1e-9 * (double)tt; lo1 = 1e-9 * (double)r;
            if (la0 > la1) { double s = la0; la0 = la1; la1 = s; }
            if (lo0 > lo1) { double s = lo0; lo0 = lo1; lo1 = s; }
            if (!found) { bb[0] = la0; bb[1] = lo0; bb[2] = la1; bb[3] = lo1; found = 1; }
            else {
                if (la0 < bb[0]) bb[0] = la0;
                if (lo0 < bb[1]) bb[1] = lo0;
                if (la1 > bb[2]) bb[2] = la1;
                if (lo1 > bb[3]) bb[3] = lo1;
            }
        } else pb_skip(&g, wt);
    }
    return found;
}

static int hdr_read_file(const char *path, double bb[4])
{
    FILE *f = fopen(path, "rb");
    uint8_t hdr[4], *hb = NULL, *blob = NULL, *raw = NULL;
    size_t hbcap = 0, blobcap = 0, rawcap = 0;
    int found = 0;
    if (!f) return 0;
    for (;;) {
        uint32_t hl, dsize = 0;
        pb_t h, b;
        int fnum, wt, is_hdr = 0;
        if (fread(hdr, 1, 4, f) != 4) break;
        hl = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
        if (hl > 64 * 1024) break;
        if (hl > hbcap) { hbcap = hl; hb = (uint8_t *)realloc(hb, hbcap); if (!hb) break; }
        if (fread(hb, 1, hl, f) != hl) break;
        h.p = hb; h.e = hb + hl;
        while ((fnum = pb_next(&h, &wt))) {
            if (fnum == 1 && wt == 2) { pb_t s = pb_bytes(&h); is_hdr = (s.e - s.p) == 9 && !memcmp(s.p, "OSMHeader", 9); }
            else if (fnum == 3) dsize = (uint32_t)pb_varint(&h);
            else pb_skip(&h, wt);
        }
        if (dsize > 64u * 1024 * 1024) break;
        if (dsize > blobcap) { blobcap = dsize; blob = (uint8_t *)realloc(blob, blobcap); if (!blob) break; }
        if (fread(blob, 1, dsize, f) != dsize) break;
        if (!is_hdr) continue;                    /* OSMData: skip */
        b.p = blob; b.e = blob + dsize;
        {
            pb_t rawd = { 0, 0 }, zdata = { 0, 0 };
            uint64_t rsize = 0;
            while ((fnum = pb_next(&b, &wt))) {
                if (fnum == 1 && wt == 2) rawd = pb_bytes(&b);
                else if (fnum == 2) rsize = pb_varint(&b);
                else if (fnum == 3 && wt == 2) zdata = pb_bytes(&b);
                else pb_skip(&b, wt);
            }
            if (rawd.p) found = hdr_bbox_parse(rawd.p, (size_t)(rawd.e - rawd.p), bb);
            else if (zdata.p) {
                size_t ol = (size_t)rsize;
                if (rsize > 64u * 1024 * 1024) break;
                if (rsize > rawcap) { rawcap = (size_t)rsize; raw = (uint8_t *)realloc(raw, rawcap ? rawcap : 1); if (!raw) break; }
                if (zinflate(raw, &ol, zdata.p, (size_t)(zdata.e - zdata.p)) == 0)
                    found = hdr_bbox_parse(raw, ol, bb);
            }
        }
        break;                                    /* the header blob is the first one */
    }
    free(hb); free(blob); free(raw);
    fclose(f);
    return found;
}

int pbf_header_bbox(char **files, int nfiles, double bb[4])
{
    int i, any = 0;
    for (i = 0; i < nfiles; i++) {
        double b[4];
        if (!hdr_read_file(files[i], b)) continue;
        if (!any) { memcpy(bb, b, 4 * sizeof(double)); any = 1; }
        else {
            if (b[0] < bb[0]) bb[0] = b[0];
            if (b[1] < bb[1]) bb[1] = b[1];
            if (b[2] > bb[2]) bb[2] = b[2];
            if (b[3] > bb[3]) bb[3] = b[3];
        }
    }
    return any;
}

/* ------------------------------------------------------------ crop */

static int g_crop_on;
static int32_t g_crop[4], g_core[4];
static int g_data_have;
static int32_t g_data[4];
static uint64_t g_crop_dropped;

void pbf_set_crop(const double bb[4], double margin_km)
{
    int32_t x0, y0, x1, y1;
    double mm_margin, mx, mbot, mtop;
    geo_to_mg(bb[0], bb[1], &x0, &y0);
    geo_to_mg(bb[2], bb[3], &x1, &y1);
    if (x0 > x1) { int32_t s = x0; x0 = x1; x1 = s; }
    if (y0 > y1) { int32_t s = y0; y0 = y1; y1 = s; }
    g_core[0] = x0; g_core[1] = y0; g_core[2] = x1; g_core[3] = y1;
    mm_margin = margin_km * 1000.0;
    if (mm_margin < 0) mm_margin = 0;
    mx = mm_margin / m_per_mg((y0 + y1) / 2.0);
    mbot = mm_margin / m_per_mg(y0);
    mtop = mm_margin / m_per_mg(y1);
    g_crop[0] = (int32_t)floor(x0 - mx);
    g_crop[1] = (int32_t)floor(y0 - mbot);
    g_crop[2] = (int32_t)ceil(x1 + mx);
    g_crop[3] = (int32_t)ceil(y1 + mtop);
    g_crop_on = 1;
    g_data_have = 0;
    g_crop_dropped = 0;
}

void pbf_core_bbox(int32_t bb[4]) { memcpy(bb, g_core, sizeof(g_core)); }
int  pbf_crop_bbox(int32_t bb[4]) { if (g_crop_on) memcpy(bb, g_crop, sizeof(g_crop)); return g_crop_on; }
int  pbf_data_bbox(int32_t bb[4]) { if (g_data_have) memcpy(bb, g_data, sizeof(g_data)); return g_data_have; }
uint64_t pbf_crop_dropped(void) { return g_crop_dropped; }

/* ------------------------------------------------------------ nodes */

typedef struct { int64_t id; int32_t x, y; } node_t;
static node_t *g_nodes;
static size_t g_nsorted, g_node_direct_n, g_node_direct_cap;
static int g_node_direct_unsorted;
static int64_t g_node_direct_last;
static node_t *g_node_stage;
static size_t g_node_stage_n, g_node_stage_cap;
static int g_file, g_nfiles = 1;

#define NODE_RUN_CAP (1u << 20)        /* 16 MiB of staging nodes */
typedef struct { char path[700]; uint64_t n; } node_run_t;
static node_run_t *g_node_runs;
static size_t g_nnode_runs, g_node_run_cap;
static unsigned g_node_run_seq;
static uint64_t g_node_run_bytes, g_node_run_peak;

#define NODE_IDX_SHIFT 9
#define NODE_IDX_STEP  (1u << NODE_IDX_SHIFT)
static int64_t *g_node_idx;
static size_t   g_node_idx_cnt, g_node_idx_n;
static unsigned g_node_gen = 1;
static MM_TLS unsigned t_node_gen;
static MM_TLS size_t   g_node_hint;

static void node_idx_build(size_t n)
{
    size_t cnt, k;
    double t0 = now_s(), last_log = t0;
    int lastp = -1;
    char extra[128];
    free(g_node_idx);
    g_node_idx = NULL;
    g_node_idx_cnt = g_node_idx_n = 0;
    if (!n) return;
    cnt = (n + NODE_IDX_STEP - 1) >> NODE_IDX_SHIFT;
    g_node_idx = (int64_t *)malloc(cnt * sizeof(int64_t));
    if (!g_node_idx) return;
    if (cnt >= 200000) {
        for (k = 0; k < cnt; k++) {
            g_node_idx[k] = g_nodes[k << NODE_IDX_SHIFT].id;
            if ((k & 0xFFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "entries %zu/%zu", k, cnt);
                mm_progress("node index", k, cnt, extra, &lastp);
                if (nt - last_log > 30) {
                    mm_logf("[1/6] node index %d%% (%zu/%zu entries, %.0f s)", lastp, k, cnt, nt - t0);
                    last_log = nt;
                }
            }
        }
        snprintf(extra, sizeof extra, "entries %zu/%zu", cnt, cnt);
        mm_progress("node index", cnt, cnt, extra, &lastp);
        mm_progress_end();
    } else {
        for (k = 0; k < cnt; k++) g_node_idx[k] = g_nodes[k << NODE_IDX_SHIFT].id;
    }
    g_node_idx_cnt = cnt;
    g_node_idx_n = n;
    g_node_gen++;
    mm_logf("[1/6] node index built: %zu nodes -> %zu entries in %.1f s", n, cnt, now_s() - t0);
}

/* last index block and last found node: lookups of a way are mostly close */
static MM_TLS size_t g_node_last;
static MM_TLS int    g_node_last_ok;
static int node_find_in(size_t n, int64_t id, int32_t *xy)
{
    size_t lo = 0, hi = n;
    if (!n) return 0;
    if (t_node_gen != g_node_gen) { t_node_gen = g_node_gen; g_node_hint = 0; g_node_last_ok = 0; }
    if (xy && g_node_last_ok && g_node_last < n) {
        int64_t last_id = g_nodes[g_node_last].id;
        if (last_id == id) {
            xy[0] = g_nodes[g_node_last].x; xy[1] = g_nodes[g_node_last].y;
            return 1;
        }
        if (last_id < id && last_id > 0 && id - last_id <= 64) {
            size_t p = g_node_last + 1, e = p + 32;
            if (e > n) e = n;
            for (; p < e && g_nodes[p].id <= id; p++) {
                if (g_nodes[p].id == id) {
                    g_node_last = p;
                    xy[0] = g_nodes[p].x; xy[1] = g_nodes[p].y;
                    return 1;
                }
            }
        } else if (last_id > id && last_id - id <= 64) {
            size_t p = g_node_last;
            size_t e = p > 32 ? p - 32 : 0;
            while (p > e) {
                p--;
                if (g_nodes[p].id == id) {
                    g_node_last = p;
                    xy[0] = g_nodes[p].x; xy[1] = g_nodes[p].y;
                    return 1;
                }
                if (g_nodes[p].id < id) break;
            }
        }
    }
    if (n == g_node_idx_n && g_node_idx_cnt) {
        size_t ilo, ihi, b = g_node_hint;
        if (id < g_node_idx[0]) return 0;
        if (b < g_node_idx_cnt && id >= g_node_idx[b] &&
            (b + 1 >= g_node_idx_cnt || id < g_node_idx[b + 1])) {
            ilo = b;
        } else {
            ilo = 0; ihi = g_node_idx_cnt;
            while (ilo < ihi) {
                size_t im = (ilo + ihi) / 2;
                if (g_node_idx[im] <= id) ilo = im + 1; else ihi = im;
            }
            if (!ilo) return 0;
            ilo--;
            g_node_hint = ilo;
        }
        lo = ilo << NODE_IDX_SHIFT;
        hi = (ilo + 1) << NODE_IDX_SHIFT;
        if (hi > n) hi = n;
    }
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_nodes[m].id < id) lo = m + 1; else hi = m;
    }
    if (lo < n && g_nodes[lo].id == id) {
        if (xy) {
            xy[0] = g_nodes[lo].x; xy[1] = g_nodes[lo].y;
            g_node_last = lo; g_node_last_ok = 1;
        }
        return 1;
    }
    return 0;
}
int node_xy(int64_t id, int32_t *xy)
{
    g_mc.node_xy_calls++;
    if (node_find_in(g_nsorted, id, xy)) { g_mc.node_xy_hits++; return 1; }
    return 0;
}
static int node_xy_raw(int64_t id, int32_t *xy)
{
    return node_find_in(g_nsorted, id, xy);
}
int node_xy_q(int64_t id, int32_t *xy)
{
    return node_find_in(g_nsorted, id, xy);
}

static int cmp_node(const void *a, const void *b)
{
    int64_t x = ((const node_t *)a)->id, y = ((const node_t *)b)->id;
    return x < y ? -1 : x > y;
}

static void node_run_path(char *path, size_t cap)
{
    snprintf(path, cap, "%s/mm_nodes_%lld_%u_%u.tmp", g_opt.out,
             (long long)time(NULL), (unsigned)(uintptr_t)&g_node_runs, g_node_run_seq++);
}

static node_t *g_nsort_tmp;
static size_t g_nsort_tmpcap;
/* LSD radix sort by id (ids are non-negative); stable */
static void node_radix_sort(node_t *a, size_t n)
{
    static size_t cnt[1 << 16];
    size_t i, tmpcap;
    uint64_t maxid = 0;
    int pass, np = 1;
    if (n < 64) { qsort(a, n, sizeof(node_t), cmp_node); return; }
    if (n > g_nsort_tmpcap) {
        tmpcap = g_nsort_tmpcap ? g_nsort_tmpcap : (1u << 20);
        while (tmpcap < n) tmpcap *= 2;
        g_nsort_tmp = (node_t *)xrealloc(g_nsort_tmp, tmpcap * sizeof(node_t));
        g_nsort_tmpcap = tmpcap;
    }
    for (i = 0; i < n; i++) if ((uint64_t)a[i].id > maxid) maxid = (uint64_t)a[i].id;
    while (maxid >> (16 * np)) np++;
    for (pass = 0; pass < np; pass++) {
        node_t *src = (pass & 1) ? g_nsort_tmp : a;
        node_t *dst = (pass & 1) ? a : g_nsort_tmp;
        int sh = pass * 16;
        size_t sum = 0;
        memset(cnt, 0, sizeof cnt);
        for (i = 0; i < n; i++) cnt[((uint64_t)src[i].id >> sh) & 0xFFFF]++;
        for (i = 0; i < (1 << 16); i++) { size_t c = cnt[i]; cnt[i] = sum; sum += c; }
        for (i = 0; i < n; i++) dst[cnt[((uint64_t)src[i].id >> sh) & 0xFFFF]++] = src[i];
    }
    if (np & 1) memcpy(a, g_nsort_tmp, n * sizeof(node_t));
}

static void node_flush_run(void)
{
    FILE *f;
    size_t i, m = 0;
    node_run_t *r;
    if (!g_node_stage_n) return;
    node_radix_sort(g_node_stage, g_node_stage_n);
    for (i = 0; i < g_node_stage_n; i++) {
        if (m && g_node_stage[i].id == g_node_stage[m - 1].id) continue;
        g_node_stage[m++] = g_node_stage[i];
    }
    if (g_nnode_runs == g_node_run_cap) {
        size_t nc = g_node_run_cap ? g_node_run_cap * 2 : 16;
        g_node_runs = (node_run_t *)xrealloc(g_node_runs, nc * sizeof(node_run_t));
        g_node_run_cap = nc;
    }
    r = &g_node_runs[g_nnode_runs];
    node_run_path(r->path, sizeof(r->path));
    f = fopen(r->path, "wbx");
    if (!f) die("cannot create node sort run %s", r->path);
    if (m && fwrite(g_node_stage, sizeof(node_t), m, f) != m) die("cannot write node sort run %s", r->path);
    if (fclose(f) != 0) die("cannot close node sort run %s", r->path);
    r->n = m;
    g_nnode_runs++;
    g_node_run_bytes += (uint64_t)m * sizeof(node_t);
    if (g_node_run_bytes > g_node_run_peak) g_node_run_peak = g_node_run_bytes;
    g_node_stage_n = 0;
}

/* 0: the node came with an earlier input file */
static int node_add_impl(int64_t id, int32_t x, int32_t y, int check_dup)
{
    if (check_dup && g_nsorted && node_find_in(g_nsorted, id, NULL)) return 0;
    /* Standard single-file OSM extracts are ID-sorted. Keep that common path
       as one sequential mapped array: external runs would need a second full
       copy on disk just to sort data that is already ordered. */
    if (g_file == 0 && !g_node_direct_unsorted) {
        if (g_node_direct_n && id <= g_node_direct_last) {
            size_t i;
            g_node_direct_unsorted = 1;
            if (!g_node_stage) {
                g_node_stage_cap = NODE_RUN_CAP;
                g_node_stage = (node_t *)xmalloc(g_node_stage_cap * sizeof(node_t));
            }
            for (i = 0; i < g_node_direct_n; i++) {
                if (g_node_stage_n == g_node_stage_cap) node_flush_run();
                g_node_stage[g_node_stage_n++] = g_nodes[i];
            }
            xfree(g_nodes); g_nodes = NULL;
            g_node_direct_n = g_node_direct_cap = 0;
        } else {
            GROW(g_nodes, g_node_direct_n, g_node_direct_cap, 1u << 22);
            g_nodes[g_node_direct_n].id = id;
            g_nodes[g_node_direct_n].x = x;
            g_nodes[g_node_direct_n].y = y;
            g_node_direct_n++;
            g_node_direct_last = id;
            return 1;
        }
    }
    if (!g_node_stage) {
        g_node_stage_cap = NODE_RUN_CAP;
        g_node_stage = (node_t *)xmalloc(g_node_stage_cap * sizeof(node_t));
    }
    if (g_node_stage_n == g_node_stage_cap) node_flush_run();
    g_node_stage[g_node_stage_n].id = id;
    g_node_stage[g_node_stage_n].x = x;
    g_node_stage[g_node_stage_n].y = y;
    g_node_stage_n++;
    return 1;
}

static int node_add(int64_t id, int32_t x, int32_t y)
{
    return node_add_impl(id, x, y, 1);
}

#define NODE_SRC_BUF 16384
typedef struct { FILE *f; size_t pos, n; node_t cur; int is_old; node_t *buf; size_t bpos, bn; } node_src_t;
static int node_src_next(node_src_t *s)
{
    if (s->is_old) {
        if (s->pos >= s->n) return 0;
        s->cur = g_nodes[s->pos++];
        return 1;
    }
    if (s->bpos >= s->bn) {
        s->bn = fread(s->buf, sizeof(node_t), NODE_SRC_BUF, s->f);
        s->bpos = 0;
        if (!s->bn) return 0;
    }
    s->cur = s->buf[s->bpos++];
    s->pos++;
    return 1;
}
typedef struct { int64_t id; size_t si; } nheap_t;
static int nheap_less(const nheap_t *a, const nheap_t *b)
{
    if (a->id != b->id) return a->id < b->id;
    return a->si < b->si;
}
static void node_heap_push(nheap_t *heap, size_t *n, size_t si, int64_t id)
{
    size_t i = (*n)++;
    nheap_t v;
    v.id = id; v.si = si;
    while (i) {
        size_t p = (i - 1) / 2;
        if (!nheap_less(&v, &heap[p])) break;
        heap[i] = heap[p]; i = p;
    }
    heap[i] = v;
}
static size_t node_heap_pop(nheap_t *heap, size_t *n, const node_src_t *src)
{
    size_t out = heap[0].si, i = 0;
    nheap_t v = heap[--(*n)];
    (void)src;
    while (i * 2 + 1 < *n) {
        size_t c = i * 2 + 1;
        if (c + 1 < *n && nheap_less(&heap[c + 1], &heap[c])) c++;
        if (!nheap_less(&heap[c], &v)) break;
        heap[i] = heap[c]; i = c;
    }
    if (*n) heap[i] = v;
    return out;
}

static void nodes_file_done(void)
{
    node_src_t *src;
    nheap_t *heap;
    size_t ns = 0, nh = 0, i, old_n = g_nsorted;
    uint64_t max_n = old_n;
    node_t *merged = NULL;
    size_t out_n = 0;
    node_run_t *runs = g_node_runs;

    if (g_file == 0 && !g_node_direct_unsorted) {
        double t0 = now_s();
        g_nsorted = g_node_direct_n;
        g_node_direct_n = 0;
        node_idx_build(g_nsorted);
        printf("      node index: %zu nodes (input already ID-sorted)\n", g_nsorted);
        mm_logf("[1/6] node index done: %zu nodes in %.1f s", g_nsorted, now_s() - t0);
        return;
    }

    {
        double t0 = now_s();
        int lastp = -1;
        double last_log;
        char extra[128];
    node_flush_run();
    for (i = 0; i < g_nnode_runs; i++) max_n += runs[i].n;
    if (max_n > SIZE_MAX / sizeof(node_t)) die("node index is too large");
    if (max_n) merged = (node_t *)xmalloc((size_t)max_n * sizeof(node_t));
    src = (node_src_t *)xcalloc(g_nnode_runs + (old_n ? 1 : 0), sizeof(node_src_t));
    heap = (nheap_t *)xmalloc((g_nnode_runs + (old_n ? 1 : 0) + 1) * sizeof(nheap_t));
    if (old_n) {
        src[ns].is_old = 1; src[ns].n = old_n;
        if (node_src_next(&src[ns])) node_heap_push(heap, &nh, ns, src[ns].cur.id);
        ns++;
    }
    for (i = 0; i < g_nnode_runs; i++) {
        src[ns].f = fopen(runs[i].path, "rb");
        if (!src[ns].f) die("cannot reopen node sort run %s", runs[i].path);
        src[ns].buf = (node_t *)xmalloc(NODE_SRC_BUF * sizeof(node_t));
        src[ns].n = (size_t)runs[i].n;
        if (node_src_next(&src[ns])) node_heap_push(heap, &nh, ns, src[ns].cur.id);
        ns++;
    }
    {
        int have_last = 0;
        int64_t last_id = 0;
        last_log = now_s();
        mm_logf("[1/6] node merge start: %zu run(s), up to %llu nodes", g_nnode_runs, (unsigned long long)max_n);
        while (nh) {
            size_t si = node_heap_pop(heap, &nh, src);
            node_t cur = src[si].cur;
            if (!have_last || cur.id != last_id) {
                merged[out_n++] = cur;
                last_id = cur.id; have_last = 1;
            }
            if (node_src_next(&src[si])) node_heap_push(heap, &nh, si, src[si].cur.id);
            if ((out_n & 0x3FFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "%zu/%llu nodes merged", out_n, (unsigned long long)max_n);
                mm_progress("node merge", out_n, (size_t)max_n, extra, &lastp);
                if (nt - last_log > 30) {
                    mm_logf("[1/6] node merge %d%% (%zu/%llu nodes, %.0f s)", lastp, out_n, (unsigned long long)max_n, nt - t0);
                    last_log = nt;
                }
            }
        }
        snprintf(extra, sizeof extra, "%zu nodes merged", out_n);
        mm_progress("node merge", (size_t)max_n, (size_t)max_n, extra, &lastp);
        mm_progress_end();
    }
    for (i = 0; i < ns; i++) { if (src[i].f) fclose(src[i].f); xfree(src[i].buf); }
    xfree(src); xfree(heap);
    xfree(g_nodes);
    g_nodes = merged;
    g_nsorted = out_n;
    for (i = 0; i < g_nnode_runs; i++)
        if (remove(runs[i].path) != 0) die("cannot remove node sort run %s", runs[i].path);
    printf("      node index: %zu nodes (merged %zu sorted run(s))\n", out_n, g_nnode_runs);
    mm_logf("[1/6] node merge done: %zu nodes in %.1f s", out_n, now_s() - t0);
    g_node_run_bytes = 0;
    g_nnode_runs = 0;
    node_idx_build(g_nsorted);
    }
}
void nodes_free(void)
{
    free(g_node_idx); g_node_idx = NULL; g_node_idx_cnt = g_node_idx_n = 0;
    g_node_hint = 0;
    xfree(g_nodes); g_nodes = NULL; g_nsorted = 0;
    g_node_direct_n = g_node_direct_cap = 0;
    g_node_direct_unsorted = 0;
    xfree(g_node_stage); g_node_stage = NULL; g_node_stage_n = g_node_stage_cap = 0;
    xfree(g_node_runs); g_node_runs = NULL; g_nnode_runs = g_node_run_cap = 0;
}

/* ids of ways / relations taken from an earlier file */
typedef struct { int64_t *t; size_t cap, n; } idset_t;
static idset_t g_seen_ways, g_seen_rels;
static int idset_test_add(idset_t *s, int64_t id)            /* 1 if it was there */
{
    size_t i;
    if (s->n * 2 >= s->cap) {
        size_t k, oc = s->cap;
        int64_t *old = s->t;
        s->cap = s->cap ? s->cap * 2 : (1u << 16);
        s->t = (int64_t *)xcalloc(s->cap, 8);
        for (k = 0; k < oc; k++) if (old[k]) {
            size_t j = (size_t)(((uint64_t)old[k] * 0x9E3779B97F4A7C15ULL) >> 17) & (s->cap - 1);
            while (s->t[j]) j = (j + 1) & (s->cap - 1);
            s->t[j] = old[k];
        }
        xfree(old);
    }
    i = (size_t)(((uint64_t)id * 0x9E3779B97F4A7C15ULL) >> 17) & (s->cap - 1);
    while (s->t[i]) { if (s->t[i] == id) return 1; i = (i + 1) & (s->cap - 1); }
    s->t[i] = id;
    s->n++;
    return 0;
}

/* multi-file way dedupe: ways of an earlier file are usually in ascending ID
 * order, so they stay in a sorted array with a moving cursor per file. */
typedef struct { int64_t *ids; size_t n, cap; } seenarr_t;
static seenarr_t g_seen_arr[64];
static size_t g_seen_pos[64];
static int g_seen_sorted = 1;
static int g_seen_cur_file = -1;
static int g_cur_way_have;
static int64_t g_cur_way_last;

static void seen_ways_to_hash(void)
{
    int f = 0;
    size_t k;
    if (g_file < 64) {
        for (f = 0; f <= g_file; f++)
            for (k = 0; k < g_seen_arr[f].n; k++) idset_test_add(&g_seen_ways, g_seen_arr[f].ids[k]);
    }
    for (f = 0; f < 64; f++) { xfree(g_seen_arr[f].ids); memset(&g_seen_arr[f], 0, sizeof(seenarr_t)); }
    g_seen_sorted = 0;
}
static void seen_ways_reset(void)
{
    int f;
    xfree(g_seen_ways.t); memset(&g_seen_ways, 0, sizeof(g_seen_ways));
    for (f = 0; f < 64; f++) { xfree(g_seen_arr[f].ids); memset(&g_seen_arr[f], 0, sizeof(seenarr_t)); g_seen_pos[f] = 0; }
    g_seen_sorted = 1;
    g_seen_cur_file = -1;
    g_cur_way_have = 0;
}
static int seen_way_dup(int64_t id)
{
    int intra, f, np;
    if (g_nfiles <= 1) return 0;
    if (!g_seen_sorted) return idset_test_add(&g_seen_ways, id);
    if (g_seen_cur_file != g_file) {
        g_seen_cur_file = g_file;
        g_cur_way_have = 0;
        for (f = 0; f < 64; f++) g_seen_pos[f] = 0;
    }
    if (g_cur_way_have && id < g_cur_way_last) {
        seen_ways_to_hash();
        return idset_test_add(&g_seen_ways, id);
    }
    intra = g_cur_way_have && id == g_cur_way_last;
    if (!g_cur_way_have || id > g_cur_way_last) { g_cur_way_have = 1; g_cur_way_last = id; }
    if (intra) return 1;
    np = g_file < 64 ? g_file : 64;
    for (f = 0; f < np; f++) {
        seenarr_t *a = &g_seen_arr[f];
        size_t p = g_seen_pos[f];
        while (p < a->n && a->ids[p] < id) p++;
        g_seen_pos[f] = p;
        if (p < a->n && a->ids[p] == id) return 1;
    }
    if (g_file < 64 && g_file + 1 < g_nfiles) {
        seenarr_t *a = &g_seen_arr[g_file];
        if (a->n == a->cap) {
            size_t nc = a->cap ? a->cap * 2 : 65536;
            a->ids = (int64_t *)xrealloc(a->ids, nc * 8);
            a->cap = nc;
        }
        a->ids[a->n++] = id;
    }
    return 0;
}

/* ------------------------------------------------------------ relations */

enum { REL_MP = 1, REL_BORDER, REL_TOWN_BOUND, REL_RESTR };
typedef struct {
    int      kind, cls, only;
    uint32_t label, place;
    int64_t *ways;
    char    *inner;               /* per member: 1 inner ring */
    int      nways;
    int64_t  from, to, via, place_node;
} rel_t;
static rel_t *g_rel;
static size_t g_nrel, g_relcap;

typedef struct { int64_t id; int64_t *refs; int n; } wayref_t;
static wayref_t *g_wr;
static size_t g_wrcap, g_nwr;

static size_t wr_slot(int64_t id)
{
    size_t i = (size_t)(((uint64_t)id * 0x9E3779B97F4A7C15ULL) >> 20) & (g_wrcap - 1);
    while (g_wr[i].id && g_wr[i].id != id) i = (i + 1) & (g_wrcap - 1);
    return i;
}
static void wr_need(int64_t id)
{
    size_t i;
    if (g_nwr * 2 >= g_wrcap) {
        size_t k, oc = g_wrcap;
        wayref_t *old = g_wr;
        g_wrcap = g_wrcap ? g_wrcap * 2 : 65536;
        g_wr = (wayref_t *)xcalloc(g_wrcap, sizeof(wayref_t));
        for (k = 0; k < oc; k++) if (old[k].id) g_wr[wr_slot(old[k].id)] = old[k];
        xfree(old);
    }
    i = wr_slot(id);
    if (!g_wr[i].id) { g_wr[i].id = id; g_nwr++; }
}
static wayref_t *wr_get(int64_t id)
{
    size_t i;
    if (!g_wrcap) return NULL;
    i = wr_slot(id);
    return g_wr[i].id ? &g_wr[i] : NULL;
}

/* ways of a file usually come in ascending id order: keep the needed way ids
 * sorted and walk them with a cursor; fall back to the hash if order breaks */
static uint32_t *g_wr_order;
static size_t g_wr_norder, g_wr_pos;
static int g_wr_cur_file = -1, g_wr_broken, g_wr_have_last;
static int64_t g_wr_last_id;
static int cmp_wr_slot(const void *a, const void *b)
{
    uint32_t ia = *(const uint32_t *)a, ib = *(const uint32_t *)b;
    int64_t x = g_wr[ia].id, y = g_wr[ib].id;
    if (x != y) return x < y ? -1 : 1;
    return ia < ib ? -1 : ia > ib;
}
static void wr_order_build(void)
{
    size_t i, k = 0;
    if (!g_nwr || !g_wrcap) return;
    g_wr_order = (uint32_t *)xmalloc(g_nwr * 4);
    for (i = 0; i < g_wrcap; i++) if (g_wr[i].id) g_wr_order[k++] = (uint32_t)i;
    g_wr_norder = k;
    if (k > 1) qsort(g_wr_order, k, 4, cmp_wr_slot);
}
static wayref_t *wr_get_seq(int64_t id)
{
    size_t p;
    if (!g_wr_norder) return NULL;
    if (g_wr_cur_file != g_file) {
        g_wr_cur_file = g_file; g_wr_pos = 0; g_wr_broken = 0; g_wr_have_last = 0;
    }
    if (g_wr_broken) return wr_get(id);
    if (g_wr_have_last && id < g_wr_last_id) { g_wr_broken = 1; return wr_get(id); }
    g_wr_have_last = 1; g_wr_last_id = id;
    p = g_wr_pos;
    while (p < g_wr_norder && g_wr[g_wr_order[p]].id < id) p++;
    g_wr_pos = p;
    if (p < g_wr_norder && g_wr[g_wr_order[p]].id == id) return &g_wr[g_wr_order[p]];
    return NULL;
}

/* ------------------------------------------------------------ blocks */

typedef struct {
    const uint8_t **str;
    int *slen, nstr;
    int64_t gran, lat_off, lon_off;
} block_t;

static int g_pass;
static uint64_t g_cnt_nodes, g_cnt_ways, g_cnt_rels;
static tag_t g_t[MAXTAGS];
static const char *g_pass_name[] = { "", "relations", "nodes", "ways" };

static int set_tags(const block_t *bl, const uint32_t *k, const uint32_t *v, int n)
{
    int i, m = 0;
    for (i = 0; i < n && m < MAXTAGS; i++) {
        if ((int)k[i] >= bl->nstr || (int)v[i] >= bl->nstr) continue;
        g_t[m].k = (const char *)bl->str[k[i]]; g_t[m].kl = bl->slen[k[i]];
        g_t[m].v = (const char *)bl->str[v[i]]; g_t[m].vl = bl->slen[v[i]];
        m++;
    }
    classify_set_tags(g_t, m);
    return m;
}

static void node_point(const block_t *bl, int64_t id, int64_t la, int64_t lo, const uint32_t *kk, const uint32_t *vv, int nt)
{
    int32_t x, y;
    geo_to_mg(1e-9 * (double)(bl->lat_off + bl->gran * la), 1e-9 * (double)(bl->lon_off + bl->gran * lo), &x, &y);
    g_cnt_nodes++;
    if (!node_add(id, x, y)) return;
    if (nt && set_tags(bl, kk, vv, nt)) classify_node(id, x, y);
}

static void do_dense(const block_t *bl, pb_t g)
{
    pb_t ids = { 0, 0 }, lats = { 0, 0 }, lons = { 0, 0 }, kv = { 0, 0 };
    int f, wt;
    int64_t id = 0, la = 0, lo = 0;
    uint32_t kk[MAXTAGS], vv[MAXTAGS];
    while ((f = pb_next(&g, &wt))) {
        if (f == 1 && wt == 2) ids = pb_bytes(&g);
        else if (f == 8 && wt == 2) lats = pb_bytes(&g);
        else if (f == 9 && wt == 2) lons = pb_bytes(&g);
        else if (f == 10 && wt == 2) kv = pb_bytes(&g);
        else pb_skip(&g, wt);
    }
    while (ids.p < ids.e && lats.p < lats.e && lons.p < lons.e) {
        int nt = 0;
        id += pb_zz(pb_varint(&ids));
        la += pb_zz(pb_varint(&lats));
        lo += pb_zz(pb_varint(&lons));
        if (kv.p) {
            while (kv.p < kv.e) {
                uint32_t k = (uint32_t)pb_varint(&kv), v;
                if (k == 0) break;
                v = (uint32_t)pb_varint(&kv);
                if (nt < MAXTAGS) { kk[nt] = k; vv[nt] = v; nt++; }
            }
        }
        node_point(bl, id, la, lo, kk, vv, nt);
    }
}

static void do_node(const block_t *bl, pb_t g)
{
    int f, wt, nk = 0, nv = 0;
    int64_t id = 0, la = 0, lo = 0;
    uint32_t kk[MAXTAGS], vv[MAXTAGS];
    while ((f = pb_next(&g, &wt))) {
        if (f == 1) id = pb_zz(pb_varint(&g));
        else if (f == 8) la = pb_zz(pb_varint(&g));
        else if (f == 9) lo = pb_zz(pb_varint(&g));
        else if ((f == 2 || f == 3) && wt == 2) {
            pb_t a = pb_bytes(&g);
            while (a.p < a.e) {
                uint32_t v = (uint32_t)pb_varint(&a);
                if (f == 2 && nk < MAXTAGS) kk[nk++] = v;
                if (f == 3 && nv < MAXTAGS) vv[nv++] = v;
            }
        } else pb_skip(&g, wt);
    }
    node_point(bl, id, la, lo, kk, vv, nk == nv ? nk : 0);
}

static int64_t *g_wrefs;
static size_t g_wrefs_cap;
static int32_t *g_wxy;
static size_t g_wxy_cap;

static void do_way(const block_t *bl, pb_t g)
{
    int f, wt, nk = 0, nv = 0, nr = 0, i, n = 0;
    int64_t id = 0, ref = 0;
    uint32_t kk[MAXTAGS], vv[MAXTAGS];
    wayref_t *w;
    while ((f = pb_next(&g, &wt))) {
        if (f == 1) id = (int64_t)pb_varint(&g);
        else if ((f == 2 || f == 3) && wt == 2) {
            pb_t a = pb_bytes(&g);
            while (a.p < a.e) {
                uint32_t v = (uint32_t)pb_varint(&a);
                if (f == 2 && nk < MAXTAGS) kk[nk++] = v;
                if (f == 3 && nv < MAXTAGS) vv[nv++] = v;
            }
        } else if (f == 8 && wt == 2) {
            pb_t a = pb_bytes(&g);
            while (a.p < a.e) {
                ref += pb_zz(pb_varint(&a));
                GROW(g_wrefs, nr, g_wrefs_cap, 4096);
                g_wrefs[nr++] = ref;
            }
        } else pb_skip(&g, wt);
    }
    g_cnt_ways++;
    if (nr < 2) return;
    if (g_nfiles > 1 && idset_test_add(&g_seen_ways, id)) return;
    w = wr_get(id);
    if (w && !w->refs) {
        w->refs = (int64_t *)xmalloc((size_t)nr * 8);
        memcpy(w->refs, g_wrefs, (size_t)nr * 8);
        w->n = nr;
    }
    if (!nk || nk != nv) return;
    if (!set_tags(bl, kk, vv, nk)) return;
    GROW(g_wxy, (size_t)nr * 2, g_wxy_cap, 4096);
    for (i = 0; i < nr; i++) if (node_xy(g_wrefs[i], g_wxy + 2 * n)) n++;
    if (n < 2) return;
    classify_way(id, g_wrefs, nr, g_wxy, n);
}

static void do_relation(const block_t *bl, pb_t g)
{
    int f, wt, nk = 0, nv = 0, nm = 0, nroles = 0, ntypes = 0, i;
    uint32_t kk[MAXTAGS], vv[MAXTAGS];
    static int64_t *mem;
    static int32_t *roles, *types;
    static size_t mcap;
    int64_t mid = 0, rid = 0;
    const char *rt;
    rel_t r;
    g_cnt_rels++;
    while ((f = pb_next(&g, &wt))) {
        if (f == 1 && wt == 0) rid = (int64_t)pb_varint(&g);
        else if ((f == 2 || f == 3) && wt == 2) {
            pb_t a = pb_bytes(&g);
            while (a.p < a.e) {
                uint32_t v = (uint32_t)pb_varint(&a);
                if (f == 2 && nk < MAXTAGS) kk[nk++] = v;
                if (f == 3 && nv < MAXTAGS) vv[nv++] = v;
            }
        } else if ((f == 8 || f == 9 || f == 10) && wt == 2) {
            pb_t a = pb_bytes(&g);
            int k = 0;
            while (a.p < a.e) {
                uint64_t v = pb_varint(&a);
                if ((size_t)k >= mcap) {
                    mcap = mcap ? mcap * 2 : 1024;
                    mem = (int64_t *)xrealloc(mem, mcap * 8);
                    roles = (int32_t *)xrealloc(roles, mcap * 4);
                    types = (int32_t *)xrealloc(types, mcap * 4);
                }
                if (f == 8) roles[k] = (int32_t)v;
                else if (f == 9) { mid += pb_zz(v); mem[k] = mid; }
                else types[k] = (int32_t)v;
                k++;
            }
            if (f == 8) nroles = k; else if (f == 9) nm = k; else ntypes = k;
        } else pb_skip(&g, wt);
    }
    if (!nk || nk != nv || nm == 0 || nm != nroles || nm != ntypes) return;
    if (g_nfiles > 1 && idset_test_add(&g_seen_rels, rid)) return;
    if (!set_tags(bl, kk, vv, nk)) return;
    rt = tagz("type");
    if (!rt) return;
    memset(&r, 0, sizeof(r));
    if (tag_is("boundary", "administrative") && tag_is("admin_level", "2")) {
        r.kind = REL_BORDER;
    } else if ((!strcmp(rt, "boundary") || !strcmp(rt, "multipolygon")) &&
               ((tag_is("boundary", "administrative") &&
                 (tagz("place") || atoi(tagz("admin_level") ? tagz("admin_level") : "0") >= 6)) ||
                (tag_is("boundary", "place") && tagz("place")))) {
        r.kind = REL_TOWN_BOUND;
        r.label = name_label();
        r.place = str_add(tagz("place"));
    } else if (!strcmp(rt, "multipolygon")) {
        r.cls = classify_area_class();
        if (!r.cls) return;
        r.kind = REL_MP;
        r.label = r.cls == SC_WATER ? name_label() : 0;
    } else if (!strcmp(rt, "restriction")) {
        const char *rs = tagz("restriction");
        const char *ex = tagz("except");
        if (!rs) rs = tagz("restriction:motorcar");
        if (!rs) return;
        if (ex && (strstr(ex, "motorcar") || strstr(ex, "motor_vehicle"))) return;
        if (!strncmp(rs, "no_", 3)) r.only = 0;
        else if (!strncmp(rs, "only_", 5)) r.only = 1;
        else return;
        r.kind = REL_RESTR;
    } else return;
    r.ways = (int64_t *)xmalloc((size_t)nm * 8);
    r.inner = (char *)xcalloc((size_t)nm, 1);
    for (i = 0; i < nm; i++) {
        const char *role = roles[i] < bl->nstr ? (const char *)bl->str[roles[i]] : "";
        int rl = roles[i] < bl->nstr ? bl->slen[roles[i]] : 0;
        if (r.kind == REL_RESTR) {
            if (rl == 4 && !memcmp(role, "from", 4) && types[i] == 1) r.from = mem[i];
            else if (rl == 2 && !memcmp(role, "to", 2) && types[i] == 1) r.to = mem[i];
            else if (rl == 3 && !memcmp(role, "via", 3) && types[i] == 0) r.via = mem[i];
            else if (rl == 3 && !memcmp(role, "via", 3)) r.via = -1;      /* via a way: not supported */
            continue;
        }
        if (r.kind == REL_TOWN_BOUND && types[i] == 0 &&
            ((rl == 12 && !memcmp(role, "admin_centre", 12)) || (rl == 5 && !memcmp(role, "label", 5)))) {
            r.place_node = mem[i];
            continue;
        }
        if (types[i] != 1) continue;
        if (r.kind == REL_BORDER && rl > 0 && !(rl == 5 && !memcmp(role, "outer", 5))) continue;
        if (r.kind == REL_TOWN_BOUND && rl > 0 &&
            !(rl == 5 && !memcmp(role, "outer", 5)) && !(rl == 5 && !memcmp(role, "inner", 5))) continue;
        r.inner[r.nways] = rl == 5 && !memcmp(role, "inner", 5);
        r.ways[r.nways++] = mem[i];
    }
    if (r.kind == REL_RESTR) {
        xfree(r.ways); xfree(r.inner); r.ways = NULL; r.inner = NULL;
        if (!r.from || !r.to || r.via <= 0) return;
    } else {
        if (!r.nways) { xfree(r.ways); xfree(r.inner); return; }
        for (i = 0; i < r.nways; i++) wr_need(r.ways[i]);
    }
    GROW(g_rel, g_nrel, g_relcap, 4096);
    g_rel[g_nrel++] = r;
}

enum { BM_NODE = 1, BM_WAY = 2, BM_REL = 4 };
static uint8_t *g_bmask[64];
static size_t   g_bmask_len[64], g_bmask_cap[64];

static void bmask_set(int file, size_t bidx, uint8_t val)
{
    if (bidx >= g_bmask_cap[file]) {
        size_t nc = g_bmask_cap[file] ? g_bmask_cap[file] * 2 : 4096;
        while (nc <= bidx) nc *= 2;
        g_bmask[file] = (uint8_t *)xrealloc(g_bmask[file], nc);
        memset(g_bmask[file] + g_bmask_cap[file], 0, nc - g_bmask_cap[file]);
        g_bmask_cap[file] = nc;
    }
    g_bmask[file][bidx] = val;
    if (bidx + 1 > g_bmask_len[file]) g_bmask_len[file] = bidx + 1;
}

static void do_block(const uint8_t *data, size_t len, uint8_t *out_mask)
{
    pb_t b = { data, data + len }, groups[4096];
    int f, wt, ng = 0, i;
    uint8_t mask = 0;
    block_t bl;
    static const uint8_t **str;
    static int *slen;
    static int scap;
    memset(&bl, 0, sizeof(bl));
    bl.gran = 100;
    while ((f = pb_next(&b, &wt))) {
        if (f == 1 && wt == 2) {
            pb_t st = pb_bytes(&b);
            int sf, swt;
            bl.nstr = 0;
            while ((sf = pb_next(&st, &swt))) {
                if (sf == 1 && swt == 2) {
                    pb_t s = pb_bytes(&st);
                    if (bl.nstr == scap) {
                        scap = scap ? scap * 2 : 4096;
                        str = (const uint8_t **)xrealloc((void *)str, (size_t)scap * sizeof(*str));
                        slen = (int *)xrealloc(slen, (size_t)scap * sizeof(int));
                    }
                    str[bl.nstr] = s.p;
                    slen[bl.nstr] = (int)(s.e - s.p);
                    bl.nstr++;
                } else pb_skip(&st, swt);
            }
        } else if (f == 2 && wt == 2) {
            if (ng < 4096) groups[ng++] = pb_bytes(&b); else pb_skip(&b, wt);
        } else if (f == 17) bl.gran = (int64_t)pb_varint(&b);
        else if (f == 19) bl.lat_off = (int64_t)pb_varint(&b);
        else if (f == 20) bl.lon_off = (int64_t)pb_varint(&b);
        else pb_skip(&b, wt);
    }
    bl.str = str;
    bl.slen = slen;
    for (i = 0; i < ng; i++) {
        pb_t g = groups[i];
        while ((f = pb_next(&g, &wt))) {
            pb_t x;
            if (wt != 2) { pb_skip(&g, wt); continue; }
            x = pb_bytes(&g);
            if (f == 1)      { mask |= BM_NODE; if (g_pass == 2) do_node(&bl, x); }
            else if (f == 2) { mask |= BM_NODE; if (g_pass == 2) do_dense(&bl, x); }
            else if (f == 3) { mask |= BM_WAY;  if (g_pass == 3) do_way(&bl, x); }
            else if (f == 4) { mask |= BM_REL;  if (g_pass == 1) do_relation(&bl, x); }
        }
    }
    if (out_mask) *out_mask = mask;
}


/* parallel node pass: each block is decoded by a worker into plain records;
 * the main thread then adds the nodes and classifies tagged ones in the
 * original order, so the map stays byte-identical */
typedef struct { int64_t id; int32_t x, y; uint32_t tag0, ntag; } pnode_t;
typedef struct {
    pnode_t *nodes; size_t n, cap;
    tag_t *tags; size_t ntags, tagcap;
} node_parse_t;

static void np_push_tag(node_parse_t *o, const char *k, int kl, const char *v, int vl)
{
    if (o->ntags == o->tagcap) {
        o->tagcap = o->tagcap ? o->tagcap * 2 : 256;
        o->tags = (tag_t *)realloc(o->tags, o->tagcap * sizeof(tag_t));
        if (!o->tags) die("out of memory");
    }
    o->tags[o->ntags].k = k; o->tags[o->ntags].kl = kl;
    o->tags[o->ntags].v = v; o->tags[o->ntags].vl = vl;
    o->ntags++;
}

static void np_emit(node_parse_t *o, const block_t *bl, int64_t id, int64_t la, int64_t lo, uint32_t tag0)
{
    pnode_t *nd;
    if (o->n == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 1024;
        o->nodes = (pnode_t *)realloc(o->nodes, o->cap * sizeof(pnode_t));
        if (!o->nodes) die("out of memory");
    }
    nd = &o->nodes[o->n++];
    nd->id = id;
    geo_to_mg(1e-9 * (double)(bl->lat_off + bl->gran * la), 1e-9 * (double)(bl->lon_off + bl->gran * lo),
              &nd->x, &nd->y);
    if (g_nsorted && node_find_in(g_nsorted, id, NULL)) {
        nd->tag0 = 0x80000000u;                 /* came with an earlier file */
        nd->ntag = 0;
    } else {
        nd->tag0 = tag0;
        nd->ntag = (uint32_t)(o->ntags - tag0);
    }
}

static void np_dense(const block_t *bl, pb_t g, node_parse_t *o)
{
    pb_t ids = { 0, 0 }, lats = { 0, 0 }, lons = { 0, 0 }, kv = { 0, 0 };
    int f, wt;
    int64_t id = 0, la = 0, lo = 0;
    while ((f = pb_next(&g, &wt))) {
        if (f == 1 && wt == 2) ids = pb_bytes(&g);
        else if (f == 8 && wt == 2) lats = pb_bytes(&g);
        else if (f == 9 && wt == 2) lons = pb_bytes(&g);
        else if (f == 10 && wt == 2) kv = pb_bytes(&g);
        else pb_skip(&g, wt);
    }
    while (ids.p < ids.e && lats.p < lats.e && lons.p < lons.e) {
        uint32_t tag0 = (uint32_t)o->ntags;
        id += pb_zz(pb_varint(&ids));
        la += pb_zz(pb_varint(&lats));
        lo += pb_zz(pb_varint(&lons));
        if (kv.p) {
            int nraw = 0;
            while (kv.p < kv.e) {
                uint32_t k = (uint32_t)pb_varint(&kv), v;
                if (k == 0) break;
                v = (uint32_t)pb_varint(&kv);
                if (nraw < MAXTAGS) {
                    nraw++;
                    if ((int)k < bl->nstr && (int)v < bl->nstr)
                        np_push_tag(o, (const char *)bl->str[k], bl->slen[k], (const char *)bl->str[v], bl->slen[v]);
                }
            }
        }
        np_emit(o, bl, id, la, lo, tag0);
    }
}

static void np_node(const block_t *bl, pb_t g, node_parse_t *o)
{
    int f, wt, nk = 0, nv = 0;
    int64_t id = 0, la = 0, lo = 0;
    uint32_t kk[MAXTAGS], vv[MAXTAGS];
    uint32_t tag0;
    while ((f = pb_next(&g, &wt))) {
        if (f == 1) id = pb_zz(pb_varint(&g));
        else if (f == 8) la = pb_zz(pb_varint(&g));
        else if (f == 9) lo = pb_zz(pb_varint(&g));
        else if ((f == 2 || f == 3) && wt == 2) {
            pb_t a = pb_bytes(&g);
            while (a.p < a.e) {
                uint32_t v = (uint32_t)pb_varint(&a);
                if (f == 2 && nk < MAXTAGS) kk[nk++] = v;
                if (f == 3 && nv < MAXTAGS) vv[nv++] = v;
            }
        } else pb_skip(&g, wt);
    }
    tag0 = (uint32_t)o->ntags;
    if (nk == nv) {
        int i;
        for (i = 0; i < nk; i++) {
            uint32_t k = kk[i], v = vv[i];
            if ((int)k < bl->nstr && (int)v < bl->nstr)
                np_push_tag(o, (const char *)bl->str[k], bl->slen[k], (const char *)bl->str[v], bl->slen[v]);
        }
    }
    np_emit(o, bl, id, la, lo, tag0);
}

static void np_block(const uint8_t *data, size_t len, node_parse_t *o)
{
    pb_t b = { data, data + len }, groups[4096];
    int f, wt, ng = 0, i;
    block_t bl;
    const uint8_t **str = NULL;
    int *slen = NULL;
    int scap = 0;
    memset(&bl, 0, sizeof(bl));
    bl.gran = 100;
    while ((f = pb_next(&b, &wt))) {
        if (f == 1 && wt == 2) {
            pb_t st = pb_bytes(&b);
            int sf, swt;
            bl.nstr = 0;
            while ((sf = pb_next(&st, &swt))) {
                if (sf == 1 && swt == 2) {
                    pb_t sb = pb_bytes(&st);
                    if (bl.nstr == scap) {
                        scap = scap ? scap * 2 : 4096;
                        str = (const uint8_t **)xrealloc((void *)str, (size_t)scap * sizeof(*str));
                        slen = (int *)xrealloc(slen, (size_t)scap * sizeof(int));
                    }
                    str[bl.nstr] = sb.p;
                    slen[bl.nstr] = (int)(sb.e - sb.p);
                    bl.nstr++;
                } else pb_skip(&st, swt);
            }
        } else if (f == 2 && wt == 2) {
            if (ng < 4096) groups[ng++] = pb_bytes(&b); else pb_skip(&b, wt);
        } else if (f == 17) bl.gran = (int64_t)pb_varint(&b);
        else if (f == 19) bl.lat_off = (int64_t)pb_varint(&b);
        else if (f == 20) bl.lon_off = (int64_t)pb_varint(&b);
        else pb_skip(&b, wt);
    }
    bl.str = str;
    bl.slen = slen;
    for (i = 0; i < ng; i++) {
        pb_t g = groups[i];
        while ((f = pb_next(&g, &wt))) {
            pb_t x;
            if (wt != 2) { pb_skip(&g, wt); continue; }
            x = pb_bytes(&g);
            if (f == 1) np_node(&bl, x, o);
            else if (f == 2) np_dense(&bl, x, o);
        }
    }
    xfree((void *)str);
    xfree(slen);
}


/* parallel way pass: workers decode the ways of a block and resolve their
 * node coordinates; the main thread then keeps the original order for the
 * dedup sets, relations and classify_way */
typedef struct {
    int64_t id;
    uint32_t ref0, nref;
    uint32_t xy0, nxy;
    uint32_t tag0, ntag;
    uint32_t roff, rn;               /* the part of refs kept for drawing/routing (crop) */
} pway_t;
typedef struct {
    pway_t *ways; size_t n, cap;
    int64_t *refs; size_t nrefs, refcap;
    int32_t *xy; size_t nxy, xycap;
    tag_t *tags; size_t ntags, tagcap;
    uint64_t nways_total;
    uint64_t xy_calls, xy_hits;
} way_parse_t;

static void wp_push_tag(way_parse_t *o, const char *k, int kl, const char *v, int vl)
{
    if (o->ntags == o->tagcap) {
        o->tagcap = o->tagcap ? o->tagcap * 2 : 256;
        o->tags = (tag_t *)realloc(o->tags, o->tagcap * sizeof(tag_t));
        if (!o->tags) die("out of memory");
    }
    o->tags[o->ntags].k = k; o->tags[o->ntags].kl = kl;
    o->tags[o->ntags].v = v; o->tags[o->ntags].vl = vl;
    o->ntags++;
}

static void wp_way(const block_t *bl, pb_t g, way_parse_t *o)
{
    int f, wt, nk = 0, nv = 0, nr = 0, i, n = 0;
    int64_t id = 0, ref = 0;
    uint32_t kk[MAXTAGS], vv[MAXTAGS];
    size_t ref0 = o->nrefs;
    pway_t *w;
    while ((f = pb_next(&g, &wt))) {
        if (f == 1) id = (int64_t)pb_varint(&g);
        else if ((f == 2 || f == 3) && wt == 2) {
            pb_t a = pb_bytes(&g);
            while (a.p < a.e) {
                uint32_t v = (uint32_t)pb_varint(&a);
                if (f == 2 && nk < MAXTAGS) kk[nk++] = v;
                if (f == 3 && nv < MAXTAGS) vv[nv++] = v;
            }
        } else if (f == 8 && wt == 2) {
            pb_t a = pb_bytes(&g);
            while (a.p < a.e) {
                ref += pb_zz(pb_varint(&a));
                if (o->nrefs == o->refcap) {
                    o->refcap = o->refcap ? o->refcap * 2 : 4096;
                    o->refs = (int64_t *)realloc(o->refs, o->refcap * 8);
                    if (!o->refs) die("out of memory");
                }
                o->refs[o->nrefs++] = ref;
                nr++;
            }
        } else pb_skip(&g, wt);
    }
    o->nways_total++;
    if (nr < 2) { o->nrefs = ref0; return; }
    if (o->n == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 1024;
        o->ways = (pway_t *)realloc(o->ways, o->cap * sizeof(pway_t));
        if (!o->ways) die("out of memory");
    }
    w = &o->ways[o->n++];
    w->id = id;
    w->ref0 = (uint32_t)ref0;
    w->nref = (uint32_t)nr;
    w->xy0 = w->nxy = 0;
    w->tag0 = (uint32_t)o->ntags;
    w->ntag = 0;
    if (nk && nk == nv) {
        for (i = 0; i < nk; i++) {
            uint32_t k = kk[i], v = vv[i];
            if ((int)k < bl->nstr && (int)v < bl->nstr)
                wp_push_tag(o, (const char *)bl->str[k], bl->slen[k], (const char *)bl->str[v], bl->slen[v]);
        }
        w->ntag = (uint32_t)(o->ntags - w->tag0);
    }
    if (!w->ntag) return;
    if (o->nxy + (size_t)nr * 2 > o->xycap) {
        size_t nc = o->xycap ? o->xycap : 4096;
        while (nc < o->nxy + (size_t)nr * 2) nc *= 2;
        o->xy = (int32_t *)realloc(o->xy, nc * 8);
        if (!o->xy) die("out of memory");
        o->xycap = nc;
    }
    w->xy0 = (uint32_t)o->nxy;
    if (g_crop_on) {
        /* nodes outside the crop box are gone: keep the longest run of
         * consecutive nodes that remain, so a way leaving and re-entering
         * the box never gets a straight shortcut across it */
        uint32_t cur0 = 0, curn = 0, best0 = 0, bestn = 0, k;
        for (i = 0; i < nr; i++) {
            o->xy_calls++;
            if (node_xy_raw(o->refs[ref0 + (size_t)i], NULL)) {
                if (!curn) cur0 = (uint32_t)i;
                curn++;
                if (curn > bestn) { bestn = curn; best0 = cur0; o->xy_hits++; }
            } else curn = 0;
        }
        for (k = 0; k < bestn; k++)
            node_xy_raw(o->refs[ref0 + best0 + (size_t)k], o->xy + 2 * (o->nxy + (size_t)k));
        o->nxy += (size_t)bestn;
        w->nxy = bestn;
        w->roff = best0;
        w->rn = bestn;
    } else {
        for (i = 0; i < nr; i++) {
            o->xy_calls++;
            if (node_xy_raw(o->refs[ref0 + (size_t)i], o->xy + 2 * (o->nxy + (size_t)n))) {
                o->xy_hits++;
                n++;
            }
        }
        o->nxy += (size_t)n;
        w->nxy = (uint32_t)n;
        w->roff = 0;
        w->rn = (uint32_t)nr;
    }
}

static void wp_block(const uint8_t *data, size_t len, way_parse_t *o)
{
    pb_t b = { data, data + len }, groups[4096];
    int f, wt, ng = 0, i;
    block_t bl;
    const uint8_t **str = NULL;
    int *slen = NULL;
    int scap = 0;
    memset(&bl, 0, sizeof(bl));
    bl.gran = 100;
    while ((f = pb_next(&b, &wt))) {
        if (f == 1 && wt == 2) {
            pb_t st = pb_bytes(&b);
            int sf, swt;
            bl.nstr = 0;
            while ((sf = pb_next(&st, &swt))) {
                if (sf == 1 && swt == 2) {
                    pb_t sb = pb_bytes(&st);
                    if (bl.nstr == scap) {
                        scap = scap ? scap * 2 : 4096;
                        str = (const uint8_t **)xrealloc((void *)str, (size_t)scap * sizeof(*str));
                        slen = (int *)xrealloc(slen, (size_t)scap * sizeof(int));
                    }
                    str[bl.nstr] = sb.p;
                    slen[bl.nstr] = (int)(sb.e - sb.p);
                    bl.nstr++;
                } else pb_skip(&st, swt);
            }
        } else if (f == 2 && wt == 2) {
            if (ng < 4096) groups[ng++] = pb_bytes(&b); else pb_skip(&b, wt);
        } else if (f == 17) bl.gran = (int64_t)pb_varint(&b);
        else if (f == 19) bl.lat_off = (int64_t)pb_varint(&b);
        else if (f == 20) bl.lon_off = (int64_t)pb_varint(&b);
        else pb_skip(&b, wt);
    }
    bl.str = str;
    bl.slen = slen;
    for (i = 0; i < ng; i++) {
        pb_t g = groups[i];
        while ((f = pb_next(&g, &wt))) {
            pb_t x;
            if (wt != 2) { pb_skip(&g, wt); continue; }
            x = pb_bytes(&g);
            if (f == 3) wp_way(&bl, x, o);
        }
    }
    xfree((void *)str);
    xfree(slen);
}

#define PBF_BATCH 64

typedef struct {
    uint8_t *zbuf, *raw;
    size_t   zlen, zcap, raw_len, raw_cap, rsize;
    int      need_inflate, err;
    size_t   bidx;
    int64_t  done_after;
} pbf_job_t;

typedef struct {
    pbf_job_t *jobs;
    int        nb, tid, nthreads;
} pbf_inflate_arg_t;

static void *pbf_inflate_worker(void *p)
{
    pbf_inflate_arg_t *a = (pbf_inflate_arg_t *)p;
    int j;
    for (j = a->tid; j < a->nb; j += a->nthreads) {
        pbf_job_t *jb = &a->jobs[j];
        if (jb->need_inflate) {
            size_t ol = jb->rsize;
            if (zinflate(jb->raw, &ol, jb->zbuf, jb->zlen) != 0) jb->err = 1;
            else jb->raw_len = ol;
        }
    }
    return NULL;
}

typedef struct { const uint8_t *raw; size_t len; node_parse_t out; } nparse_job_t;
typedef struct { nparse_job_t *jobs; int nb, tid, nthreads; } nparse_arg_t;
static void *nparse_worker(void *p)
{
    nparse_arg_t *a = (nparse_arg_t *)p;
    int j;
    for (j = a->tid; j < a->nb; j += a->nthreads)
        np_block(a->jobs[j].raw, a->jobs[j].len, &a->jobs[j].out);
    return NULL;
}
static void np_apply(const node_parse_t *o)
{
    size_t k;
    for (k = 0; k < o->n; k++) {
        const pnode_t *nd = &o->nodes[k];
        g_cnt_nodes++;
        if (nd->tag0 & 0x80000000u) continue;    /* duplicate of an earlier file */
        if (!g_data_have) { g_data[0] = g_data[2] = nd->x; g_data[1] = g_data[3] = nd->y; g_data_have = 1; }
        else {
            if (nd->x < g_data[0]) g_data[0] = nd->x;
            if (nd->y < g_data[1]) g_data[1] = nd->y;
            if (nd->x > g_data[2]) g_data[2] = nd->x;
            if (nd->y > g_data[3]) g_data[3] = nd->y;
        }
        if (g_crop_on && (nd->x < g_crop[0] || nd->x > g_crop[2] || nd->y < g_crop[1] || nd->y > g_crop[3])) {
            g_crop_dropped++;
            continue;
        }
        if (!node_add_impl(nd->id, nd->x, nd->y, 0)) continue;
        if (nd->ntag) {
            classify_set_tags(o->tags + nd->tag0, (int)nd->ntag);
            classify_node(nd->id, nd->x, nd->y);
        }
    }
}

typedef struct { const uint8_t *raw; size_t len; way_parse_t out; } wparse_job_t;
typedef struct { wparse_job_t *jobs; int nb, tid, nthreads; } wparse_arg_t;
static void *wparse_worker(void *p)
{
    wparse_arg_t *a = (wparse_arg_t *)p;
    int j;
    for (j = a->tid; j < a->nb; j += a->nthreads)
        wp_block(a->jobs[j].raw, a->jobs[j].len, &a->jobs[j].out);
    return NULL;
}
static double g_w3_class, g_w3_other;

typedef struct {
    int64_t id;
    const int64_t *refs; int nref;
    const int32_t *xy; int nxy;
    const tag_t *tags; int ntag;
} c_item_t;

static void wp_apply_pre(const way_parse_t *o, c_item_t **items, size_t *nitems, size_t *icap)
{
    size_t k;
    g_cnt_ways += o->nways_total;
    g_mc.node_xy_calls += o->xy_calls;
    g_mc.node_xy_hits += o->xy_hits;
    for (k = 0; k < o->n; k++) {
        const pway_t *w = &o->ways[k];
        wayref_t *wr;
        if (seen_way_dup(w->id)) continue;
        wr = wr_get_seq(w->id);
        if (wr && !wr->refs) {
            wr->refs = (int64_t *)xmalloc((size_t)w->nref * 8);
            memcpy(wr->refs, o->refs + w->ref0, (size_t)w->nref * 8);
            wr->n = (int)w->nref;
        }
        if (!w->ntag || w->nxy < 2) continue;
        if (*nitems >= *icap) {
            size_t nc = *icap ? *icap * 2 : 4096;
            *items = (c_item_t *)xrealloc(*items, nc * sizeof(**items));
            *icap = nc;
        }
        {
            c_item_t *it = &(*items)[(*nitems)++];
            it->id = w->id;
            it->refs = o->refs + w->ref0 + w->roff;
            it->nref = (int)w->rn;
            it->xy = o->xy + 2 * w->xy0;
            it->nxy = (int)w->nxy;
            it->tags = o->tags + w->tag0;
            it->ntag = (int)w->ntag;
        }
    }
}

typedef struct {
    const c_item_t *items;
    size_t i0, i1;
    classify_worker_out_t out;
} cw_job_t;

static void *cw_worker(void *p)
{
    cw_job_t *j = (cw_job_t *)p;
    size_t i;
    classify_worker_begin();
    for (i = j->i0; i < j->i1; i++) {
        const c_item_t *it = &j->items[i];
        classify_set_tags(it->tags, it->ntag);
        classify_way(it->id, it->refs, it->nref, it->xy, it->nxy);
    }
    classify_worker_end(&j->out);
    return NULL;
}

static void pbf_console_progress(int pct, int64_t done, int64_t total,
                                 uint64_t bdone, uint64_t bskip, int *lastpct)
{
    char extra[180];
    if (pct == *lastpct) return;
    *lastpct = pct;
    if (g_pass == 1)
        snprintf(extra, sizeof extra, "%.2f/%.2f GB  relations %.0f k  blocks %llu (skipped %llu)",
                 done / 1e9, total / 1e9, g_cnt_rels / 1e3,
                 (unsigned long long)bdone, (unsigned long long)bskip);
    else if (g_pass == 2)
        snprintf(extra, sizeof extra, "%.2f/%.2f GB  nodes %.1f M  blocks %llu (skipped %llu)",
                 done / 1e9, total / 1e9, g_cnt_nodes / 1e6,
                 (unsigned long long)bdone, (unsigned long long)bskip);
    else
        snprintf(extra, sizeof extra, "%.2f/%.2f GB  ways %.1f M  blocks %llu (skipped %llu)",
                 done / 1e9, total / 1e9, g_cnt_ways / 1e6,
                 (unsigned long long)bdone, (unsigned long long)bskip);
    printf("\r      %-9s %3d%%  %-66s", g_pass_name[g_pass], pct, extra);
    fflush(stdout);
}

static void read_pbf(const char *path)
{
    FILE *f = fopen(path, "rb");
    uint8_t hdr[4], *hb = NULL, *blob = NULL;
    size_t hbcap = 0, blobcap = 0, bidx = 0;
    int64_t total, done = 0;
    int lastpct = -1, nthreads, eof = 0, j;
    int last_log_pct = -1;
    uint64_t bdone = 0, bskip = 0;
    double tf0 = now_s(), last_log = tf0, t3w = 0, t3a = 0;
    g_w3_class = g_w3_other = 0;
    pbf_job_t *jobs;
    const char *env_t = getenv("MM_THREADS");
    if (!f) die("cannot open %s", path);
    nthreads = mm_cpu_count();
    if (env_t && atoi(env_t) > 0) nthreads = atoi(env_t);
    if (nthreads > 16) nthreads = 16;
    if (nthreads < 1) nthreads = 1;
    jobs = (pbf_job_t *)calloc(PBF_BATCH, sizeof(pbf_job_t));
    if (!jobs) die("out of memory");
    xfseek64(f, 0, SEEK_END);
    total = xftell64(f);
    xfseek64(f, 0, SEEK_SET);
    while (!eof) {
        int nb = 0;
        while (nb < PBF_BATCH) {
            uint32_t hl;
            pb_t h;
            int fnum, wt, is_data = 0, skip = 0;
            uint64_t dsize = 0;
            size_t cur_bidx = bidx++;
            if (fread(hdr, 1, 4, f) != 4) { eof = 1; break; }
            hl = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
            if (hl > 64 * 1024) die("%s: bad .pbf (blob header too big)", path);
            GROW(hb, hl, hbcap, 1024);
            if (fread(hb, 1, hl, f) != hl) die("%s: truncated", path);
            h.p = hb; h.e = hb + hl;
            while ((fnum = pb_next(&h, &wt))) {
                if (fnum == 1 && wt == 2) { pb_t s = pb_bytes(&h); is_data = (s.e - s.p) == 7 && !memcmp(s.p, "OSMData", 7); }
                else if (fnum == 3) dsize = pb_varint(&h);
                else pb_skip(&h, wt);
            }
            if (dsize > 64u * 1024 * 1024) die("%s: bad .pbf (blob too big)", path);
            done += 4 + hl + (int64_t)dsize;
            if (!is_data) skip = 1;
            else if (g_pass > 1 && cur_bidx < g_bmask_len[g_file]) {
                uint8_t m = g_bmask[g_file][cur_bidx];
                if ((g_pass == 2 && !(m & BM_NODE)) || (g_pass == 3 && !(m & BM_WAY))) skip = 1;
            }
            if (skip) {
                if (xfseek64(f, (int64_t)dsize, SEEK_CUR) != 0) die("%s: seek error", path);
                bskip++;
                {
                    int pct = total ? (int)(done * 100 / total) : 0;
                    double nt = now_s();
                    pbf_console_progress(pct, done, total, bdone, bskip, &lastpct);
                    if (pct >= last_log_pct + 10 || nt - last_log > 30) {
                        mm_logf("[1/6] %s pass %d %s: %d%% (%.2f/%.2f GB), blocks %llu done %llu skipped, %.0f s",
                                path, g_pass, g_pass_name[g_pass], pct, done / 1e9, total / 1e9,
                                (unsigned long long)bdone, (unsigned long long)bskip, nt - tf0);
                        last_log_pct = pct; last_log = nt;
                    }
                }
                continue;
            }
            GROW(blob, dsize, blobcap, 65536);
            if (fread(blob, 1, (size_t)dsize, f) != dsize) die("%s: truncated", path);
            {
                pb_t bb = { blob, blob + dsize }, zdata = { 0, 0 }, rawd = { 0, 0 };
                uint64_t rsize = 0;
                pbf_job_t *jb = &jobs[nb];
                while ((fnum = pb_next(&bb, &wt))) {
                    if (fnum == 1 && wt == 2) rawd = pb_bytes(&bb);
                    else if (fnum == 2) rsize = pb_varint(&bb);
                    else if (fnum == 3 && wt == 2) zdata = pb_bytes(&bb);
                    else if (fnum == 4 && wt == 2) die("%s: lzma-compressed .pbf is not supported", path);
                    else pb_skip(&bb, wt);
                }
                jb->bidx = cur_bidx;
                jb->done_after = done;
                jb->err = 0;
                if (rawd.p) {
                    size_t rl = (size_t)(rawd.e - rawd.p);
                    if (rl > jb->raw_cap) {
                        jb->raw_cap = rl;
                        jb->raw = (uint8_t *)realloc(jb->raw, rl ? rl : 1);
                        if (!jb->raw) die("out of memory");
                    }
                    memcpy(jb->raw, rawd.p, rl);
                    jb->raw_len = rl;
                    jb->need_inflate = 0;
                    nb++;
                } else if (zdata.p) {
                    size_t zl = (size_t)(zdata.e - zdata.p);
                    if (rsize > 64u * 1024 * 1024) die("%s: bad .pbf (block too big)", path);
                    if (zl > jb->zcap) {
                        jb->zcap = zl;
                        jb->zbuf = (uint8_t *)realloc(jb->zbuf, zl ? zl : 1);
                        if (!jb->zbuf) die("out of memory");
                    }
                    if (rsize > jb->raw_cap) {
                        jb->raw_cap = (size_t)rsize;
                        jb->raw = (uint8_t *)realloc(jb->raw, rsize ? (size_t)rsize : 1);
                        if (!jb->raw) die("out of memory");
                    }
                    memcpy(jb->zbuf, zdata.p, zl);
                    jb->zlen = zl;
                    jb->rsize = (size_t)rsize;
                    jb->need_inflate = 1;
                    nb++;
                }
            }
        }
        if (nb > 0) {
            if (nthreads > 1 && nb >= 4) {
                mm_thread_t th[16];
                pbf_inflate_arg_t args[16];
                int nt = nb < nthreads ? nb : nthreads, ti;
                for (ti = 0; ti < nt; ti++) {
                    args[ti].jobs = jobs; args[ti].nb = nb; args[ti].tid = ti; args[ti].nthreads = nt;
                    if (mm_thread_create(&th[ti], pbf_inflate_worker, &args[ti]) != 0)
                        die("cannot create thread");
                }
                for (ti = 0; ti < nt; ti++) mm_thread_join(th[ti]);
            } else {
                pbf_inflate_arg_t arg = { jobs, nb, 0, 1 };
                pbf_inflate_worker(&arg);
            }
            if (g_pass == 2) {
                nparse_job_t *np;
                int nt, ti;
                for (j = 0; j < nb; j++)
                    if (jobs[j].err) die("%s: bad .pbf (zlib)", path);
                np = (nparse_job_t *)calloc((size_t)nb, sizeof(nparse_job_t));
                if (!np) die("out of memory");
                for (j = 0; j < nb; j++) { np[j].raw = jobs[j].raw; np[j].len = jobs[j].raw_len; }
                nt = nb < nthreads ? nb : nthreads;
                if (nt <= 1) {
                    for (j = 0; j < nb; j++) np_block(np[j].raw, np[j].len, &np[j].out);
                } else {
                    mm_thread_t th[16];
                    nparse_arg_t args[16];
                    for (ti = 0; ti < nt; ti++) {
                        args[ti].jobs = np; args[ti].nb = nb; args[ti].tid = ti; args[ti].nthreads = nt;
                        if (mm_thread_create(&th[ti], nparse_worker, &args[ti]) != 0)
                            die("cannot create thread");
                    }
                    for (ti = 0; ti < nt; ti++) mm_thread_join(th[ti]);
                }
                for (j = 0; j < nb; j++) {
                    np_apply(&np[j].out);
                    free(np[j].out.nodes); free(np[j].out.tags);
                    bdone++;
                    {
                        int pct = total ? (int)(jobs[j].done_after * 100 / total) : 0;
                        double nt = now_s();
                        pbf_console_progress(pct, jobs[j].done_after, total, bdone, bskip, &lastpct);
                        if (pct >= last_log_pct + 10 || nt - last_log > 30) {
                            mm_logf("[1/6] %s pass %d %s: %d%% (%.2f/%.2f GB), blocks %llu done %llu skipped, %.0f s",
                                    path, g_pass, g_pass_name[g_pass], pct, jobs[j].done_after / 1e9, total / 1e9,
                                    (unsigned long long)bdone, (unsigned long long)bskip, nt - tf0);
                            last_log_pct = pct; last_log = nt;
                        }
                    }
                }
                free(np);
            } else if (g_pass == 3) {
                wparse_job_t *wp;
                int nt, ti;
                for (j = 0; j < nb; j++)
                    if (jobs[j].err) die("%s: bad .pbf (zlib)", path);
                wp = (wparse_job_t *)calloc((size_t)nb, sizeof(wparse_job_t));
                if (!wp) die("out of memory");
                for (j = 0; j < nb; j++) { wp[j].raw = jobs[j].raw; wp[j].len = jobs[j].raw_len; }
                nt = nb < nthreads ? nb : nthreads;
                {
                    double tw = now_s();
                    if (nt <= 1) {
                        for (j = 0; j < nb; j++) wp_block(wp[j].raw, wp[j].len, &wp[j].out);
                    } else {
                        mm_thread_t th[16];
                        wparse_arg_t args[16];
                        for (ti = 0; ti < nt; ti++) {
                            args[ti].jobs = wp; args[ti].nb = nb; args[ti].tid = ti; args[ti].nthreads = nt;
                            if (mm_thread_create(&th[ti], wparse_worker, &args[ti]) != 0)
                                die("cannot create thread");
                        }
                        for (ti = 0; ti < nt; ti++) mm_thread_join(th[ti]);
                    }
                    t3w += now_s() - tw;
                }
                {
                    double ta = now_s();
                    c_item_t *items = NULL;
                    size_t nitems = 0, icap = 0;
                    for (j = 0; j < nb; j++) {
                        wp_apply_pre(&wp[j].out, &items, &nitems, &icap);
                        bdone++;
                        {
                            int pct = total ? (int)(jobs[j].done_after * 100 / total) : 0;
                            double ntw = now_s();
                            pbf_console_progress(pct, jobs[j].done_after, total, bdone, bskip, &lastpct);
                            if (pct >= last_log_pct + 10 || ntw - last_log > 30) {
                                mm_logf("[1/6] %s pass %d %s: %d%% (%.2f/%.2f GB), blocks %llu done %llu skipped, %.0f s",
                                        path, g_pass, g_pass_name[g_pass], pct, jobs[j].done_after / 1e9, total / 1e9,
                                        (unsigned long long)bdone, (unsigned long long)bskip, ntw - tf0);
                                last_log_pct = pct; last_log = ntw;
                            }
                        }
                    }
                    if (nitems) {
                        int nc = nthreads;
                        cw_job_t cjobs[16];
                        double tcl = now_s();
                        if ((size_t)nc > nitems) nc = (int)nitems;
                        for (ti = 0; ti < nc; ti++) {
                            cjobs[ti].items = items;
                            cjobs[ti].i0 = nitems * (size_t)ti / (size_t)nc;
                            cjobs[ti].i1 = nitems * (size_t)(ti + 1) / (size_t)nc;
                            memset(&cjobs[ti].out, 0, sizeof(cjobs[ti].out));
                        }
                        if (nc <= 1) {
                            cw_worker(&cjobs[0]);
                        } else {
                            mm_thread_t cth[16];
                            for (ti = 0; ti < nc; ti++)
                                if (mm_thread_create(&cth[ti], cw_worker, &cjobs[ti]) != 0)
                                    die("cannot create thread");
                            for (ti = 0; ti < nc; ti++) mm_thread_join(cth[ti]);
                        }
                        for (ti = 0; ti < nc; ti++) classify_worker_merge(&cjobs[ti].out);
                        g_w3_class += now_s() - tcl;
                    }
                    xfree(items);
                    for (j = 0; j < nb; j++) {
                        free(wp[j].out.ways); free(wp[j].out.refs); free(wp[j].out.xy); free(wp[j].out.tags);
                    }
                    t3a += now_s() - ta;
                }
                free(wp);
            } else {
                for (j = 0; j < nb; j++) {
                    uint8_t mask = 0;
                    if (jobs[j].err) die("%s: bad .pbf (zlib)", path);
                    do_block(jobs[j].raw, jobs[j].raw_len, g_pass == 1 ? &mask : NULL);
                    if (g_pass == 1) bmask_set(g_file, jobs[j].bidx, mask);
                    bdone++;
                    {
                        int pct = total ? (int)(jobs[j].done_after * 100 / total) : 0;
                        double nt = now_s();
                        pbf_console_progress(pct, jobs[j].done_after, total, bdone, bskip, &lastpct);
                        if (pct >= last_log_pct + 10 || nt - last_log > 30) {
                            mm_logf("[1/6] %s pass %d %s: %d%% (%.2f/%.2f GB), blocks %llu done %llu skipped, %.0f s",
                                    path, g_pass, g_pass_name[g_pass], pct, jobs[j].done_after / 1e9, total / 1e9,
                                    (unsigned long long)bdone, (unsigned long long)bskip, nt - tf0);
                            last_log_pct = pct; last_log = nt;
                        }
                    }
                }
            }
        }
    }
    pbf_console_progress(100, total, total, bdone, bskip, &lastpct);
    mm_progress_end();
    mm_logf("[1/6] %s pass %d %s done: %.2f GB, blocks %llu done %llu skipped, %.1f s",
            path, g_pass, g_pass_name[g_pass], total / 1e9,
            (unsigned long long)bdone, (unsigned long long)bskip, now_s() - tf0);
    if (g_pass == 3)
        mm_logf("[1/6] %s ways detail: workers %.1f s, apply %.1f s (classify_way %.1f s, rest %.1f s)",
                path, t3w, t3a, g_w3_class, g_w3_other + (t3a - g_w3_class));
    fclose(f);
    for (j = 0; j < PBF_BATCH; j++) { free(jobs[j].zbuf); free(jobs[j].raw); }
    free(jobs);
    xfree(hb); xfree(blob);
}

/* ------------------------------------------------------------ relations -> objects */

static int refs_xy(const int64_t *refs, int n, int32_t **xy, size_t *cap)
{
    int i, k = 0;
    GROW(*xy, (size_t)n * 2, *cap, 4096);
    for (i = 0; i < n; i++) if (node_xy_q(refs[i], *xy + 2 * k)) k++;
    return k;
}

/* the member ways of a multipolygon joined into closed rings */
static MM_TLS char *mp_used;
static MM_TLS size_t mp_usedcap;
static MM_TLS int64_t *mp_ring;
static MM_TLS size_t mp_ringcap;
static MM_TLS int32_t *mp_xy, *mp_all;
static MM_TLS size_t mp_xycap, mp_allcap;
static MM_TLS int *mp_rlen;
static MM_TLS size_t mp_rlencap;
static MM_TLS uint8_t *mp_rinner;
static MM_TLS size_t mp_rinnercap;

static void build_mp_tls_free(void)
{
    xfree(mp_used); mp_used = NULL; mp_usedcap = 0;
    xfree(mp_ring); mp_ring = NULL; mp_ringcap = 0;
    xfree(mp_xy); mp_xy = NULL; mp_xycap = 0;
    xfree(mp_all); mp_all = NULL; mp_allcap = 0;
    xfree(mp_rlen); mp_rlen = NULL; mp_rlencap = 0;
    xfree(mp_rinner); mp_rinner = NULL; mp_rinnercap = 0;
}

static void build_mp(const rel_t *r)
{
    char *used = mp_used; size_t usedcap = mp_usedcap;
    int64_t *ring = mp_ring; size_t ringcap = mp_ringcap;
    int32_t *xy = mp_xy, *all = mp_all; size_t xycap = mp_xycap, allcap = mp_allcap;
    int *rlen = mp_rlen; size_t rlencap = mp_rlencap;
    uint8_t *rinner = mp_rinner; size_t rinnercap = mp_rinnercap;
    int k, left = r->nways, nr = 0;
    size_t nall = 0;
    GROW(used, (size_t)r->nways, usedcap, 256);
    memset(used, 0, (size_t)r->nways);
    for (k = 0; k < r->nways; k++) {
        wayref_t *w = wr_get(r->ways[k]);
        if (!w || !w->refs || w->n < 2) { used[k] = 1; left--; }
    }
    while (left > 0) {
        size_t rn;
        int start = -1, grew = 1, inner;
        wayref_t *w;
        for (k = 0; k < r->nways; k++) if (!used[k]) { start = k; break; }
        if (start < 0) break;
        w = wr_get(r->ways[start]);
        inner = r->inner[start];
        GROW(ring, (size_t)w->n, ringcap, 4096);
        memcpy(ring, w->refs, (size_t)w->n * 8);
        rn = (size_t)w->n;
        used[start] = 1;
        left--;
        while (ring[0] != ring[rn - 1] && grew) {
            grew = 0;
            for (k = 0; k < r->nways; k++) {
                int j;
                if (used[k] || r->inner[k] != inner) continue;
                w = wr_get(r->ways[k]);
                GROW(ring, rn + (size_t)w->n, ringcap, 4096);
                if (w->refs[0] == ring[rn - 1]) {
                    for (j = 1; j < w->n; j++) ring[rn++] = w->refs[j];
                } else if (w->refs[w->n - 1] == ring[rn - 1]) {
                    for (j = w->n - 2; j >= 0; j--) ring[rn++] = w->refs[j];
                } else continue;
                used[k] = 1;
                left--;
                grew = 1;
                break;
            }
        }
        if (ring[0] == ring[rn - 1] && rn >= 4) {
            int n = refs_xy(ring, (int)rn - 1, &xy, &xycap);
            if (n >= 3) {
                GROW(all, nall + (size_t)n * 2, allcap, 4096);
                memcpy(all + nall, xy, (size_t)n * 8);
                nall += (size_t)n * 2;
                GROW(rlen, nr, rlencap, 64);
                GROW(rinner, nr, rinnercap, 64);
                rlen[nr] = n;
                rinner[nr] = (uint8_t)inner;
                nr++;
            }
        }
    }
    if (r->kind == REL_TOWN_BOUND) {
        if (nr) search_add_boundary(r->label, r->place, r->place_node, all, rlen, rinner, nr);
    } else if (nr == 1) obj_add(r->cls, r->label ? SOF_LABEL : 0, r->label, all, rlen[0]);
    else if (nr > 1) obj_add_rings(r->cls, (r->label ? SOF_LABEL : 0) | SOF_RINGS, r->label, all, rlen, nr);
    mp_used = used; mp_usedcap = usedcap;
    mp_ring = ring; mp_ringcap = ringcap;
    mp_xy = xy; mp_xycap = xycap;
    mp_all = all; mp_allcap = allcap;
    mp_rlen = rlen; mp_rlencap = rlencap;
    mp_rinner = rinner; mp_rinnercap = rinnercap;
}

#define RB_WAVE 65536

typedef struct {
    size_t i0, i1;
    const size_t *boff;
    const uint8_t *bflags;
    long nmp, nborder;
    classify_worker_out_t out;
    int32_t *xy;
    size_t xycap;
} rw_job_t;

static void *rw_worker(void *p)
{
    rw_job_t *j = (rw_job_t *)p;
    size_t i;
    int k;
    classify_worker_begin();
    {
        void *tab = str_worker_take();
        str_worker_free(tab);              /* relation strings are already global ids */
    }
    for (i = j->i0; i < j->i1; i++) {
        rel_t *r = &g_rel[i];
        if (r->kind == REL_MP) { build_mp(r); j->nmp++; }
        else if (r->kind == REL_TOWN_BOUND) build_mp(r);
        else if (r->kind == REL_BORDER) {
            size_t off = j->boff[i];
            if (off) {
                size_t base = off - 1;
                for (k = 0; k < r->nways; k++) {
                    wayref_t *w;
                    int n;
                    if (!j->bflags[base + k]) continue;
                    w = wr_get(r->ways[k]);
                    if (!w || !w->refs) continue;
                    n = refs_xy(w->refs, w->n, &j->xy, &j->xycap);
                    if (n >= 2) { obj_add(SC_BORDER, 0, 0, j->xy, n); j->nborder++; }
                }
            }
        }
    }
    classify_worker_end(&j->out);
    xfree(j->xy); j->xy = NULL; j->xycap = 0;
    build_mp_tls_free();
    return NULL;
}

static void build_relations(void)
{
    size_t i;
    int k;
    size_t *boff = NULL;
    uint8_t *bflags = NULL;
    size_t bf_n = 0, bf_cap = 0;
    idset_t border_ways = { 0, 0, 0 };
    long nmp = 0, nborder = 0;
    int lastp = -1;
    int nthreads;
    double t0 = now_s(), last_log = t0;
    char extra[160];
    const char *env_t = getenv("MM_THREADS");
    nthreads = mm_cpu_count();
    if (env_t && atoi(env_t) > 0) nthreads = atoi(env_t);
    if (nthreads > 16) nthreads = 16;
    if (nthreads < 1) nthreads = 1;
    printf("[1/6] relations -> objects\n");
    mm_progress("relations", 0, (uint64_t)g_nrel, "start", &lastp);

    /* restrictions only touch g_restr; keep their exact relation order */
    {
        size_t rcap = 0;
        for (i = 0; i < g_nrel; i++) {
            rel_t *r = &g_rel[i];
            if (r->kind != REL_RESTR) continue;
            GROW(g_restr, g_nrestr, rcap, 1024);
            g_restr[g_nrestr].from_way = r->from;
            g_restr[g_nrestr].via_node = r->via;
            g_restr[g_nrestr].to_way = r->to;
            g_restr[g_nrestr].only = r->only;
            g_nrestr++;
        }
    }

    /* which border-way occurrence is the first one (dedup by way id, in relation order) */
    if (g_nrel) boff = (size_t *)xcalloc(g_nrel, sizeof(size_t));
    for (i = 0; i < g_nrel; i++) {
        rel_t *r = &g_rel[i];
        if (r->kind != REL_BORDER) continue;
        boff[i] = bf_n + 1;
        GROW(bflags, bf_n + r->nways, bf_cap, 1024);
        for (k = 0; k < r->nways; k++) {
            wayref_t *w = wr_get(r->ways[k]);
            bflags[bf_n++] = (w && w->refs && !idset_test_add(&border_ways, r->ways[k])) ? 1 : 0;
        }
    }

    for (i = 0; i < g_nrel; i += RB_WAVE) {
        size_t w1 = i + RB_WAVE < g_nrel ? i + RB_WAVE : g_nrel;
        size_t wn = w1 - i;
        int nc = nthreads, ti;
        rw_job_t rjobs[16];
        if ((size_t)nc > wn) nc = (int)wn;
        for (ti = 0; ti < nc; ti++) {
            rjobs[ti].i0 = i + wn * (size_t)ti / (size_t)nc;
            rjobs[ti].i1 = i + wn * (size_t)(ti + 1) / (size_t)nc;
            rjobs[ti].boff = boff;
            rjobs[ti].bflags = bflags;
            rjobs[ti].nmp = 0;
            rjobs[ti].nborder = 0;
            rjobs[ti].xy = NULL;
            rjobs[ti].xycap = 0;
            memset(&rjobs[ti].out, 0, sizeof(rjobs[ti].out));
        }
        if (nc <= 1) {
            rw_worker(&rjobs[0]);
        } else {
            mm_thread_t rth[16];
            for (ti = 0; ti < nc; ti++)
                if (mm_thread_create(&rth[ti], rw_worker, &rjobs[ti]) != 0)
                    die("cannot create thread");
            for (ti = 0; ti < nc; ti++) mm_thread_join(rth[ti]);
        }
        for (ti = 0; ti < nc; ti++) {
            classify_worker_merge(&rjobs[ti].out);
            nmp += rjobs[ti].nmp;
            nborder += rjobs[ti].nborder;
        }
        {
            double nt = now_s();
            snprintf(extra, sizeof extra, "relations %zu/%zu, multipolygons %ld, border pieces %ld", w1, g_nrel, nmp, nborder);
            mm_progress("relations", w1, (uint64_t)g_nrel, extra, &lastp);
            if (nt - last_log > 30) {
                mm_logf("[1/6] build_relations %d%% (%zu/%zu relations, %ld multipolygons, %ld border pieces, %.0f s)",
                        lastp, w1, g_nrel, nmp, nborder, nt - t0);
                last_log = nt;
            }
        }
    }
    snprintf(extra, sizeof extra, "%ld multipolygons, %ld border pieces", nmp, nborder);
    mm_progress("relations", (uint64_t)g_nrel, (uint64_t)g_nrel, extra, &lastp);
    mm_progress_end();
    printf("      %ld multipolygons, %ld border pieces\n", nmp, nborder);
    xfree(boff);
    xfree(bflags);
    xfree(border_ways.t);
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

void pbf_read_all(char **files, int nfiles)
{
    size_t i;
    g_nfiles = nfiles;
    for (g_pass = 1; g_pass <= 3; g_pass++) {
        double tpass = now_s();
        char detail[256];
        uint64_t n0 = g_cnt_nodes, w0 = g_cnt_ways, r0 = g_cnt_rels;
        printf("[1/6] pass %d/3: %s\n", g_pass, g_pass_name[g_pass]);
        mm_logf("[1/6] pass %d/3 %s start (%d file(s))", g_pass, g_pass_name[g_pass], nfiles);
        if (g_pass == 3) search_prepare_classify();
        mm_count_snap();
        for (g_file = 0; g_file < nfiles; g_file++) {
            if (nfiles > 1) printf("      %s\n", files[g_file]);
            read_pbf(files[g_file]);
            if (g_pass == 2) nodes_file_done();
        }
        if (g_pass == 1) wr_order_build();
        /* each file deduplicates ways/relations of the earlier ones: a new set per pass */
        seen_ways_reset();
        xfree(g_seen_rels.t); memset(&g_seen_rels, 0, sizeof(g_seen_rels));
        snprintf(detail, sizeof detail, "read: %.1f M nodes, %.2f M ways, %.0f k relations",
                 (g_cnt_nodes - n0) / 1e6, (g_cnt_ways - w0) / 1e6, (g_cnt_rels - r0) / 1e3);
        mm_count_log(g_pass_name[g_pass], tpass, detail);
    }
    for (i = 0; i < (size_t)nfiles; i++) {
        xfree(g_bmask[i]); g_bmask[i] = NULL; g_bmask_len[i] = g_bmask_cap[i] = 0;
    }
    printf("      %.1f M nodes, %.2f M ways, %.0f k relations read\n",
           g_cnt_nodes / 1e6, g_cnt_ways / 1e6, g_cnt_rels / 1e3);
    if (g_node_run_peak) printf("      node sort run peak: %.1f MB\n", g_node_run_peak / 1048576.0);
    {
        double tbr = now_s();
        mm_count_snap();
        build_relations();
        mm_count_log("build_relations", tbr, NULL);
    }
    if (g_nbarriers) qsort(g_barriers, g_nbarriers, 8, cmp_i64);
    for (i = 0; i < g_nrel; i++) { xfree(g_rel[i].ways); xfree(g_rel[i].inner); }
    xfree(g_rel); g_rel = NULL; g_nrel = 0;
    for (i = 0; i < g_wrcap; i++) xfree(g_wr[i].refs);
    xfree(g_wr); g_wr = NULL; g_wrcap = g_nwr = 0;
    xfree(g_wr_order); g_wr_order = NULL; g_wr_norder = g_wr_pos = 0;
    g_wr_cur_file = -1; g_wr_broken = g_wr_have_last = 0;
}
