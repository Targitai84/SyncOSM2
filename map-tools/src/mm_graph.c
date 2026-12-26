/*
 * mapmaker: the road graph.
 *
 * Nodes are where roads meet or end (and barriers); an edge is the piece of
 * road between two nodes with its points. G0 squares (depth g0_depth) hold
 * every node of the square and every edge with an end there. G1 (depth
 * g1_depth, in index.smi) is the main-road network: nodes at junctions of
 * main roads, an edge per chain of main-road edges between them, with the
 * list of those G0 edges.
 */
#include "mm.h"
#include <errno.h>

#define G0_DEPTH 13
#define G1_DEPTH 10
#define ISOLATED_EDGES 300           /* a separate piece of road network smaller than this: no starts there */

typedef struct {
    uint32_t a, b;                   /* gid */
    uint64_t geo;                    /* first point in g_egeo */
    uint32_t npts;
    uint32_t road;
    float    len;
    uint16_t flags;
    uint32_t la, lb;                 /* local index in the G0 square of a / of b */
} gedge_t;

static int64_t  *g_gid_osm;          /* gid -> osm node id (synthetic: -1) */
static int32_t  *g_gxy;              /* gid -> x,y */
static size_t    g_ngid, g_gidcap;
static gedge_t  *g_e;
static size_t    g_ne, g_ecap;
static int32_t  *g_egeo;
static uint64_t  g_negeo, g_egeocap;
static uint32_t *g_adj0, *g_adj;     /* CSR over gid */

typedef struct { uint32_t from, via, to, only; } grestr_t;
static grestr_t *g_gr;
static size_t    g_ngr;
/* restrictions grouped by the G0 tile of their via node (stable order):
 * tile t owns g_restr_by_tile[g_restr_tile0[t] .. g_restr_tile0[t+1]) */
static uint32_t *g_restr_tile0;
static uint32_t *g_restr_by_tile;

/* G0 squares */
typedef struct {
    uint64_t key;
    uint32_t node0, nnodes;          /* range in g_tnodes */
    uint32_t *edges;                 /* edges with an end here, ascending */
    uint32_t nedges, ecap;
} tile_t;
static tile_t   *g_tiles;
static size_t    g_ntiles;
static uint32_t *g_tnodes;           /* gids sorted by (square, gid) */
static uint32_t *g_gtile, *g_glocal; /* gid -> square index, local index */
/* tiles grouped by region (stable: tile order inside a region is unchanged) */
static uint32_t *g_tile_reg0;        /* region -> range in g_tile_by_reg */
static uint32_t *g_tile_by_reg;

/* G1 */
static uint32_t *g_g1of;             /* gid -> G1 node number or SM_NONE */
static uint32_t *g_g1gid;            /* G1 node -> gid */
static uint32_t *g_g1local;          /* G1 node -> index inside its G1 square */
static size_t    g_ng1;
typedef struct { uint32_t a, b; uint32_t ch0, nch; float len, time; uint8_t cls; uint16_t flags; } g1edge_t;
static g1edge_t *g_g1e;
static size_t    g_ng1e, g_g1ecap;
static uint32_t *g_chain;            /* edge << 1 | reversed */
static size_t    g_nchain, g_chaincap;

static long g_cnt_isolated, g_cnt_restr_bad;

/* ------------------------------------------------------------ helpers */

#define RID_RUN_CAP (1u << 20)
#define RID_MERGE_FANIN 64
#define RID_READ_CAP 8192
#define RID_WRITE_CAP 16384
typedef struct { char path[700]; uint64_t n; } rid_run_t;
typedef struct {
    FILE *f;
    int64_t buf[RID_READ_CAP];
    size_t pos, n;
    int64_t cur;
} rid_src_t;
static char **g_rid_temp_paths;
static size_t g_nrid_temp_paths, g_rid_temp_cap;
static unsigned g_rid_run_seq;
static int g_rid_cleanup_registered;
static int64_t *g_jid;
static size_t g_njid, g_jidcap;

static void rid_cleanup(void)
{
    size_t i;
    for (i = 0; i < g_nrid_temp_paths; i++) {
        remove(g_rid_temp_paths[i]);
        xfree(g_rid_temp_paths[i]);
    }
    xfree(g_rid_temp_paths);
    g_rid_temp_paths = NULL; g_nrid_temp_paths = g_rid_temp_cap = 0;
}

static FILE *rid_new_file(char *path, size_t cap)
{
    unsigned tries;
    FILE *f = NULL;
    for (tries = 0; tries < 100; tries++) {
        snprintf(path, cap, "%s/mm_graph_ids_%lld_%u_%u.tmp", g_opt.out,
                 (long long)time(NULL), (unsigned)(uintptr_t)&g_rid_temp_paths,
                 g_rid_run_seq++);
        f = fopen(path, "wbx");
        if (f) break;
    }
    if (!f) die("cannot create graph ID sort run in %s", g_opt.out);
    if (!g_rid_cleanup_registered) {
        atexit(rid_cleanup);
        g_rid_cleanup_registered = 1;
    }
    GROW(g_rid_temp_paths, g_nrid_temp_paths, g_rid_temp_cap, 32);
    g_rid_temp_paths[g_nrid_temp_paths++] = xstrdup(path);
    return f;
}

static void rid_remove_file(const char *path)
{
    if (remove(path) != 0 && errno != ENOENT) die("cannot remove graph ID sort run %s", path);
}

/* LSD radix sort of 64-bit ids (4 x 16 bits); ids are positive */
static int64_t *g_rs_tmp;
static size_t g_rs_cap;
static void sort_i64(int64_t *a, size_t n)
{
    size_t i;
    int p;
    int64_t *src = a, *dst;
    if (n < 2) return;
    if (n > g_rs_cap) {
        g_rs_cap = n;
        xfree(g_rs_tmp);
        g_rs_tmp = (int64_t *)xmalloc(n * sizeof(int64_t));
    }
    dst = g_rs_tmp;
    for (p = 0; p < 4; p++) {
        static size_t cnt[65536];
        size_t sum = 0;
        int sh = p * 16;
        memset(cnt, 0, sizeof(cnt));
        for (i = 0; i < n; i++) cnt[((uint64_t)src[i] >> sh) & 0xFFFF]++;
        for (i = 0; i < 65536; i++) { size_t c = cnt[i]; cnt[i] = sum; sum += c; }
        for (i = 0; i < n; i++) dst[cnt[((uint64_t)src[i] >> sh) & 0xFFFF]++] = src[i];
        { int64_t *t = src; src = dst; dst = t; }
    }
    if (src != a) memcpy(a, src, n * sizeof(int64_t));
}

static void rid_write_run(rid_run_t **runs, size_t *nruns, size_t *cap,
                          const int64_t *ids, size_t n)
{
    FILE *f;
    rid_run_t *r;
    if (!n) return;
    sort_i64((int64_t *)ids, n);
    if (*nruns == *cap) {
        size_t nc = *cap ? *cap * 2 : 32;
        *runs = (rid_run_t *)xrealloc(*runs, nc * sizeof(rid_run_t));
        *cap = nc;
    }
    r = &(*runs)[*nruns];
    f = rid_new_file(r->path, sizeof(r->path));
    if (fwrite(ids, sizeof(int64_t), n, f) != n) die("cannot write graph ID sort run %s", r->path);
    if (fclose(f) != 0) die("cannot close graph ID sort run %s", r->path);
    r->n = n;
    (*nruns)++;
}

static int rid_src_next(rid_src_t *s)
{
    if (s->pos == s->n) {
        s->n = fread(s->buf, sizeof(int64_t), RID_READ_CAP, s->f);
        s->pos = 0;
        if (!s->n) return 0;
    }
    s->cur = s->buf[s->pos++];
    return 1;
}

static int rid_src_less(const rid_src_t *src, size_t a, size_t b)
{
    if (src[a].cur != src[b].cur) return src[a].cur < src[b].cur;
    return a < b;
}

static void rid_heap_push(size_t *heap, size_t *n, size_t v, const rid_src_t *src)
{
    size_t i = (*n)++;
    while (i) {
        size_t p = (i - 1) / 2;
        if (!rid_src_less(src, v, heap[p])) break;
        heap[i] = heap[p]; i = p;
    }
    heap[i] = v;
}

static size_t rid_heap_pop(size_t *heap, size_t *n, const rid_src_t *src)
{
    size_t out = heap[0], v = heap[--(*n)], i = 0;
    while (i * 2 + 1 < *n) {
        size_t c = i * 2 + 1;
        if (c + 1 < *n && rid_src_less(src, heap[c + 1], heap[c])) c++;
        if (!rid_src_less(src, heap[c], v)) break;
        heap[i] = heap[c]; i = c;
    }
    if (*n) heap[i] = v;
    return out;
}

static rid_run_t rid_merge_group(const rid_run_t *runs, size_t n)
{
    rid_run_t out;
    rid_src_t *src = (rid_src_t *)xcalloc(n, sizeof(rid_src_t));
    size_t *heap = (size_t *)xmalloc((n + 1) * sizeof(size_t));
    size_t i, nh = 0;
    uint64_t total = 0, written = 0;
    int64_t wbuf[RID_WRITE_CAP];
    size_t wn = 0;
    FILE *fo;
    fo = rid_new_file(out.path, sizeof(out.path));
    for (i = 0; i < n; i++) {
        src[i].f = fopen(runs[i].path, "rb");
        if (!src[i].f) die("cannot open graph ID sort run %s", runs[i].path);
        total += runs[i].n;
        if (rid_src_next(&src[i])) rid_heap_push(heap, &nh, i, src);
    }
    while (nh) {
        size_t si = rid_heap_pop(heap, &nh, src);
        wbuf[wn++] = src[si].cur;
        if (wn == RID_WRITE_CAP) {
            if (fwrite(wbuf, sizeof(int64_t), wn, fo) != wn) die("cannot write graph ID sort run %s", out.path);
            written += wn; wn = 0;
        }
        if (rid_src_next(&src[si])) rid_heap_push(heap, &nh, si, src);
    }
    if (wn) {
        if (fwrite(wbuf, sizeof(int64_t), wn, fo) != wn) die("cannot write graph ID sort run %s", out.path);
        written += wn;
    }
    if (fclose(fo) != 0) die("cannot close graph ID sort run %s", out.path);
    for (i = 0; i < n; i++) {
        fclose(src[i].f);
        rid_remove_file(runs[i].path);
    }
    xfree(src); xfree(heap);
    if (written != total) die("graph ID merge count mismatch");
    out.n = written;
    return out;
}

static void rid_emit_junction(int64_t id, uint64_t count, const int64_t *ext,
                              size_t next, size_t *ext_i)
{
    while (*ext_i < next && ext[*ext_i] < id) (*ext_i)++;
    if (count >= 2 || (*ext_i < next && ext[*ext_i] == id)) {
        GROW(g_jid, g_njid, g_jidcap, 1u << 16);
        g_jid[g_njid++] = id;
    }
}

static void find_nodes_external(const int64_t *ext, size_t next)
{
    int64_t *stage = (int64_t *)xmalloc((size_t)RID_RUN_CAP * sizeof(int64_t));
    rid_run_t *runs = NULL;
    size_t nruns = 0, rcap = 0, i, ext_i = 0;
    size_t used = 0;
    int lastp = -1;
    double t0 = now_s(), last_log = t0;
    char extra[160];
    mm_logf("graph: find_nodes external sort of %llu refs, run cap %u", (unsigned long long)g_nrrefs, RID_RUN_CAP);
    mm_progress("sort runs", 0, (uint64_t)g_nrrefs, "start", &lastp);

    for (i = 0; i < (size_t)g_nrrefs; i++) {
        stage[used++] = g_rrefs[i];
        if (used == RID_RUN_CAP) {
            rid_write_run(&runs, &nruns, &rcap, stage, used); used = 0;
            {
                double nt = now_s();
                snprintf(extra, sizeof extra, "refs %zu/%llu, runs %zu", i + 1, (unsigned long long)g_nrrefs, nruns);
                mm_progress("sort runs", i + 1, (size_t)g_nrrefs, extra, &lastp);
                if (nt - last_log > 30) {
                    mm_logf("graph: find_nodes runs %d%% (%zu/%llu refs, %zu runs, %.0f s)",
                            lastp, i + 1, (unsigned long long)g_nrrefs, nruns, nt - t0);
                    last_log = nt;
                }
            }
        }
    }
    if (used) rid_write_run(&runs, &nruns, &rcap, stage, used);
    xfree(stage);
    snprintf(extra, sizeof extra, "runs %zu, refs %llu", nruns, (unsigned long long)g_nrrefs);
    mm_progress("sort runs", (uint64_t)g_nrrefs, (uint64_t)g_nrrefs, extra, &lastp);
    mm_progress_end();
    mm_logf("graph: find_nodes sort runs written: %zu run(s) in %.1f s", nruns, now_s() - t0);

    while (nruns > RID_MERGE_FANIN) {
        rid_run_t *next_runs = NULL;
        size_t nn = 0, ncap = 0, start;
        double tm = now_s();
        int lp2 = -1;
        for (start = 0; start < nruns; start += RID_MERGE_FANIN) {
            size_t n = nruns - start;
            if (n > RID_MERGE_FANIN) n = RID_MERGE_FANIN;
            if (nn == ncap) {
                size_t nc = ncap ? ncap * 2 : 32;
                next_runs = (rid_run_t *)xrealloc(next_runs, nc * sizeof(rid_run_t));
                ncap = nc;
            }
            if (n == 1) next_runs[nn++] = runs[start];
            else next_runs[nn++] = rid_merge_group(runs + start, n);
            {
                double nt = now_s();
                snprintf(extra, sizeof extra, "runs %zu/%zu, output runs %zu", start + n, nruns, nn);
                mm_progress("find_nodes merge", start + n, nruns, extra, &lp2);
                if (nt - last_log > 30) {
                    mm_logf("graph: find_nodes merge %d%% (%zu/%zu runs, %zu output runs, %.0f s)",
                            lp2, start + n, nruns, nn, nt - tm);
                    last_log = nt;
                }
            }
        }
        snprintf(extra, sizeof extra, "runs %zu, output runs %zu", nruns, nn);
        mm_progress("find_nodes merge", nruns, nruns, extra, &lp2);
        mm_progress_end();
        xfree(runs); runs = next_runs; nruns = nn; rcap = ncap;
        mm_logf("graph: find_nodes merge pass done, %zu run(s) left (%.1f s)", nruns, now_s() - tm);
    }

    if (nruns) {
        size_t nh = 0, j;
        uint64_t count = 0, total_in = 0, seen_vals = 0;
        int have = 0;
        int64_t id = 0;
        int lp3 = -1;
        double tfm = now_s(), lfm = tfm;
        rid_src_t *src = (rid_src_t *)xcalloc(nruns, sizeof(rid_src_t));
        size_t *heap = (size_t *)xmalloc((nruns + 1) * sizeof(size_t));
        for (j = 0; j < nruns; j++) {
            src[j].f = fopen(runs[j].path, "rb");
            if (!src[j].f) die("cannot open graph ID sort run %s", runs[j].path);
            total_in += runs[j].n;
            if (rid_src_next(&src[j])) rid_heap_push(heap, &nh, j, src);
        }
        mm_logf("graph: find_nodes final merge of %zu run(s), %llu values", nruns, (unsigned long long)total_in);
        mm_progress("final merge", 0, (size_t)total_in, "start", &lp3);
        while (nh) {
            size_t si = rid_heap_pop(heap, &nh, src);
            int64_t cur = src[si].cur;
            if (!have) { id = cur; count = 1; have = 1; }
            else if (cur == id) count++;
            else { rid_emit_junction(id, count, ext, next, &ext_i); id = cur; count = 1; }
            seen_vals++;
            if (rid_src_next(&src[si])) rid_heap_push(heap, &nh, si, src);
            if ((seen_vals & 0xFFFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "values %llu/%llu, junctions %zu", (unsigned long long)seen_vals, (unsigned long long)total_in, g_njid);
                mm_progress("final merge", (size_t)seen_vals, (size_t)total_in, extra, &lp3);
                if (nt - lfm > 30) {
                    mm_logf("graph: find_nodes final merge %d%% (%llu/%llu values, %zu junctions, %.0f s)",
                            lp3, (unsigned long long)seen_vals, (unsigned long long)total_in, g_njid, nt - tfm);
                    lfm = nt;
                }
            }
        }
        if (have) rid_emit_junction(id, count, ext, next, &ext_i);
        snprintf(extra, sizeof extra, "values %llu, junctions %zu", (unsigned long long)total_in, g_njid);
        mm_progress("final merge", (size_t)total_in, (size_t)total_in, extra, &lp3);
        mm_progress_end();
        mm_logf("graph: find_nodes final merge done: %zu junctions in %.1f s", g_njid, now_s() - tfm);
        for (j = 0; j < nruns; j++) { fclose(src[j].f); rid_remove_file(runs[j].path); }
        xfree(src); xfree(heap);
    }
    xfree(runs);
    rid_cleanup();
    if (g_njid < g_jidcap) {
        int64_t *compact = (int64_t *)xmalloc(g_njid * 8 + 8);
        if (g_njid) memcpy(compact, g_jid, g_njid * 8);
        xfree(g_jid); g_jid = compact; g_jidcap = g_njid;
    }
}

/* graph node osm ids, sorted */

static MM_TLS size_t g_gid_hint;
static uint32_t gid_of_c(int64_t osm, uint64_t *hits)
{
    size_t lo, hi, h;
    h = g_gid_hint;
    if (h < g_njid && g_jid[h] <= osm) {
        size_t step = 1;
        lo = h;
        while (lo + step < g_njid && g_jid[lo + step] <= osm) { lo += step; step <<= 1; }
        hi = lo + step + 1;
        if (hi > g_njid) hi = g_njid;
    } else {
        lo = 0; hi = g_njid;
    }
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_jid[m] < osm) lo = m + 1; else hi = m;
    }
    if (lo < g_njid && g_jid[lo] == osm) { (*hits)++; g_gid_hint = lo; return (uint32_t)lo; }
    return SM_NONE;
}
static uint32_t gid_of(int64_t osm)
{
    g_mc.gid_of_calls++;
    return gid_of_c(osm, &g_mc.gid_of_hits);
}

static int is_barrier(int64_t id)
{
    size_t lo = 0, hi = g_nbarriers;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (g_barriers[m] < id) lo = m + 1; else hi = m;
    }
    return lo < g_nbarriers && g_barriers[lo] == id;
}

static uint64_t g0_key(int32_t x, int32_t y) { return SM_KEY(0, G0_DEPTH, sm_index(G0_DEPTH, x), sm_index(G0_DEPTH, y)); }
static uint64_t g1_key(int32_t x, int32_t y) { return SM_KEY(0, G1_DEPTH, sm_index(G1_DEPTH, x), sm_index(G1_DEPTH, y)); }

static int dir_ok(const gedge_t *e, int rev) { return rev ? !(e->flags & SEF_ONEWAY) : !(e->flags & SEF_ONEWAYREV); }

static float edge_time(const gedge_t *e)
{
    const road_t *r = &g_roads[e->road];
    return e->len / (sm_edge_speed(r->rc, r->maxspeed, e->flags) / 3.6f);
}

/* ------------------------------------------------------------ build */

/* roads lose the nodes outside the extracts; a gap splits the road */
#define RC_MAX_TH 12
#define RC_TASK_ROADS 300000
typedef struct {
    uint32_t r0, r1;
    int64_t *refs; size_t nrefs, refcap;
    road_t *out; size_t nout, ocap;
    uint64_t nxy_calls, nxy_hits;
} rc_work_t;
static void *rc_worker(void *arg)
{
    rc_work_t *wk = (rc_work_t *)arg;
    uint32_t i;
    int32_t xy[2];
    size_t w = 0;
    for (i = wk->r0; i < wk->r1; i++) {
        road_t r = g_roads[i];
        uint64_t k, start = w;
        for (k = 0; k < r.nref; k++) {
            int64_t id = g_rrefs[r.ref0 + k];
            wk->nxy_calls++;
            if (node_xy_q(id, xy)) {
                wk->nxy_hits++;
                if (w > start && wk->refs[w - 1] == id) continue;
                GROW(wk->refs, w, wk->refcap, 1u << 14);
                wk->refs[w++] = id;
            } else if (w > start) {
                if (w - start >= 2) {
                    GROW(wk->out, wk->nout, wk->ocap, 1u << 12);
                    wk->out[wk->nout] = r; wk->out[wk->nout].ref0 = start; wk->out[wk->nout].nref = (uint32_t)(w - start);
                    wk->nout++;
                    start = w;
                } else w = start;
            }
        }
        if (w - start >= 2) {
            GROW(wk->out, wk->nout, wk->ocap, 1u << 12);
            wk->out[wk->nout] = r; wk->out[wk->nout].ref0 = start; wk->out[wk->nout].nref = (uint32_t)(w - start);
            wk->nout++;
        } else w = start;
    }
    wk->nrefs = w;
    return NULL;
}
static void roads_clean(void)
{
    size_t nr = g_nroads, nout = 0;
    uint64_t w = 0;
    double t0 = now_s(), last_log = t0;
    int nthreads = mm_cpu_count(), lastp = -1, t;
    road_t *out = NULL;
    size_t cap = 0;
    uint32_t next = 0;
    char extra[128];
    if (nthreads > RC_MAX_TH) nthreads = RC_MAX_TH;
    if (nthreads < 1) nthreads = 1;
    mm_progress("roads_clean", 0, (uint64_t)nr, "start", &lastp);
    while (next < nr) {
        mm_thread_t th[RC_MAX_TH];
        int started[RC_MAX_TH];
        rc_work_t ws[RC_MAX_TH];
        int nt = 0;
        memset(ws, 0, sizeof ws);
        memset(th, 0, sizeof th);
        for (t = 0; t < nthreads && next < nr; t++) {
            ws[t].r0 = next;
            ws[t].r1 = nr - next > RC_TASK_ROADS ? next + RC_TASK_ROADS : (uint32_t)nr;
            next = ws[t].r1;
            started[t] = mm_thread_create(&th[t], rc_worker, &ws[t]) == 0;
            if (!started[t]) rc_worker(&ws[t]);
            nt++;
        }
        for (t = 0; t < nt; t++) if (started[t]) mm_thread_join(th[t]);
        for (t = 0; t < nt; t++) {
            size_t k;
            g_mc.node_xy_calls += ws[t].nxy_calls;
            g_mc.node_xy_hits += ws[t].nxy_hits;
            if (ws[t].nout) {
                out = (road_t *)xrealloc(out, (nout + ws[t].nout) * sizeof(road_t));
                for (k = 0; k < ws[t].nout; k++) {
                    road_t r = ws[t].out[k];
                    r.ref0 += w;
                    out[nout++] = r;
                }
            }
            if (ws[t].nrefs) memcpy(g_rrefs + w, ws[t].refs, ws[t].nrefs * 8);
            w += ws[t].nrefs;
            xfree(ws[t].out); xfree(ws[t].refs);
        }
        {
            double nt_now = now_s();
            snprintf(extra, sizeof extra, "roads %u/%zu, out %zu, refs %llu",
                     next, nr, nout, (unsigned long long)w);
            mm_progress("roads_clean", next, (uint64_t)nr, extra, &lastp);
            if (nt_now - last_log > 30) {
                mm_logf("graph: roads_clean %d%% - %s (%.0f s)", lastp, extra, nt_now - t0);
                last_log = nt_now;
            }
        }
    }
    (void)cap;
    snprintf(extra, sizeof extra, "roads %zu, kept refs %llu", nout, (unsigned long long)w);
    mm_progress("roads_clean", (uint64_t)nr, (uint64_t)nr, extra, &lastp);
    mm_progress_end();
    xfree(g_roads);
    g_roads = out;
    g_nroads = nout;
    g_nrrefs = w;
}

static void find_nodes(void)
{
    int64_t *all = NULL;
    int64_t *ext = NULL;
    size_t next = 0, extcap = 0, i, k, n;
    double tf = now_s(), last_log = tf;
    int lastp = -1;
    char extra[160];
    g_jid = NULL; g_njid = g_jidcap = 0;
    g_gid_hint = 0;
    /* ends of roads, barriers, the middle of closed roads (so no edge goes round to itself) */
    mm_progress("find_nodes ends", 0, (uint64_t)g_nroads, "start", &lastp);
    for (i = 0; i < g_nroads; i++) {
        road_t *r = &g_roads[i];
        GROW(ext, next + 3, extcap, 1u << 16);
        ext[next++] = g_rrefs[r->ref0];
        ext[next++] = g_rrefs[r->ref0 + r->nref - 1];
        if (r->nref > 2 && g_rrefs[r->ref0] == g_rrefs[r->ref0 + r->nref - 1])
            ext[next++] = g_rrefs[r->ref0 + r->nref / 2];
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "roads %zu/%zu, ends %zu", i, g_nroads, next);
            mm_progress("find_nodes ends", i, g_nroads, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("graph: find_nodes ends %d%% - %s (%.0f s)", lastp, extra, nt - tf); last_log = nt; }
        }
    }
    for (i = 0; i < g_nbarriers; i++) { GROW(ext, next, extcap, 1u << 16); ext[next++] = g_barriers[i]; }
    snprintf(extra, sizeof extra, "%zu ends from %zu roads and %zu barriers", next, g_nroads, g_nbarriers);
    mm_progress("find_nodes ends", (uint64_t)g_nroads, (uint64_t)g_nroads, extra, &lastp);
    mm_progress_end();
    mm_logf("graph: find_nodes ends built: %s (%.1f s)", extra, now_s() - tf);
    mm_logf("graph: find_nodes sorting %zu ends", next);
    printf("      find_nodes: sorting %zu ends...\n", next);
    sort_i64(ext, next);
    mm_logf("graph: find_nodes ends sorted in %.1f s", now_s() - tf);
    if (g_nrrefs > RID_RUN_CAP) {
        find_nodes_external(ext, next);
    } else {
        size_t alln = (size_t)g_nrrefs;
        all = (int64_t *)xmalloc(alln * 8 + 8);
        if (alln) memcpy(all, g_rrefs, alln * 8);
        mm_logf("graph: find_nodes sorting %llu refs", (unsigned long long)g_nrrefs);
        printf("      find_nodes: sorting %llu refs...\n", (unsigned long long)g_nrrefs);
        sort_i64(all, alln);
        mm_logf("graph: find_nodes refs sorted in %.1f s", now_s() - tf);
        /* Every retained graph node must occur in g_rrefs; road ends and
           barriers only select from that set. */
        g_jidcap = alln;
        g_jid = (int64_t *)xmalloc(alln * 8 + 8);
        for (i = 0, k = 0; i < alln;) {
            size_t j = i;
            int64_t id = all[i];
            while (j < alln && all[j] == id) j++;
            while (k < next && ext[k] < id) k++;
            if (j - i >= 2 || (k < next && ext[k] == id)) g_jid[g_njid++] = id;
            i = j;
        }
        xfree(all);
        if (g_njid < g_jidcap) {
            int64_t *compact = (int64_t *)xmalloc(g_njid * 8 + 8);
            if (g_njid) memcpy(compact, g_jid, g_njid * 8);
            xfree(g_jid); g_jid = compact; g_jidcap = g_njid;
        }
    }
    xfree(ext);
    n = g_njid;
    g_ngid = n;
    g_gidcap = n + 1024;
    g_gid_osm = (int64_t *)xmalloc(g_gidcap * 8);
    g_gxy = (int32_t *)xmalloc(g_gidcap * 8);
    {
        int lp2 = -1;
        double tc = now_s(), ll2 = tc;
        mm_progress("node coords", 0, (uint64_t)n, "start", &lp2);
        for (i = 0; i < n; i++) {
            g_gid_osm[i] = g_jid[i];
            node_xy(g_jid[i], g_gxy + 2 * i);
            if ((i & 0xFFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "%zu/%zu nodes", i, n);
                mm_progress("node coords", i, n, extra, &lp2);
                if (nt - ll2 > 30) { mm_logf("graph: find_nodes node coords %d%% (%zu/%zu nodes, %.0f s)", lp2, i, n, nt - tc); ll2 = nt; }
            }
        }
        snprintf(extra, sizeof extra, "%zu nodes", n);
        mm_progress("node coords", (uint64_t)n, (uint64_t)n, extra, &lp2);
        mm_progress_end();
        mm_logf("graph: find_nodes node coords done: %zu nodes in %.1f s", n, now_s() - tc);
    }
}

static uint32_t new_node(int32_t x, int32_t y)
{
    if (g_ngid >= g_gidcap) {
        g_gidcap *= 2;
        g_gid_osm = (int64_t *)xrealloc(g_gid_osm, g_gidcap * 8);
        g_gxy = (int32_t *)xrealloc(g_gxy, g_gidcap * 8);
    }
    g_gid_osm[g_ngid] = -1;
    g_gxy[2 * g_ngid] = x; g_gxy[2 * g_ngid + 1] = y;
    return (uint32_t)g_ngid++;
}

#define ME_SYN 0x80000000u
#define ME_MAX_TH 12
typedef struct {
    uint32_t r0, r1;
    gedge_t *e; size_t ne, ecap;
    int32_t *geo; uint64_t ngeo, geocap;
    int32_t *nn; uint32_t nnn, nncap;   /* barrier nodes made here, in order */
    uint64_t gid_calls, gid_hits, nxy_calls, nxy_hits;
} me_work_t;

static void me_add_edge(me_work_t *w, uint32_t a, uint32_t b, uint32_t road, const int32_t *xy, int n)
{
    gedge_t *e;
    double len = 0;
    int i;
    if (n < 2 || a == b) return;
    for (i = 1; i < n; i++) {
        double dx = xy[2 * i] - xy[2 * i - 2], dy = xy[2 * i + 1] - xy[2 * i - 1];
        len += sqrt(dx * dx + dy * dy) * m_per_mg(0.5 * (xy[2 * i + 1] + xy[2 * i - 1]));
    }
    GROW(w->e, w->ne, w->ecap, 1u << 12);
    GROW(w->geo, w->ngeo + (uint64_t)n * 2, w->geocap, 1u << 18);
    e = &w->e[w->ne++];
    memset(e, 0, sizeof(*e));
    e->a = a; e->b = b;
    e->geo = w->ngeo;
    e->npts = (uint32_t)n;
    e->road = road;
    e->len = (float)len;
    e->flags = g_roads[road].flags;
    memcpy(w->geo + w->ngeo, xy, (size_t)n * 8);
    w->ngeo += (uint64_t)n * 2;
}

static void *me_worker(void *arg)
{
    me_work_t *w = (me_work_t *)arg;
    int32_t *xy = NULL;
    size_t cap = 0;
    uint32_t i;
    g_gid_hint = 0;
    for (i = w->r0; i < w->r1; i++) {
        road_t *r = &g_roads[i];
        uint32_t k, ga;
        int n = 1;
        int64_t id0 = g_rrefs[r->ref0];
        GROW(xy, (size_t)r->nref * 2, cap, 4096);
        w->gid_calls++;
        ga = gid_of_c(id0, &w->gid_hits);
        w->nxy_calls++;
        if (node_xy_q(id0, xy)) w->nxy_hits++;
        for (k = 1; k < r->nref; k++) {
            int64_t id = g_rrefs[r->ref0 + k];
            uint32_t g;
            w->gid_calls++;
            g = gid_of_c(id, &w->gid_hits);
            w->nxy_calls++;
            if (node_xy_q(id, xy + 2 * n)) w->nxy_hits++;
            n++;
            if (g != SM_NONE) {
                me_add_edge(w, ga, g, i, xy, n);
                ga = g;
                if (is_barrier(id) && k + 1 < r->nref) {
                    if (w->nnn == w->nncap) {
                        w->nncap = w->nncap ? w->nncap * 2 : 64;
                        w->nn = (int32_t *)xrealloc(w->nn, (size_t)w->nncap * 8);
                    }
                    w->nn[2 * w->nnn] = xy[2 * n - 2];
                    w->nn[2 * w->nnn + 1] = xy[2 * n - 1];
                    ga = ME_SYN | w->nnn++;
                }
                xy[0] = xy[2 * n - 2]; xy[1] = xy[2 * n - 1];
                n = 1;
            }
        }
    }
    xfree(xy);
    return NULL;
}

static void make_edges(void)
{
    int nthreads = mm_cpu_count(), t, lastp = -1;
    mm_thread_t th[ME_MAX_TH];
    int started[ME_MAX_TH];
    me_work_t ws[ME_MAX_TH];
    char extra[128];
    if (nthreads > ME_MAX_TH) nthreads = ME_MAX_TH;
    if (nthreads < 1) nthreads = 1;
    if ((size_t)nthreads > g_nroads) nthreads = (int)g_nroads;
    if (nthreads < 1) nthreads = 1;
    mm_progress("make_edges", 0, (uint64_t)g_nroads, "start", &lastp);
    {
        uint32_t next = 0;
        while (next < g_nroads) {
            int nt = 0;
            memset(ws, 0, sizeof ws);
            memset(th, 0, sizeof th);
            for (t = 0; t < nthreads && next < g_nroads; t++) {
                ws[t].r0 = next;
                ws[t].r1 = g_nroads - next > 300000u ? next + 300000u : (uint32_t)g_nroads;
                next = ws[t].r1;
                started[t] = mm_thread_create(&th[t], me_worker, &ws[t]) == 0;
                if (!started[t]) me_worker(&ws[t]);
                nt++;
            }
            for (t = 0; t < nt; t++) if (started[t]) mm_thread_join(th[t]);
            for (t = 0; t < nt; t++) {
                uint32_t base = (uint32_t)g_ngid, j;
                size_t k;
                g_mc.gid_of_calls += ws[t].gid_calls;
                g_mc.gid_of_hits += ws[t].gid_hits;
                g_mc.node_xy_calls += ws[t].nxy_calls;
                g_mc.node_xy_hits += ws[t].nxy_hits;
                for (j = 0; j < ws[t].nnn; j++) new_node(ws[t].nn[2 * j], ws[t].nn[2 * j + 1]);
                if (ws[t].ne) {
                    GROW(g_e, g_ne + ws[t].ne, g_ecap, 1u << 16);
                    GROW(g_egeo, g_negeo + ws[t].ngeo, g_egeocap, 1u << 22);
                    for (k = 0; k < ws[t].ne; k++) {
                        gedge_t e = ws[t].e[k];
                        if (e.a & ME_SYN) e.a = base + (e.a & ~ME_SYN);
                        if (e.b & ME_SYN) e.b = base + (e.b & ~ME_SYN);
                        e.geo += g_negeo;
                        g_e[g_ne++] = e;
                    }
                    memcpy(g_egeo + g_negeo, ws[t].geo, (size_t)ws[t].ngeo * 4);
                    g_negeo += ws[t].ngeo;
                }
                xfree(ws[t].e); xfree(ws[t].geo); xfree(ws[t].nn);
            }
        }
    }
    snprintf(extra, sizeof extra, "roads %zu, edges %zu", g_nroads, g_ne);
    mm_progress("make_edges", (uint64_t)g_nroads, (uint64_t)g_nroads, extra, &lastp);
    mm_progress_end();
}

static void make_adjacency(void)
{
    size_t i;
    uint32_t *fill;
    g_adj0 = (uint32_t *)xcalloc(g_ngid + 1, 4);
    for (i = 0; i < g_ne; i++) { g_adj0[g_e[i].a + 1]++; g_adj0[g_e[i].b + 1]++; }
    for (i = 0; i < g_ngid; i++) g_adj0[i + 1] += g_adj0[i];
    g_adj = (uint32_t *)xmalloc((size_t)g_adj0[g_ngid] * 4 + 4);
    fill = (uint32_t *)xmalloc(g_ngid * 4 + 4);
    memcpy(fill, g_adj0, g_ngid * 4);
    for (i = 0; i < g_ne; i++) {
        g_adj[fill[g_e[i].a]++] = (uint32_t)i << 1;
        g_adj[fill[g_e[i].b]++] = (uint32_t)i << 1 | 1;
    }
    xfree(fill);
}

static uint32_t uf_find(uint32_t *p, uint32_t x)
{
    while (p[x] != x) { p[x] = p[p[x]]; x = p[x]; }
    return x;
}

static void mark_isolated(void)
{
    uint32_t *p = (uint32_t *)xmalloc(g_ngid * 4 + 4), *cnt;
    size_t i;
    uint32_t best = 0;
    for (i = 0; i < g_ngid; i++) p[i] = (uint32_t)i;
    for (i = 0; i < g_ne; i++) {
        uint32_t a = uf_find(p, g_e[i].a), b = uf_find(p, g_e[i].b);
        if (a != b) p[a] = b;
    }
    cnt = (uint32_t *)xcalloc(g_ngid + 1, 4);
    for (i = 0; i < g_ne; i++) cnt[uf_find(p, g_e[i].a)]++;
    for (i = 0; i < g_ngid; i++) if (cnt[i] > cnt[best]) best = (uint32_t)i;
    for (i = 0; i < g_ne; i++) {
        uint32_t c = uf_find(p, g_e[i].a);
        if (c != best && cnt[c] < ISOLATED_EDGES) { g_e[i].flags |= SEF_ISOLATED; g_cnt_isolated++; }
    }
    xfree(p);
    xfree(cnt);
}

static void make_restrictions(void)
{
    size_t i;
    g_gr = (grestr_t *)xmalloc(g_nrestr * sizeof(grestr_t) + 1);
    for (i = 0; i < g_nrestr; i++) {
        uint32_t v = gid_of(g_restr[i].via_node), k, from = SM_NONE, to = SM_NONE;
        if (v == SM_NONE) { g_cnt_restr_bad++; continue; }
        for (k = g_adj0[v]; k < g_adj0[v + 1]; k++) {
            uint32_t e = g_adj[k] >> 1;
            int64_t wid = g_roads[g_e[e].road].id;
            if (wid == g_restr[i].from_way && from == SM_NONE) from = e;
            if (wid == g_restr[i].to_way && to == SM_NONE) to = e;
        }
        if (from == SM_NONE || to == SM_NONE) { g_cnt_restr_bad++; continue; }
        g_gr[g_ngr].from = from; g_gr[g_ngr].via = v; g_gr[g_ngr].to = to;
        g_gr[g_ngr].only = (uint32_t)g_restr[i].only;
        g_ngr++;
    }
}

/* group restrictions by tile of the via node, keeping their original order;
 * writing a tile then only touches its own restrictions. Sized by the number
 * of restrictions and tiles, never by the number of nodes. */
static void build_restr_csr(void)
{
    size_t i;
    uint32_t *cur;
    if (g_restr_tile0) return;
    g_restr_tile0 = (uint32_t *)xcalloc(g_ntiles + 1, 4);
    for (i = 0; i < g_ngr; i++) g_restr_tile0[g_gtile[g_gr[i].via] + 1]++;
    for (i = 0; i < g_ntiles; i++) g_restr_tile0[i + 1] += g_restr_tile0[i];
    g_restr_by_tile = (uint32_t *)xmalloc(g_ngr * 4 + 4);
    cur = (uint32_t *)xmalloc((g_ntiles + 1) * 4);
    memcpy(cur, g_restr_tile0, (g_ntiles + 1) * 4);
    for (i = 0; i < g_ngr; i++) g_restr_by_tile[cur[g_gtile[g_gr[i].via]]++] = (uint32_t)i;
    xfree(cur);
    mm_logf("graph: restrictions grouped by tile (%zu restrictions, %zu tiles)", g_ngr, g_ntiles);
}

/* ------------------------------------------------------------ G0 squares */

static uint64_t *g_sortkey;
static int cmp_gid_tile(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    if (g_sortkey[x] != g_sortkey[y]) return g_sortkey[x] < g_sortkey[y] ? -1 : 1;
    return x < y ? -1 : x > y;
}

static void tile_add_edge(tile_t *t, uint32_t e)
{
    if (t->nedges && t->edges[t->nedges - 1] == e) return;
    GROW(t->edges, t->nedges, t->ecap, 16);
    t->edges[t->nedges++] = e;
}

static void make_tiles(void)
{
    size_t i;
    double t0 = now_s(), last_log = t0;
    int lastp = -1;
    char extra[128];
    g_sortkey = (uint64_t *)xmalloc(g_ngid * 8 + 8);
    g_tnodes = (uint32_t *)xmalloc(g_ngid * 4 + 4);
    for (i = 0; i < g_ngid; i++) { g_sortkey[i] = g0_key(g_gxy[2 * i], g_gxy[2 * i + 1]); g_tnodes[i] = (uint32_t)i; }
    mm_logf("graph: make_tiles sorting %zu nodes by square", g_ngid);
    printf("      make_tiles: sorting %zu nodes by square...\n", g_ngid);
    qsort(g_tnodes, g_ngid, 4, cmp_gid_tile);
    mm_logf("graph: make_tiles sort done in %.1f s", now_s() - t0);
    g_gtile = (uint32_t *)xmalloc(g_ngid * 4 + 4);
    g_glocal = (uint32_t *)xmalloc(g_ngid * 4 + 4);
    last_log = now_s();
    mm_progress("make_tiles nodes", 0, (uint64_t)g_ngid, "start", &lastp);
    for (i = 0; i < g_ngid;) {
        size_t j = i;
        uint64_t k = g_sortkey[g_tnodes[i]];
        tile_t *t;
        while (j < g_ngid && g_sortkey[g_tnodes[j]] == k) j++;
        g_tiles = (tile_t *)xrealloc(g_tiles, (g_ntiles + 1) * sizeof(tile_t));
        t = &g_tiles[g_ntiles];
        memset(t, 0, sizeof(*t));
        t->key = k;
        t->node0 = (uint32_t)i;
        t->nnodes = (uint32_t)(j - i);
        for (; i < j; i++) { g_gtile[g_tnodes[i]] = (uint32_t)g_ntiles; g_glocal[g_tnodes[i]] = (uint32_t)(i - t->node0); }
        g_ntiles++;
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "nodes %zu/%zu, squares %zu", i, g_ngid, g_ntiles);
            mm_progress("make_tiles nodes", i, g_ngid, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("graph: make_tiles nodes %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
    }
    snprintf(extra, sizeof extra, "nodes %zu, squares %zu", g_ngid, g_ntiles);
    mm_progress("make_tiles nodes", (uint64_t)g_ngid, (uint64_t)g_ngid, extra, &lastp);
    mm_progress_end();
    xfree(g_sortkey);
    g_sortkey = NULL;
    lastp = -1;
    last_log = now_s();
    mm_progress("make_tiles edges", 0, (uint64_t)g_ne, "start", &lastp);
    for (i = 0; i < g_ne; i++) {
        tile_t *ta = &g_tiles[g_gtile[g_e[i].a]], *tb = &g_tiles[g_gtile[g_e[i].b]];
        tile_add_edge(ta, (uint32_t)i);
        g_e[i].la = ta->nedges - 1;
        tile_add_edge(tb, (uint32_t)i);
        g_e[i].lb = tb->nedges - 1;
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "edges %zu/%zu", i, g_ne);
            mm_progress("make_tiles edges", i, g_ne, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("graph: make_tiles edges %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
    }
    snprintf(extra, sizeof extra, "edges %zu", g_ne);
    mm_progress("make_tiles edges", (uint64_t)g_ne, (uint64_t)g_ne, extra, &lastp);
    mm_progress_end();
    build_restr_csr();
}

/* ------------------------------------------------------------ G1 */

static int is_restr_via(uint32_t v)
{
    static uint8_t *mark;
    if (!mark) {
        size_t i;
        mark = (uint8_t *)xcalloc(g_ngid + 1, 1);
        for (i = 0; i < g_ngr; i++) mark[g_gr[i].via] = 1;
    }
    return mark[v];
}

static int is_main(const gedge_t *e) { return g_roads[e->road].main && !(e->flags & SEF_ISOLATED); }

static void make_g1(void)
{
    size_t v;
    long nchains = 0;
    double t0 = now_s(), last_log = t0;
    int lastp = -1;
    char extra[128];
    g_g1of = (uint32_t *)xmalloc(g_ngid * 4 + 4);
    mm_progress("make_g1 nodes", 0, (uint64_t)g_ngid, "start", &lastp);
    for (v = 0; v < g_ngid; v++) {
        uint32_t k, deg = 0, e1 = SM_NONE, e2 = SM_NONE;
        if ((v & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "nodes %zu/%zu, g1 junctions %zu", v, g_ngid, g_ng1);
            mm_progress("make_g1 nodes", v, g_ngid, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("graph: make_g1 nodes %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
        g_g1of[v] = SM_NONE;
        for (k = g_adj0[v]; k < g_adj0[v + 1]; k++) {
            uint32_t e = g_adj[k] >> 1;
            if (!is_main(&g_e[e])) continue;
            deg++;
            if (e1 == SM_NONE) e1 = e; else e2 = e;
        }
        if (!deg) continue;
        if (deg != 2 || is_restr_via((uint32_t)v) ||
            (g_e[e1].flags & (SEF_ONEWAY | SEF_ONEWAYREV)) != (g_e[e2].flags & (SEF_ONEWAY | SEF_ONEWAYREV)) ||
            g_roads[g_e[e1].road].rc != g_roads[g_e[e2].road].rc) {
            g_g1gid = (uint32_t *)xrealloc(g_g1gid, (g_ng1 + 1) * 4);
            g_g1of[v] = (uint32_t)g_ng1;
            g_g1gid[g_ng1++] = (uint32_t)v;
        }
    }
    snprintf(extra, sizeof extra, "nodes %zu, g1 junctions %zu", g_ngid, g_ng1);
    mm_progress("make_g1 nodes", (uint64_t)g_ngid, (uint64_t)g_ngid, extra, &lastp);
    mm_progress_end();
    mm_logf("graph: make_g1 junctions done: %zu junctions in %.1f s", g_ng1, now_s() - t0);
    /* the index of each G1 node inside its square (nodes of a square in ascending order);
     * squares are found through a hash keyed by square (a G1 key is never 0: depth >= 1) */
    {
        uint64_t *ctkey = NULL;
        uint32_t *ctn = NULL;
        size_t nct = 0, cap = 0, i2;
        g_g1local = (uint32_t *)xmalloc(g_ng1 * 4 + 4);
        for (i2 = 0; i2 < g_ng1; i2++) {
            uint32_t gid = g_g1gid[i2];
            uint64_t k = g1_key(g_gxy[2 * gid], g_gxy[2 * gid + 1]);
            size_t q;
            if ((nct + 1) * 2 > cap) {
                size_t nc = cap ? cap * 2 : 1024, j;
                uint64_t *nk = (uint64_t *)xcalloc(nc, 8);
                uint32_t *nn = (uint32_t *)xcalloc(nc, 4);
                for (j = 0; j < cap; j++) if (ctkey[j]) {
                    size_t s = (size_t)((ctkey[j] * 0x9E3779B97F4A7C15ULL) >> 33) & (nc - 1);
                    while (nk[s]) s = (s + 1) & (nc - 1);
                    nk[s] = ctkey[j]; nn[s] = ctn[j];
                }
                xfree(ctkey); xfree(ctn);
                ctkey = nk; ctn = nn; cap = nc;
            }
            q = (size_t)((k * 0x9E3779B97F4A7C15ULL) >> 33) & (cap - 1);
            while (ctkey[q] && ctkey[q] != k) q = (q + 1) & (cap - 1);
            if (!ctkey[q]) { ctkey[q] = k; ctn[q] = 0; nct++; }
            g_g1local[i2] = ctn[q]++;
        }
        xfree(ctkey); xfree(ctn);
    }
    /* chains between G1 nodes */
    lastp = -1;
    last_log = now_s();
    mm_progress("make_g1 chains", 0, (uint64_t)g_ng1, "start", &lastp);
    for (v = 0; v < g_ng1; v++) {
        uint32_t u = g_g1gid[v], k;
        if ((v & 0x3FFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "g1 junctions %zu/%zu, chains %ld", v, g_ng1, nchains);
            mm_progress("make_g1 chains", v, g_ng1, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("graph: make_g1 chains %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
        for (k = g_adj0[u]; k < g_adj0[u + 1]; k++) {
            uint32_t e = g_adj[k] >> 1, rev = g_adj[k] & 1, cur, steps = 0, last;
            size_t c0 = g_nchain;
            int fwd = 1, bwd = 1, cls = 99;
            float len = 0, tf = 0;
            if (!is_main(&g_e[e])) continue;
            cur = u;
            for (;;) {
                uint32_t nxt = rev ? g_e[e].a : g_e[e].b, kk, ne = SM_NONE, nrev = 0;
                GROW(g_chain, g_nchain, g_chaincap, 1u << 16);
                g_chain[g_nchain++] = e << 1 | rev;
                if (!dir_ok(&g_e[e], (int)rev)) fwd = 0;
                if (!dir_ok(&g_e[e], !rev)) bwd = 0;
                len += g_e[e].len;
                tf += edge_time(&g_e[e]);
                if (g_roads[g_e[e].road].rc < cls && g_roads[g_e[e].road].rc != RC_RAMP) cls = g_roads[g_e[e].road].rc;
                cur = nxt;
                if (g_g1of[cur] != SM_NONE || ++steps > 100000) break;
                for (kk = g_adj0[cur]; kk < g_adj0[cur + 1]; kk++) {
                    uint32_t e2 = g_adj[kk] >> 1;
                    if (e2 == e || !is_main(&g_e[e2])) continue;
                    ne = e2; nrev = g_adj[kk] & 1;
                    break;
                }
                if (ne == SM_NONE) break;
                e = ne; rev = nrev;
            }
            last = g_chain[g_nchain - 1] >> 1;
            /* once per chain: from the lower end (a loop: from its lower first edge) */
            if (g_g1of[cur] == SM_NONE || (!fwd && !bwd) ||
                u > cur || (u == cur && (g_chain[c0] >> 1) > last)) { g_nchain = c0; continue; }
            GROW(g_g1e, g_ng1e, g_g1ecap, 4096);
            {
                g1edge_t *ge = &g_g1e[g_ng1e++];
                size_t q;
                uint16_t extra = 0;
                ge->a = g_g1of[u]; ge->b = g_g1of[cur];
                ge->ch0 = (uint32_t)c0; ge->nch = (uint32_t)(g_nchain - c0);
                ge->len = len; ge->time = tf;
                ge->cls = (uint8_t)(cls == 99 ? RC_RAMP : cls);
                /* carry toll up to the main-road edge: if any piece of the chain is toll */
                for (q = c0; q < g_nchain; q++) {
                    int ei = g_chain[q] >> 1;
                    g_e[ei].flags |= SEF_MAIN;
                    if (g_e[ei].flags & SEF_TOLL) extra |= SEF_TOLL;
                }
                ge->flags = (uint16_t)((fwd && !bwd ? SEF_ONEWAY : 0) | (bwd && !fwd ? SEF_ONEWAYREV : 0) | SEF_MAIN | extra);
                nchains++;
            }
        }
    }
    snprintf(extra, sizeof extra, "g1 junctions %zu, chains %ld", g_ng1, nchains);
    mm_progress("make_g1 chains", (uint64_t)g_ng1, (uint64_t)g_ng1, extra, &lastp);
    mm_progress_end();
    printf("      main roads: %zu junctions, %ld chains\n", g_ng1, nchains);
}

void graph_build(void)
{
    double t0 = now_s(), tp = t0;
    mm_count_snap();
    mm_logf("graph: roads_clean start (roads %zu, refs %llu)", g_nroads, (unsigned long long)g_nrrefs);
    roads_clean();
    mm_count_log("graph: roads_clean", tp, NULL);
    mm_logf("graph: roads_clean done in %.1fs (roads %zu, refs %llu), temp live %.0f MB peak %.0f MB",
            now_s() - tp, g_nroads, (unsigned long long)g_nrrefs,
            tmp_files_current() / 1048576.0, tmp_files_peak() / 1048576.0); tp = now_s();
    search_prepare_roads();
    mm_count_log("graph: search_prepare_roads", tp, NULL);
    mm_logf("graph: search_prepare_roads done in %.1fs", now_s() - tp); tp = now_s();
    find_nodes();
    mm_count_log("graph: find_nodes", tp, NULL);
    mm_logf("graph: find_nodes done in %.1fs (nodes %zu), temp live %.0f MB peak %.0f MB",
            now_s() - tp, g_ngid, tmp_files_current() / 1048576.0, tmp_files_peak() / 1048576.0); tp = now_s();
    make_edges();
    mm_count_log("graph: make_edges", tp, NULL);
    mm_logf("graph: make_edges done in %.1fs (edges %zu), temp live %.0f MB peak %.0f MB",
            now_s() - tp, g_ne, tmp_files_current() / 1048576.0, tmp_files_peak() / 1048576.0); tp = now_s();
    /* All road coordinates are now in the graph geometry; search has already
     * resolved named roads against towns and boundaries. */
    nodes_free();
    roads_refs_free();
    mm_count_log("graph: node store freed", tp, NULL);
    mm_logf("graph: node store freed in %.1fs, temp live %.0f MB peak %.0f MB",
            now_s() - tp, tmp_files_current() / 1048576.0, tmp_files_peak() / 1048576.0); tp = now_s();
    make_adjacency();
    mm_count_log("graph: make_adjacency", tp, NULL);
    mm_logf("graph: make_adjacency done in %.1fs", now_s() - tp); tp = now_s();
    mark_isolated();
    mm_count_log("graph: mark_isolated", tp, NULL);
    mm_logf("graph: mark_isolated done in %.1fs", now_s() - tp); tp = now_s();
    make_restrictions();
    graph_restrictions_free();
    mm_count_log("graph: make_restrictions", tp, NULL);
    mm_logf("graph: make_restrictions done in %.1fs (%zu usable)", now_s() - tp, g_ngr); tp = now_s();
    make_tiles();
    mm_count_log("graph: make_tiles", tp, NULL);
    mm_logf("graph: make_tiles done in %.1fs (%zu squares), temp live %.0f MB peak %.0f MB",
            now_s() - tp, g_ntiles, tmp_files_current() / 1048576.0, tmp_files_peak() / 1048576.0); tp = now_s();
    make_g1();
    mm_count_log("graph: make_g1", tp, NULL);
    mm_logf("graph: make_g1 done in %.1fs, temp live %.0f MB peak %.0f MB",
            now_s() - tp, tmp_files_current() / 1048576.0, tmp_files_peak() / 1048576.0);
    printf("      graph: %.2f M nodes, %.2f M edges, %zu squares, %ld isolated edges, %zu turn restrictions (%ld not usable) [%.0f s]\n",
           g_ngid / 1e6, g_ne / 1e6, g_ntiles, g_cnt_isolated, g_ngr, g_cnt_restr_bad, now_s() - t0);

}

/* ------------------------------------------------------------ writing */

/* per-square string table: global string id -> local offset */
typedef struct { buf_t b; uint32_t *ids, *offs; size_t cap, n; } strtab_t;
static void st_reset(strtab_t *t)
{
    t->b.n = 0;
    buf_u8(&t->b, 0);
    if (t->cap) memset(t->ids, 0, t->cap * 4);
    t->n = 0;
}
static uint32_t st_add(strtab_t *t, uint32_t sid)
{
    size_t k;
    if (!sid) return 0;
    if ((t->n + 1) * 2 > t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 1024, i;
        uint32_t *ni = (uint32_t *)xcalloc(nc, 4), *no = (uint32_t *)xcalloc(nc, 4);
        for (i = 0; i < t->cap; i++) if (t->ids[i]) {
            size_t j = (t->ids[i] * 2654435761u) & (nc - 1);
            while (ni[j]) j = (j + 1) & (nc - 1);
            ni[j] = t->ids[i]; no[j] = t->offs[i];
        }
        xfree(t->ids); xfree(t->offs);
        t->ids = ni; t->offs = no; t->cap = nc;
    }
    k = (sid * 2654435761u) & (t->cap - 1);
    while (t->ids[k]) {
        if (t->ids[k] == sid) return t->offs[k];
        k = (k + 1) & (t->cap - 1);
    }
    t->ids[k] = sid;
    t->offs[k] = (uint32_t)t->b.n;
    t->n++;
    {
        const char *s = str_get(sid);
        buf_put(&t->b, s, strlen(s) + 1);
    }
    return t->offs[k];
}

/* neighbour slots */
typedef struct { uint64_t *k; size_t n, cap; } keylist_t;
static uint32_t kl_slot(keylist_t *l, uint64_t key)
{
    size_t i;
    for (i = 0; i < l->n; i++) if (l->k[i] == key) return (uint32_t)i;
    GROW(l->k, l->n, l->cap, 16);
    l->k[l->n] = key;
    return (uint32_t)l->n++;
}

static uint32_t g0_ref(keylist_t *nb, uint32_t gid)
{
    uint32_t slot = kl_slot(nb, g_tiles[g_gtile[gid]].key);
    if (slot > 255) die("a graph square has more than 255 neighbours");
    return SM_REF(slot, g_glocal[gid]);
}

static void put_geom(buf_t *g, const int32_t *xy, int n, int64_t x0, int64_t y0)
{
    int i;
    buf_zz(g, xy[0] - x0); buf_zz(g, xy[1] - y0);
    for (i = 1; i < n; i++) { buf_zz(g, (int64_t)xy[2 * i] - xy[2 * i - 2]); buf_zz(g, (int64_t)xy[2 * i + 1] - xy[2 * i - 1]); }
}

static void write_g0_tile(const tile_t *t, buf_t *out)
{
    static MM_TLS strtab_t st;
    static MM_TLS keylist_t nb;
    static MM_TLS buf_t geom;
    sm_graph_hdr_t h;
    sm_node_t *nodes;
    sm_edge_t *edges;
    uint32_t *adj, nadj = 0, i;
    sm_lanes_t *lanes = NULL;
    size_t nlanes = 0, lcap = 0;
    sm_restr_t *rs = NULL;
    size_t nrs = 0, rcap = 0;
    int64_t x0 = sm_x0(G0_DEPTH, SM_KEY_IX(t->key)), y0 = sm_x0(G0_DEPTH, SM_KEY_IY(t->key));
    st_reset(&st);
    nb.n = 0;
    kl_slot(&nb, t->key);
    geom.n = 0;
    nodes = (sm_node_t *)xcalloc(t->nnodes, sizeof(sm_node_t));
    edges = (sm_edge_t *)xcalloc(t->nedges ? t->nedges : 1, sizeof(sm_edge_t));
    adj = (uint32_t *)xmalloc((size_t)t->nedges * 2 * 4 + 4);
    for (i = 0; i < t->nedges; i++) {
        const gedge_t *e = &g_e[t->edges[i]];
        const road_t *r = &g_roads[e->road];
        sm_edge_t *o = &edges[i];
        o->a = g0_ref(&nb, e->a);
        o->b = g0_ref(&nb, e->b);
        o->geom = (uint32_t)geom.n;
        o->npts = (uint16_t)(e->npts > 65535 ? 65535 : e->npts);
        put_geom(&geom, g_egeo + e->geo, o->npts, x0, y0);
        o->cls = r->rc;
        o->maxspeed = r->maxspeed;
        o->flags = e->flags;
        o->len_m = e->len;
        o->name = st_add(&st, r->name);
        if (r->lanes_f || r->lanes_b) {
            GROW(lanes, nlanes, lcap, 16);
            lanes[nlanes].fwd = st_add(&st, r->lanes_f);
            lanes[nlanes].bwd = st_add(&st, r->lanes_b);
            o->lanes = (uint16_t)(++nlanes);
        }
    }
    for (i = 0; i < t->nnodes; i++) {
        uint32_t gid = g_tnodes[t->node0 + i], k;
        nodes[i].x = g_gxy[2 * gid];
        nodes[i].y = g_gxy[2 * gid + 1];
        nodes[i].adj0 = nadj;
        nodes[i].g1 = g_g1of[gid] == SM_NONE ? SM_NONE : g_g1local[g_g1of[gid]];
        for (k = g_adj0[gid]; k < g_adj0[gid + 1]; k++) {
            uint32_t e = g_adj[k] >> 1, isb = g_adj[k] & 1;
            uint32_t le = isb ? g_e[e].lb : g_e[e].la;
            adj[nadj++] = le << 1 | isb;
        }
    }
    /* turn restrictions through nodes of this square */
    {
        uint32_t ti = (uint32_t)(t - g_tiles), s;
        for (s = g_restr_tile0[ti]; s < g_restr_tile0[ti + 1]; s++) {
            const grestr_t *gr = &g_gr[g_restr_by_tile[s]];
            uint32_t v = gr->via;
            GROW(rs, nrs, rcap, 16);
            rs[nrs].from = g_e[gr->from].a == v ? g_e[gr->from].la : g_e[gr->from].lb;
            rs[nrs].via = g_glocal[v];
            rs[nrs].to = g_e[gr->to].a == v ? g_e[gr->to].la : g_e[gr->to].lb;
            rs[nrs].only = gr->only;
            nrs++;
        }
    }
    memset(&h, 0, sizeof(h));
    h.nnb = (uint32_t)nb.n; h.ng0 = 0; h.nnodes = t->nnodes; h.nadj = nadj; h.nedges = t->nedges;
    h.nrestr = (uint32_t)nrs; h.nlanes = (uint32_t)nlanes; h.geom_bytes = (uint32_t)geom.n; h.str_bytes = (uint32_t)st.b.n;
    out->n = 0;
    buf_put(out, &h, sizeof(h));
    buf_put(out, nb.k, nb.n * 8);
    buf_put(out, nodes, (size_t)t->nnodes * sizeof(sm_node_t));
    buf_put(out, adj, (size_t)nadj * 4);
    buf_put(out, edges, (size_t)t->nedges * sizeof(sm_edge_t));
    buf_put(out, rs, nrs * sizeof(sm_restr_t));
    buf_put(out, lanes, nlanes * sizeof(sm_lanes_t));
    buf_put(out, geom.p, geom.n);
    buf_put(out, st.b.p, st.b.n);
    xfree(nodes); xfree(edges); xfree(adj); xfree(lanes); xfree(rs);
}

static size_t g_tile_nreg;

static int32_t tile_cx(const tile_t *t) { return (int32_t)(sm_x0(G0_DEPTH, SM_KEY_IX(t->key)) + sm_side(G0_DEPTH) / 2); }
static int32_t tile_cy(const tile_t *t) { return (int32_t)(sm_x0(G0_DEPTH, SM_KEY_IY(t->key)) + sm_side(G0_DEPTH) / 2); }

/* group tiles by the region holding their centre, keeping tile order */
void graph_index_tiles_by_region(uint16_t (*region_of)(int32_t x, int32_t y), size_t nreg)
{
    size_t i;
    uint32_t *cur;
    if (g_tile_reg0 || !nreg) return;
    g_tile_nreg = nreg;
    g_tile_reg0 = (uint32_t *)xcalloc(nreg + 1, 4);
    for (i = 0; i < g_ntiles; i++) {
        uint16_t r = region_of(tile_cx(&g_tiles[i]), tile_cy(&g_tiles[i]));
        if (r != 0xFFFF && (size_t)r < nreg) g_tile_reg0[r + 1]++;
    }
    for (i = 0; i < nreg; i++) g_tile_reg0[i + 1] += g_tile_reg0[i];
    g_tile_by_reg = (uint32_t *)xmalloc(g_ntiles * 4 + 4);
    cur = (uint32_t *)xmalloc(nreg * 4);
    memcpy(cur, g_tile_reg0, nreg * 4);
    for (i = 0; i < g_ntiles; i++) {
        uint16_t r = region_of(tile_cx(&g_tiles[i]), tile_cy(&g_tiles[i]));
        if (r != 0xFFFF && (size_t)r < nreg) g_tile_by_reg[cur[r]++] = (uint32_t)i;
    }
    xfree(cur);
    mm_logf("graph: tiles grouped by region (%zu tiles, %zu regions)", g_ntiles, nreg);
}

void graph_write_g0_r(size_t region_idx, void (*put)(uint64_t key, const buf_t *b))
{
    buf_t b = { 0, 0, 0 };
    uint32_t s;
    if (!g_tile_reg0 || region_idx >= g_tile_nreg) die("graph tile region index not built");
    for (s = g_tile_reg0[region_idx]; s < g_tile_reg0[region_idx + 1]; s++) {
        const tile_t *t = &g_tiles[g_tile_by_reg[s]];
        write_g0_tile(t, &b);
        put(t->key, &b);
    }
    buf_free(&b);
}

/* ---- G1 squares */

typedef struct { uint64_t key; uint32_t *nodes; size_t nn, ncap; uint32_t *edges; size_t ne, ecap; } g1tile_t;

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

void graph_write_g1(void (*put)(uint64_t key, const buf_t *b))
{
    g1tile_t *tl = NULL;
    size_t ntl = 0, i;
    double t0 = now_s(), last_log = t0;
    int lastp = -1;
    char extra[128];
    uint32_t *g1tile = (uint32_t *)xmalloc(g_ng1 * 4 + 4), *g1local = (uint32_t *)xmalloc(g_ng1 * 4 + 4);
    buf_t out = { 0, 0, 0 }, geom = { 0, 0, 0 };
    keylist_t nb = { 0, 0, 0 }, g0 = { 0, 0, 0 };
    /* squares: by key, nodes ascending (G1 numbers ascend with gid);
     * square of a node through a hash keyed by square (a G1 key is never 0) */
    {
        uint64_t *hkey = NULL;
        uint32_t *hval = NULL;       /* tile index + 1 */
        size_t hcap = 0;
        mm_progress("g1 squares", 0, (uint64_t)g_ng1, "start", &lastp);
        for (i = 0; i < g_ng1; i++) {
            if ((i & 0xFFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "g1 nodes %zu/%zu, squares %zu", i, g_ng1, ntl);
                mm_progress("g1 squares", i, g_ng1, extra, &lastp);
                if (nt - last_log > 30) { mm_logf("[6/6] g1 squares %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
            }
            uint32_t gid = g_g1gid[i];
            uint64_t k = g1_key(g_gxy[2 * gid], g_gxy[2 * gid + 1]);
            size_t t, q;
            if ((ntl + 1) * 2 > hcap) {
                size_t nc = hcap ? hcap * 2 : 1024, j;
                uint64_t *nk = (uint64_t *)xcalloc(nc, 8);
                uint32_t *nv = (uint32_t *)xcalloc(nc, 4);
                for (j = 0; j < hcap; j++) if (hkey[j]) {
                    size_t s = (size_t)((hkey[j] * 0x9E3779B97F4A7C15ULL) >> 33) & (nc - 1);
                    while (nk[s]) s = (s + 1) & (nc - 1);
                    nk[s] = hkey[j]; nv[s] = hval[j];
                }
                xfree(hkey); xfree(hval);
                hkey = nk; hval = nv; hcap = nc;
            }
            q = (size_t)((k * 0x9E3779B97F4A7C15ULL) >> 33) & (hcap - 1);
            while (hkey[q] && hkey[q] != k) q = (q + 1) & (hcap - 1);
            if (!hkey[q]) {
                tl = (g1tile_t *)xrealloc(tl, (ntl + 1) * sizeof(g1tile_t));
                memset(&tl[ntl], 0, sizeof(g1tile_t));
                hkey[q] = k; hval[q] = (uint32_t)ntl + 1;
                tl[ntl++].key = k;
            }
            t = hval[q] - 1;
            GROW(tl[t].nodes, tl[t].nn, tl[t].ncap, 64);
            g1tile[i] = (uint32_t)t;
            g1local[i] = (uint32_t)tl[t].nn;
            tl[t].nodes[tl[t].nn++] = (uint32_t)i;
        }
        xfree(hkey); xfree(hval);
    }
    snprintf(extra, sizeof extra, "g1 nodes %zu, squares %zu", g_ng1, ntl);
    mm_progress("g1 squares", (uint64_t)g_ng1, (uint64_t)g_ng1, extra, &lastp);
    mm_progress_end();
    lastp = -1;
    last_log = now_s();
    mm_progress("g1 edges", 0, (uint64_t)g_ng1e, "start", &lastp);
    for (i = 0; i < g_ng1e; i++) {
        uint32_t ta = g1tile[g_g1e[i].a], tb = g1tile[g_g1e[i].b];
        GROW(tl[ta].edges, tl[ta].ne, tl[ta].ecap, 64);
        tl[ta].edges[tl[ta].ne++] = (uint32_t)i;
        if (tb != ta) {
            GROW(tl[tb].edges, tl[tb].ne, tl[tb].ecap, 64);
            tl[tb].edges[tl[tb].ne++] = (uint32_t)i;
        }
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "g1 edges %zu/%zu", i, g_ng1e);
            mm_progress("g1 edges", i, g_ng1e, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[6/6] g1 edges %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
    }
    snprintf(extra, sizeof extra, "g1 edges %zu", g_ng1e);
    mm_progress("g1 edges", (uint64_t)g_ng1e, (uint64_t)g_ng1e, extra, &lastp);
    mm_progress_end();
    lastp = -1;
    last_log = now_s();
    mm_progress("g1 write", 0, (uint64_t)ntl, "start", &lastp);
    for (i = 0; i < ntl; i++) {
        g1tile_t *t = &tl[i];
        if ((i & 0xFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "g1 squares %zu/%zu, nodes %zu, edges %zu", i, ntl, t->nn, t->ne);
            mm_progress("g1 write", i, ntl, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[6/6] g1 write %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
        sm_graph_hdr_t h;
        sm_node_t *nodes = (sm_node_t *)xcalloc(t->nn, sizeof(sm_node_t));
        sm_edge_t *edges = (sm_edge_t *)xcalloc(t->ne ? t->ne : 1, sizeof(sm_edge_t));
        uint32_t *adj = (uint32_t *)xmalloc(t->ne * 2 * 4 + 4), nadj = 0, n, k;
        uint32_t *adj0 = (uint32_t *)xcalloc(t->nn + 1, 4), *adjcur;
        qsort(t->edges, t->ne, 4, cmp_u32);
        nb.n = 0; g0.n = 0; geom.n = 0;
        kl_slot(&nb, t->key);
        /* the G0 squares of the nodes first: node references need slots < 256 */
        for (n = 0; n < t->nn; n++) {
            uint32_t gid = g_g1gid[t->nodes[n]];
            kl_slot(&g0, g_tiles[g_gtile[gid]].key);
        }
        for (k = 0; k < t->ne; k++) {
            g1edge_t *ge = &g_g1e[t->edges[k]];
            sm_edge_t *o = &edges[k];
            size_t q;
            uint32_t sa = kl_slot(&nb, tl[g1tile[ge->a]].key), sb = kl_slot(&nb, tl[g1tile[ge->b]].key);
            if (sa > 255 || sb > 255) die("a G1 square has more than 255 neighbours");
            o->a = SM_REF(sa, g1local[ge->a]);
            o->b = SM_REF(sb, g1local[ge->b]);
            o->geom = (uint32_t)geom.n;
            o->npts = (uint16_t)(ge->nch > 65535 ? 65535 : ge->nch);
            for (q = 0; q < o->npts; q++) {
                uint32_t ce = g_chain[ge->ch0 + q] >> 1, rv = g_chain[ge->ch0 + q] & 1;
                buf_varint(&geom, kl_slot(&g0, g_tiles[g_gtile[g_e[ce].a]].key));
                buf_varint(&geom, (uint64_t)g_e[ce].la << 1 | rv);
            }
            o->cls = ge->cls;
            o->flags = ge->flags;
            o->len_m = ge->len;
            o->name = (uint32_t)(ge->time * 10.0f + 0.5f);
        }
        /* node adjacency inside the square, built in one pass over the edges:
         * filling in ascending edge order gives every node its entries in the
         * same order as scanning them per node (a self-loop counts twice) */
        for (k = 0; k < t->ne; k++) {
            g1edge_t *ge = &g_g1e[t->edges[k]];
            if (g1tile[ge->a] == i) adj0[g1local[ge->a] + 1]++;
            if (g1tile[ge->b] == i) adj0[g1local[ge->b] + 1]++;
        }
        for (n = 0; n < t->nn; n++) adj0[n + 1] += adj0[n];
        adjcur = (uint32_t *)xmalloc((t->nn + 1) * 4);
        memcpy(adjcur, adj0, (t->nn + 1) * 4);
        for (k = 0; k < t->ne; k++) {
            g1edge_t *ge = &g_g1e[t->edges[k]];
            if (g1tile[ge->a] == i) adj[adjcur[g1local[ge->a]]++] = k << 1;
            if (g1tile[ge->b] == i) adj[adjcur[g1local[ge->b]]++] = k << 1 | 1;
        }
        xfree(adjcur);
        nadj = adj0[t->nn];
        for (n = 0; n < t->nn; n++) {
            uint32_t g1 = t->nodes[n], gid = g_g1gid[g1];
            nodes[n].x = g_gxy[2 * gid];
            nodes[n].y = g_gxy[2 * gid + 1];
            nodes[n].adj0 = adj0[n];
            nodes[n].g1 = SM_REF(kl_slot(&g0, g_tiles[g_gtile[gid]].key), g_glocal[gid]);
        }
        xfree(adj0);
        memset(&h, 0, sizeof(h));
        h.nnb = (uint32_t)nb.n; h.ng0 = (uint32_t)g0.n; h.nnodes = (uint32_t)t->nn; h.nadj = nadj;
        h.nedges = (uint32_t)t->ne; h.geom_bytes = (uint32_t)geom.n; h.str_bytes = 1;
        out.n = 0;
        buf_put(&out, &h, sizeof(h));
        buf_put(&out, nb.k, nb.n * 8);
        buf_put(&out, g0.k, g0.n * 8);
        buf_put(&out, nodes, t->nn * sizeof(sm_node_t));
        buf_put(&out, adj, (size_t)nadj * 4);
        buf_put(&out, edges, t->ne * sizeof(sm_edge_t));
        buf_put(&out, geom.p, geom.n);
        buf_u8(&out, 0);
        put(t->key, &out);
        xfree(nodes); xfree(edges); xfree(adj);
        xfree(t->nodes); xfree(t->edges);
    }
    snprintf(extra, sizeof extra, "g1 squares %zu", ntl);
    mm_progress("g1 write", (uint64_t)ntl, (uint64_t)ntl, extra, &lastp);
    mm_progress_end();
    mm_logf("[6/6] graph_write_g1 done: %zu squares in %.1f s", ntl, now_s() - t0);
    xfree(tl); xfree(g1tile); xfree(g1local);
    buf_free(&out); buf_free(&geom);
    xfree(nb.k); xfree(g0.k);
}

/* Border portals: every G1 node inside core_bb. Two maps built from
 * overlapping extracts (a buffer around the bbox) carry the same OSM nodes
 * with the same coordinates, so the navigator links the portals of one map
 * to the portals of another and routes across the border. */
void graph_write_portals(buf_t *out, const int32_t *core_bb)
{
    uint32_t n = 0;
    size_t i;
    int32_t x0 = core_bb[0], y0 = core_bb[1], x1 = core_bb[2], y1 = core_bb[3];
    buf_put(out, &n, 4);
    for (i = 0; i < g_ng1; i++) {
        uint32_t gid = g_g1gid[i];
        int32_t x = g_gxy[2 * gid], y = g_gxy[2 * gid + 1];
        sm_portal_t p;
        if (x < x0 || x > x1 || y < y0 || y > y1) continue;
        memset(&p, 0, sizeof(p));
        p.x = x; p.y = y;
        p.key = g1_key(x, y);
        p.idx = g_g1local[i];
        p.osm_id = g_gid_osm[gid];
        buf_put(out, &p, sizeof(p));
        n++;
    }
    memcpy(out->p, &n, 4);
}

/* raw bytes per place, for splitting the map into regions */
void graph_estimate(void (*add)(int32_t x, int32_t y, double bytes))
{
    size_t i;
    int lastp = -1;
    double t0 = now_s(), last_log = t0;
    char extra[128];
    mm_progress("estimate edges", 0, (uint64_t)g_ne, "start", &lastp);
    for (i = 0; i < g_ne; i++) {
        add(g_gxy[2 * g_e[i].a], g_gxy[2 * g_e[i].a + 1], 2.0 * (28 + 3.0 * g_e[i].npts));
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "edges %zu/%zu", i, g_ne);
            mm_progress("estimate edges", i, g_ne, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[4/6] graph estimate edges %d%% (%zu/%zu, %.0f s)", lastp, i, g_ne, nt - t0); last_log = nt; }
        }
    }
    snprintf(extra, sizeof extra, "edges %zu", g_ne);
    mm_progress("estimate edges", (uint64_t)g_ne, (uint64_t)g_ne, extra, &lastp);
    mm_progress_end();
    lastp = -1;
    last_log = now_s();
    mm_progress("estimate nodes", 0, (uint64_t)g_ngid, "start", &lastp);
    for (i = 0; i < g_ngid; i++) {
        add(g_gxy[2 * i], g_gxy[2 * i + 1], 24);
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "nodes %zu/%zu", i, g_ngid);
            mm_progress("estimate nodes", i, g_ngid, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[4/6] graph estimate nodes %d%% (%zu/%zu, %.0f s)", lastp, i, g_ngid, nt - t0); last_log = nt; }
        }
    }
    snprintf(extra, sizeof extra, "nodes %zu", g_ngid);
    mm_progress("estimate nodes", (uint64_t)g_ngid, (uint64_t)g_ngid, extra, &lastp);
    mm_progress_end();
    mm_logf("[4/6] graph estimate done: %zu edges, %zu nodes in %.1f s", g_ne, g_ngid, now_s() - t0);
}
