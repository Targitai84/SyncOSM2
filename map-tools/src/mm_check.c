/*
 * mapmaker --check: reads a map folder back. Every block of every file is
 * read, inflated and checked against its crc; cells are decoded to the last
 * byte; graph references must point at squares and nodes that exist, G1
 * chains at G0 edges that exist; streets, towns, POIs and cameras must fit
 * their blocks. Prints the size of each part.
 */
#include "mm.h"
#include <stdarg.h>
#include "../../src/navnorm.h"

typedef struct {
    char        path[700];
    FILE       *f;
    sm_header_t h;
    sm_dirent_t *dir;
} rfile_t;

typedef struct {
    double kind_c[16], kind_u[16];
    long kind_n[16];
    long cells, cell_objs, cell_pts;
    long nodes, edges, g1nodes, g1edges, chain, crestr, lanes;
    long towns, streets, houses, pois, cams, portals;
    long idx_tokens, idx_postings, idx_entities;
} chk_cnt_t;
static MM_TLS chk_cnt_t g_cc;
static chk_cnt_t g_acc;
static mm_mutex_t g_chk_mu;
static int g_chk_mu_ok, g_acc_err;
/* Keep the first 20 diagnostics in both the console and the log. The
 * validation workers share the counter and may report concurrently. */
static void check_bad(const char *fmt, ...)
{
    if (g_chk_mu_ok) mm_mutex_lock(&g_chk_mu);
    if (g_acc_err < 20) {
        char msg[3072];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        printf("      ERROR: %s\n", msg);
        mm_logf("check: ERROR: %s", msg);
    }
    g_acc_err++;
    if (g_chk_mu_ok) mm_mutex_unlock(&g_chk_mu);
}
#define BAD(...) check_bad(__VA_ARGS__)

static int rf_open(rfile_t *r, const char *path, int ftype)
{
    memset(r, 0, sizeof(*r));
    snprintf(r->path, sizeof(r->path), "%s", path);
    r->f = fopen(path, "rb");
    if (!r->f) { BAD("cannot open %s", path); return -1; }
    if (fread(&r->h, sizeof(r->h), 1, r->f) != 1 || r->h.magic != SM_MAGIC || r->h.version != SM_VERSION ||
        (int)r->h.ftype != ftype) { BAD("%s: not a SyncOSM 2.0 file of the right kind", path); fclose(r->f); return -1; }
    r->dir = (sm_dirent_t *)xmalloc((size_t)r->h.nblocks * sizeof(sm_dirent_t) + 1);
    if (xfseek64(r->f, r->h.dir_off, SEEK_SET) != 0 ||
        fread(r->dir, sizeof(sm_dirent_t), r->h.nblocks, r->f) != r->h.nblocks) {
        BAD("%s: directory unreadable", path);
        fclose(r->f); r->f = NULL;
        xfree(r->dir); r->dir = NULL;
        return -1;
    }
    return 0;
}

static void rf_close(rfile_t *r) { if (r->f) fclose(r->f); xfree(r->dir); r->f = NULL; r->dir = NULL; }

/* the block uncompressed (caller frees), NULL on error */
static uint8_t *rf_block(rfile_t *r, const sm_dirent_t *d)
{
    uint8_t *c = (uint8_t *)xmalloc(d->csize + 1), *u;
    xfseek64(r->f, d->off, SEEK_SET);
    if (fread(c, 1, d->csize, r->f) != d->csize) { BAD("%s: block cut off", r->path); xfree(c); return NULL; }
    if (d->method == 0) u = c;
    else {
        u = (uint8_t *)xmalloc(d->usize + 1);
        if (mm_inflate(c, d->csize, u, d->usize) != 0) { BAD("%s: block %u/%llx does not inflate", r->path, d->kind, (unsigned long long)d->key); xfree(c); xfree(u); return NULL; }
        xfree(c);
    }
    if (mm_crc32(u, d->usize) != d->crc) { BAD("%s: block %u/%llx crc mismatch", r->path, d->kind, (unsigned long long)d->key); xfree(u); return NULL; }
    if (d->kind < 16) { g_cc.kind_c[d->kind] += d->csize; g_cc.kind_u[d->kind] += d->usize; g_cc.kind_n[d->kind]++; }
    return u;
}

/* ------------------------------------------------------------ decoding */

typedef struct { const uint8_t *p, *e; int bad; } rd_t;
static uint64_t rd_varint(rd_t *r)
{
    uint64_t v = 0;
    int s = 0;
    while (r->p < r->e) {
        uint8_t c = *r->p++;
        v |= (uint64_t)(c & 0x7F) << s;
        if (!(c & 0x80)) return v;
        s += 7;
        if (s > 63) break;
    }
    r->bad = 1;
    return 0;
}
static int64_t rd_zz(rd_t *r) { uint64_t v = rd_varint(r); return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }


static void check_cell(const uint8_t *b, size_t n, uint64_t key)
{
    rd_t r = { b, b + n, 0 };
    uint64_t nl = rd_varint(&r), no, i;
    int d = SM_KEY_DEPTH(key);
    int64_t x0 = sm_x0(d, SM_KEY_IX(key)), y0 = sm_x0(d, SM_KEY_IY(key)), s = sm_side(d);
    for (i = 0; i < nl && !r.bad; i++) { uint64_t l = rd_varint(&r); if (l > (uint64_t)(r.e - r.p)) r.bad = 1; else r.p += l; }
    no = rd_varint(&r);
    for (i = 0; i < no && !r.bad; i++) {
        int cls, fl;
        uint64_t nr = 1, k;
        if (r.p + 2 > r.e) { r.bad = 1; break; }
        cls = *r.p++; fl = *r.p++;
        if (cls <= SC_NONE || cls >= SC_COUNT) { BAD("cell %llx: bad class %d", (unsigned long long)key, cls); return; }
        if (fl & SOF_LABEL) { if (rd_varint(&r) >= nl) { BAD("cell %llx: label out of range", (unsigned long long)key); return; } }
        if (fl & SOF_RINGS) nr = rd_varint(&r);
        for (k = 0; k < nr && !r.bad; k++) {
            uint64_t np = rd_varint(&r), j;
            int64_t x = x0 + rd_zz(&r), y = y0 + rd_zz(&r);
            for (j = 1; j < np && !r.bad; j++) { x += rd_zz(&r); y += rd_zz(&r); }
            if (x < x0 - s || x > x0 + 2 * s || y < y0 - s || y > y0 + 2 * s) { BAD("cell %llx: point far outside the cell", (unsigned long long)key); return; }
            g_cc.cell_pts += (long)np;
        }
        g_cc.cell_objs++;
    }
    if (r.bad || r.p != r.e) BAD("cell %llx: bad encoding", (unsigned long long)key);
    g_cc.cells++;
}

/* G0 squares: key -> node / edge counts, for checking references */
typedef struct { uint64_t key; uint32_t nnodes, nedges; } gsq_t;
static gsq_t *g_g0;
static size_t g_ng0, g_g0cap;
static int cmp_gsq(const void *a, const void *b)
{
    uint64_t x = ((const gsq_t *)a)->key, y = ((const gsq_t *)b)->key;
    return x < y ? -1 : x > y;
}
static const gsq_t *g0_find(uint64_t key)
{
    size_t lo = 0, hi = g_ng0;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (g_g0[m].key < key) lo = m + 1; else hi = m; }
    return lo < g_ng0 && g_g0[lo].key == key ? &g_g0[lo] : NULL;
}

static uint32_t *g_g1n_c;            /* G1 squares: node counts, for the G0 -> G1 links */
static uint64_t *g_g1k_c;
static size_t g_ng1_c;

/* layout of a graph block; returns 0 if the sizes fit */
typedef struct {
    sm_graph_hdr_t h;
    const uint64_t *nb, *g0;
    const sm_node_t *nodes;
    const uint32_t *adj;
    const sm_edge_t *edges;
    const sm_restr_t *restr;
    const sm_lanes_t *lanes;
    const uint8_t *geom;
    const char *str;
} graph_t;

static int graph_parse(const uint8_t *b, size_t n, graph_t *g)
{
    size_t need;
    const uint8_t *p = b;
    if (n < sizeof(sm_graph_hdr_t)) return -1;
    memcpy(&g->h, b, sizeof(g->h));
    need = sizeof(g->h) + (size_t)g->h.nnb * 8 + (size_t)g->h.ng0 * 8 + (size_t)g->h.nnodes * sizeof(sm_node_t) +
           (size_t)g->h.nadj * 4 + (size_t)g->h.nedges * sizeof(sm_edge_t) + (size_t)g->h.nrestr * sizeof(sm_restr_t) +
           (size_t)g->h.nlanes * sizeof(sm_lanes_t) + g->h.geom_bytes + g->h.str_bytes;
    if (need != n) return -1;
    p += sizeof(g->h);
    g->nb = (const uint64_t *)p; p += (size_t)g->h.nnb * 8;
    g->g0 = (const uint64_t *)p; p += (size_t)g->h.ng0 * 8;
    g->nodes = (const sm_node_t *)p; p += (size_t)g->h.nnodes * sizeof(sm_node_t);
    g->adj = (const uint32_t *)p; p += (size_t)g->h.nadj * 4;
    g->edges = (const sm_edge_t *)p; p += (size_t)g->h.nedges * sizeof(sm_edge_t);
    g->restr = (const sm_restr_t *)p; p += (size_t)g->h.nrestr * sizeof(sm_restr_t);
    g->lanes = (const sm_lanes_t *)p; p += (size_t)g->h.nlanes * sizeof(sm_lanes_t);
    g->geom = p; p += g->h.geom_bytes;
    g->str = (const char *)p;
    return 0;
}

static void check_g0(const uint8_t *b, size_t n, uint64_t key)
{
    graph_t g;
    uint32_t i;
    if (graph_parse(b, n, &g) != 0) { BAD("G0 %llx: sizes do not fit", (unsigned long long)key); return; }
    if (!g.h.nnb || g.nb[0] != key) BAD("G0 %llx: first neighbour is not itself", (unsigned long long)key);
    for (i = 0; i < g.h.nnodes; i++) {
        uint32_t end = i + 1 < g.h.nnodes ? g.nodes[i + 1].adj0 : g.h.nadj, k;
        if (g.nodes[i].adj0 > end || end > g.h.nadj) { BAD("G0 %llx: adjacency out of order", (unsigned long long)key); return; }
        for (k = g.nodes[i].adj0; k < end; k++) {
            const sm_edge_t *e = &g.edges[g.adj[k] >> 1];
            uint32_t ref = (g.adj[k] & 1) ? e->b : e->a;
            if ((g.adj[k] >> 1) >= g.h.nedges || SM_REF_SLOT(ref) != 0 || SM_REF_IDX(ref) != i)
                { BAD("G0 %llx: node %u: adjacency does not match the edge", (unsigned long long)key, i); return; }
        }
    }
    for (i = 0; i < g.h.nnodes; i++) if (g.nodes[i].g1 != SM_NONE) {
        uint64_t k1 = SM_KEY(0, 10, sm_index(10, g.nodes[i].x), sm_index(10, g.nodes[i].y));
        size_t q;
        int ok = 0;
        for (q = 0; q < g_ng1_c; q++) if (g_g1k_c[q] == k1) { ok = g.nodes[i].g1 < g_g1n_c[q]; break; }
        if (!ok) { BAD("G0 %llx: node %u: its main-road node is missing", (unsigned long long)key, i); return; }
    }
    for (i = 0; i < g.h.nedges; i++) {
        const sm_edge_t *e = &g.edges[i];
        uint32_t refs[2], k;
        rd_t r;
        refs[0] = e->a; refs[1] = e->b;
        for (k = 0; k < 2; k++) {
            const gsq_t *t;
            if (SM_REF_SLOT(refs[k]) >= g.h.nnb) { BAD("G0 %llx: edge %u: bad slot", (unsigned long long)key, i); return; }
            t = g0_find(g.nb[SM_REF_SLOT(refs[k])]);
            if (!t || SM_REF_IDX(refs[k]) >= t->nnodes) { BAD("G0 %llx: edge %u points at a missing node", (unsigned long long)key, i); return; }
        }
        if (e->name >= g.h.str_bytes || (e->lanes && e->lanes > g.h.nlanes)) { BAD("G0 %llx: edge %u: name/lanes out of range", (unsigned long long)key, i); return; }
        r.p = g.geom + e->geom; r.e = g.geom + g.h.geom_bytes; r.bad = e->geom >= g.h.geom_bytes && e->npts;
        for (k = 0; k < e->npts && !r.bad; k++) { rd_zz(&r); rd_zz(&r); }
        if (r.bad) { BAD("G0 %llx: edge %u: geometry cut off", (unsigned long long)key, i); return; }
        if (e->cls >= RC_COUNT) BAD("G0 %llx: edge %u: bad class", (unsigned long long)key, i);
    }
    for (i = 0; i < g.h.nrestr; i++)
        if (g.restr[i].from >= g.h.nedges || g.restr[i].to >= g.h.nedges || g.restr[i].via >= g.h.nnodes)
            { BAD("G0 %llx: restriction out of range", (unsigned long long)key); return; }
    g_cc.nodes += g.h.nnodes; g_cc.edges += g.h.nedges; g_cc.crestr += g.h.nrestr; g_cc.lanes += g.h.nlanes;
}

static void check_g1(const uint8_t *b, size_t n, uint64_t key, const uint32_t *g1n, const uint64_t *g1k, size_t ng1)
{
    graph_t g;
    uint32_t i;
    if (graph_parse(b, n, &g) != 0) { BAD("G1 %llx: sizes do not fit", (unsigned long long)key); return; }
    for (i = 0; i < g.h.nnodes; i++) {
        uint32_t r = g.nodes[i].g1;
        const gsq_t *t;
        if (SM_REF_SLOT(r) >= g.h.ng0 || !(t = g0_find(g.g0[SM_REF_SLOT(r)])) || SM_REF_IDX(r) >= t->nnodes)
            { BAD("G1 %llx: node %u: its G0 node is missing", (unsigned long long)key, i); return; }
    }
    for (i = 0; i < g.h.nedges; i++) {
        const sm_edge_t *e = &g.edges[i];
        rd_t r;
        uint32_t k, refs[2];
        refs[0] = e->a; refs[1] = e->b;
        for (k = 0; k < 2; k++) {
            size_t q;
            int found = 0;
            if (SM_REF_SLOT(refs[k]) >= g.h.nnb) { BAD("G1 %llx: bad slot", (unsigned long long)key); return; }
            for (q = 0; q < ng1; q++) if (g1k[q] == g.nb[SM_REF_SLOT(refs[k])]) { found = SM_REF_IDX(refs[k]) < g1n[q]; break; }
            if (!found) { BAD("G1 %llx: edge %u points at a missing node", (unsigned long long)key, i); return; }
        }
        r.p = g.geom + e->geom; r.e = g.geom + g.h.geom_bytes; r.bad = 0;
        for (k = 0; k < e->npts && !r.bad; k++) {
            uint64_t slot = rd_varint(&r), le = rd_varint(&r);
            const gsq_t *t;
            if (r.bad || slot >= g.h.ng0 || !(t = g0_find(g.g0[slot])) || (le >> 1) >= t->nedges) { BAD("G1 %llx: chain points at a missing G0 edge", (unsigned long long)key); return; }
        }
        g_cc.chain += e->npts;
    }
    g_cc.g1nodes += g.h.nnodes; g_cc.g1edges += g.h.nedges;
}


/* ------------------------------------------------------------ name index */

typedef struct { long tokens, postings; uint32_t max_sid, max_ent; int have_sid, have_ent; } idx_chk_t;

static const char *chk_pool_str(const char *pool, uint32_t bytes, uint32_t off)
{
    if (off >= bytes || !memchr(pool + off, 0, bytes - off)) return NULL;
    return pool + off;
}

static void check_sidx_block(const uint8_t *b, size_t n, uint64_t key, idx_chk_t *ic)
{
    sm_sidx_hdr_t h;
    const sm_stok_t *st;
    const uint32_t *ids;
    const char *pool, *prev = NULL;
    size_t tail, strings, expected = 0;
    uint32_t t, sum = 0;
    if (n < sizeof(h)) { BAD("name index: short token block"); return; }
    memcpy(&h, b, sizeof(h));
    if (h.ntok == 0 || h.ntok > (n - sizeof(h)) / sizeof(sm_stok_t)) { BAD("name index: bad token count"); return; }
    st = (const sm_stok_t *)(b + sizeof(h));
    tail = sizeof(h) + (size_t)h.ntok * sizeof(sm_stok_t);
    if (h.nids > (n - tail) / sizeof(uint32_t)) { BAD("name index: bad id count"); return; }
    ids = (const uint32_t *)(b + tail);
    tail += (size_t)h.nids * sizeof(uint32_t);
    if (h.str_bytes > n - tail) { BAD("name index: string pool out of range"); return; }
    pool = (const char *)(b + tail);
    strings = h.str_bytes;
    if (key > 0xFFFFFFFFu) { BAD("name index: bad bucket key"); return; }
    for (t = 0; t < h.ntok; t++) {
        const char *tok;
        uint32_t j, prev_id = 0;
        uint32_t bucket;
        if (st[t].token != expected || st[t].token >= strings) { BAD("name index: token offsets not packed"); break; }
        tok = chk_pool_str(pool, h.str_bytes, st[t].token);
        if (!tok) { BAD("name index: unterminated token"); break; }
        if (strlen(tok) < 3 || nav_is_stopword(tok)) { BAD("name index: short or stop word in the index"); break; }
        bucket = nav_token_bucket(tok);
        if (!bucket || bucket != (uint32_t)key) { BAD("name index: token %s in the wrong bucket", tok); break; }
        if (prev && strcmp(prev, tok) >= 0) { BAD("name index: tokens not sorted"); break; }
        if (st[t].nids == 0 || st[t].id0 > h.nids || st[t].nids > h.nids - st[t].id0) {
            BAD("name index: token %s has bad id range", tok); break;
        }
        if (sum > h.nids - st[t].nids) { BAD("name index: id ranges overlap the header"); break; }
        sum += st[t].nids;
        for (j = 0; j < st[t].nids; j++) {
            uint32_t id = ids[st[t].id0 + j];
            if (j && id <= prev_id) { BAD("name index: ids of token %s are not sorted", tok); break; }
            prev_id = id;
            if (!ic->have_sid || id > ic->max_sid) { ic->max_sid = id; ic->have_sid = 1; }
        }
        if (j != st[t].nids) break;
        ic->tokens++;
        ic->postings += st[t].nids;
        expected += strlen(tok) + 1;
        prev = tok;
    }
    if (sum != h.nids) BAD("name index: id ranges do not add up");
    if (expected > strings) BAD("name index: token strings overrun the pool");
}

static uint32_t check_sent_block(const uint8_t *b, size_t n, uint64_t page,
                                 int32_t bbox[4], uint32_t ntowns, idx_chk_t *ic)
{
    sm_sent_hdr_t h;
    const sm_sent_t *rec;
    const char *pool;
    size_t tail;
    uint32_t q;
    if (n < sizeof(h)) { BAD("name index: short entity block"); return 0; }
    memcpy(&h, b, sizeof(h));
    if (h.n > (n - sizeof(h)) / sizeof(sm_sent_t)) { BAD("name index: entity count too large"); return 0; }
    tail = sizeof(h) + (size_t)h.n * sizeof(sm_sent_t);
    if (h.str_bytes > n - tail) { BAD("name index: entity strings out of range"); return 0; }
    rec = (const sm_sent_t *)(b + sizeof(h));
    pool = (const char *)(b + tail);
    for (q = 0; q < h.n; q++) {
        const sm_sent_t *r = &rec[q];
        const char *name = chk_pool_str(pool, h.str_bytes, r->name);
        const char *norm = chk_pool_str(pool, h.str_bytes, r->norm);
        if (!name || !name[0]) { BAD("name index: page %llu record %u has no name", (unsigned long long)page, q); break; }
        if (!norm) { BAD("name index: page %llu record %u has no search key", (unsigned long long)page, q); break; }
        if (r->x < bbox[0] || r->x > bbox[2] || r->y < bbox[1] || r->y > bbox[3]) {
            BAD("name index: page %llu record %u outside the map", (unsigned long long)page, q); break;
        }
        if (r->kind == 0) {
            if (r->town >= ntowns) { BAD("name index: page %llu record %u town out of range", (unsigned long long)page, q); break; }
            if (r->cls != SC_NONE) { BAD("name index: page %llu record %u street has a class", (unsigned long long)page, q); break; }
        } else if (r->kind == 1) {
            if (r->town != SM_NONE) { BAD("name index: page %llu record %u POI has a town", (unsigned long long)page, q); break; }
            if (r->cls < SC_FIRST_POI || r->cls > SC_POI_CARWASH) { BAD("name index: page %llu record %u bad POI class", (unsigned long long)page, q); break; }
        } else {
            BAD("name index: page %llu record %u has bad kind", (unsigned long long)page, q); break;
        }
        {
            uint64_t id64 = page * (uint64_t)SM_SENT_PER_PAGE + q;
            if (id64 > 0xFFFFFFFFu) { BAD("name index: page %llu record %u entity id overflow", (unsigned long long)page, q); break; }
            if (!ic->have_ent || (uint32_t)id64 > ic->max_ent) { ic->max_ent = (uint32_t)id64; ic->have_ent = 1; }
        }
    }
    return h.n;
}

/* ------------------------------------------------------------ the map */

static void check_flush_tls(void)
{
    int i;
    if (g_chk_mu_ok) mm_mutex_lock(&g_chk_mu);
    for (i = 0; i < 16; i++) {
        g_acc.kind_c[i] += g_cc.kind_c[i];
        g_acc.kind_u[i] += g_cc.kind_u[i];
        g_acc.kind_n[i] += g_cc.kind_n[i];
    }
    g_acc.cells += g_cc.cells; g_acc.cell_objs += g_cc.cell_objs; g_acc.cell_pts += g_cc.cell_pts;
    g_acc.nodes += g_cc.nodes; g_acc.edges += g_cc.edges;
    g_acc.g1nodes += g_cc.g1nodes; g_acc.g1edges += g_cc.g1edges;
    g_acc.chain += g_cc.chain; g_acc.crestr += g_cc.crestr; g_acc.lanes += g_cc.lanes;
    g_acc.towns += g_cc.towns; g_acc.streets += g_cc.streets; g_acc.houses += g_cc.houses;
    g_acc.pois += g_cc.pois; g_acc.cams += g_cc.cams; g_acc.portals += g_cc.portals;
    g_acc.idx_tokens += g_cc.idx_tokens; g_acc.idx_postings += g_cc.idx_postings;
    g_acc.idx_entities += g_cc.idx_entities;
    memset(&g_cc, 0, sizeof g_cc);
    if (g_chk_mu_ok) mm_mutex_unlock(&g_chk_mu);
}

typedef struct {
    const char *dir;
    const sm_region_t *reg;
    uint32_t nreg;
    uint32_t next;
    mm_mutex_t qmu;
} chk_p2_t;

static void *check_p2_worker(void *arg)
{
    chk_p2_t *w = (chk_p2_t *)arg;
    for (;;) {
        uint32_t k;
        rfile_t rf;
        char path[700];
        uint32_t i;
        mm_mutex_lock(&w->qmu);
        k = w->next++;
        mm_mutex_unlock(&w->qmu);
        if (k >= w->nreg) break;
        snprintf(path, sizeof(path), "%s/%s", w->dir, w->reg[k].file);
        if (rf_open(&rf, path, SMF_REGION) != 0) { check_flush_tls(); continue; }
        for (i = 0; i < rf.h.nblocks; i++) {
            const sm_dirent_t *d = &rf.dir[i];
            uint8_t *b = rf_block(&rf, d);
            if (!b) continue;
            if (i && (rf.dir[i - 1].kind > d->kind || (rf.dir[i - 1].kind == d->kind && rf.dir[i - 1].key >= d->key))) BAD("%s: directory not sorted", w->reg[k].file);
            if (d->kind == SMB_CELL) {
                int band = SM_KEY_BAND(d->key);
                if (band >= SM_NBANDS || k_sm_bands[band].in_index || SM_KEY_DEPTH(d->key) != k_sm_bands[band].depth) BAD("%s: cell of a wrong band", w->reg[k].file);
                check_cell(b, d->usize, d->key);
            } else if (d->kind == SMB_G0) check_g0(b, d->usize, d->key);
            else if (d->kind == SMB_STREETS) {
                uint32_t ns, nh;
                memcpy(&ns, b, 4); memcpy(&nh, b + 4, 4);
                if (8 + (size_t)ns * sizeof(sm_street_t) + (size_t)nh * sizeof(sm_house_t) > d->usize) BAD("%s: streets block too small", w->reg[k].file);
                else {
                    const sm_street_t *st = (const sm_street_t *)(b + 8);
                    uint32_t q;
                    for (q = 0; q < ns; q++) if (st[q].house0 + st[q].nhouse > nh) { BAD("%s: street houses out of range", w->reg[k].file); break; }
                }
                g_cc.streets += ns; g_cc.houses += nh;
            } else if (d->kind == SMB_POI) {
                uint32_t np;
                memcpy(&np, b, 4);
                if (4 + (size_t)np * sizeof(sm_poi_t) > d->usize) BAD("%s: POI block too small", w->reg[k].file);
                g_cc.pois += np;
            } else if (d->kind == SMB_CAMS) {
                uint32_t nc;
                memcpy(&nc, b, 4);
                if (4 + (size_t)nc * sizeof(sm_cam_t) != d->usize) BAD("%s: camera block size", w->reg[k].file);
                g_cc.cams += nc;
            }
            xfree(b);
        }
        rf_close(&rf);
        check_flush_tls();
    }
    return NULL;
}

int map_check(const char *dir)
{
    rfile_t ix, rf;
    char path[700];
    uint32_t i, k;
    const sm_info_t *info;
    const sm_region_t *reg;
    uint8_t *infob;
    double total = 0;
    uint32_t *g1n = NULL;
    uint64_t *g1k = NULL;
    size_t ng1 = 0;
    idx_chk_t ic = { 0 };
    uint32_t sent_pages = 0, sent_total = 0, last_sent_n = 0;
    int have_sidx = 0;
    static const char *names[] = { "", "info", "cells", "graph G0", "graph G1", "towns", "streets", "POIs", "cameras", "portals", "name index", "index names" };
    int lp = -1;
    double tchk = now_s(), last_log = tchk;
    char extra[160];
    mm_mutex_init(&g_chk_mu); g_chk_mu_ok = 1;
    memset(&g_acc, 0, sizeof g_acc); memset(&g_cc, 0, sizeof g_cc); g_acc_err = 0;
    snprintf(path, sizeof(path), "%s/index.smi", dir);
    if (rf_open(&ix, path, SMF_INDEX) != 0) return -1;
    total += (double)ix.h.dir_off + ix.h.nblocks * sizeof(sm_dirent_t);
    for (i = 0; i < ix.h.nblocks && ix.dir[i].kind != SMB_INFO; i++) {}
    if (i == ix.h.nblocks || !(infob = rf_block(&ix, &ix.dir[i])) || ix.dir[i].usize < sizeof(sm_info_t)) { BAD("no map info"); rf_close(&ix); return -1; }
    info = (const sm_info_t *)infob;
    reg = (const sm_region_t *)(infob + sizeof(sm_info_t));
    if (ix.dir[i].usize != sizeof(sm_info_t) + info->nregions * sizeof(sm_region_t)) BAD("region list size");
    printf("      map \"%s\", %u region(s), %u towns\n", info->name, info->nregions, info->ntowns);

    /* pass 1: the G0 squares of every region (counts for the references) */
    if (info->nregions) mm_progress("check G0", 0, info->nregions, "start", &lp);
    for (k = 0; k < info->nregions; k++) {
        snprintf(path, sizeof(path), "%s/%s", dir, reg[k].file);
        if (rf_open(&rf, path, SMF_REGION) != 0) continue;
        if (rf.h.key != reg[k].key) BAD("%s: wrong region key", reg[k].file);
        for (i = 0; i < rf.h.nblocks; i++) {
            if (rf.dir[i].kind == SMB_G0) {
                uint8_t *b = rf_block(&rf, &rf.dir[i]);
                sm_graph_hdr_t h;
                if (!b) continue;
                memcpy(&h, b, sizeof(h));
                GROW(g_g0, g_ng0, g_g0cap, 1024);
                g_g0[g_ng0].key = rf.dir[i].key; g_g0[g_ng0].nnodes = h.nnodes; g_g0[g_ng0].nedges = h.nedges;
                g_ng0++;
                xfree(b);
            }
        }
        rf_close(&rf);
        if (info->nregions) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "region %u/%u %s", k + 1, info->nregions, reg[k].file);
            mm_progress("check G0", k + 1, info->nregions, extra, &lp);
            if (nt - last_log > 30) { mm_logf("check: G0 pass %d%% (%u/%u regions, %.0f s)", lp, k + 1, info->nregions, nt - tchk); last_log = nt; }
        }
    }
    if (info->nregions) {
        snprintf(extra, sizeof extra, "regions %u", info->nregions);
        mm_progress("check G0", info->nregions, info->nregions, extra, &lp);
        mm_progress_end();
    }
    mm_logf("check: G0 pass done in %.1f s (%zu squares)", now_s() - tchk, g_ng0);
    qsort(g_g0, g_ng0, sizeof(gsq_t), cmp_gsq);
    for (i = 0; i < ix.h.nblocks; i++) if (ix.dir[i].kind == SMB_G1) {
        uint8_t *b = rf_block(&ix, &ix.dir[i]);
        sm_graph_hdr_t h;
        if (!b) continue;
        memcpy(&h, b, sizeof(h));
        g1n = (uint32_t *)xrealloc(g1n, (ng1 + 1) * 4);
        g1k = (uint64_t *)xrealloc(g1k, (ng1 + 1) * 8);
        g1n[ng1] = h.nnodes; g1k[ng1] = ix.dir[i].key; ng1++;
        xfree(b);
    }
    /* SMB_PORTALS: a node inside the map (kept data) during the index pass? */
    g_g1n_c = g1n; g_g1k_c = g1k; g_ng1_c = ng1;
    memset(&g_cc, 0, sizeof g_cc);

    /* pass 2: everything (in parallel over regions) */
    lp = -1;
    tchk = now_s(); last_log = tchk;
    if (info->nregions) mm_progress("check blocks", 0, info->nregions, "start", &lp);
    {
        int nt = mm_cpu_count(), t, nstarted = 0;
        mm_thread_t th[32];
        chk_p2_t w;
        if (nt > 16) nt = 16;
        if (nt < 1) nt = 1;
        if ((uint32_t)nt > info->nregions) nt = (int)info->nregions;
        w.dir = dir; w.reg = reg; w.nreg = info->nregions; w.next = 0;
        mm_mutex_init(&w.qmu);
        if (nt <= 1) {
            check_p2_worker(&w);
            check_flush_tls();
        } else {
            for (t = 0; t < nt; t++) {
                th[t] = 0;
                if (mm_thread_create(&th[t], check_p2_worker, &w) == 0) nstarted = t + 1;
                else break;
            }
            for (t = 0; t < nstarted; t++) mm_thread_join(th[t]);
            if (!nstarted) { check_p2_worker(&w); check_flush_tls(); }
        }
        mm_mutex_destroy(&w.qmu);
    }
    if (info->nregions) {
        snprintf(extra, sizeof extra, "regions %u", info->nregions);
        mm_progress("check blocks", info->nregions, info->nregions, extra, &lp);
        mm_progress_end();
    }
    mm_logf("check: blocks pass done in %.1f s", now_s() - tchk);
    /* the index: overview cells, towns, G1 */
    lp = -1;
    tchk = now_s(); last_log = tchk;
    if (ix.h.nblocks) mm_progress("check index", 0, ix.h.nblocks, "start", &lp);
    for (i = 0; i < ix.h.nblocks; i++) {
        const sm_dirent_t *d = &ix.dir[i];
        uint8_t *b;
        if (i && (i & 0xFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "blocks %u/%u", i, ix.h.nblocks);
            mm_progress("check index", i, ix.h.nblocks, extra, &lp);
            if (nt - last_log > 30) { mm_logf("check: index %d%% (%u/%u blocks, %.0f s)", lp, i, ix.h.nblocks, nt - tchk); last_log = nt; }
        }
        if (d->kind == SMB_INFO) continue;
        b = rf_block(&ix, d);
        if (!b) continue;
        if (d->kind == SMB_CELL) {
            int band = SM_KEY_BAND(d->key);
            if (band >= SM_NBANDS || !k_sm_bands[band].in_index) BAD("index: cell of a region band");
            check_cell(b, d->usize, d->key);
        } else if (d->kind == SMB_G1) check_g1(b, d->usize, d->key, g1n, g1k, ng1);
        else if (d->kind == SMB_TOWNS) {
            uint32_t nt, q;
            memcpy(&nt, b, 4);
            if (4 + (size_t)nt * sizeof(sm_town_t) > d->usize) BAD("towns block too small");
            else {
                const sm_town_t *t = (const sm_town_t *)(b + 4);
                for (q = 0; q < nt; q++) if (t[q].nstreets && t[q].region >= info->nregions) { BAD("town %u: region out of range", q); break; }
            }
            g_cc.towns = nt;
        } else if (d->kind == SMB_SIDX) {
            have_sidx = 1;
            check_sidx_block(b, d->usize, d->key, &ic);
        } else if (d->kind == SMB_SENT) {
            if (d->key != sent_pages) BAD("name index: expected entity page %u, got %llu", sent_pages, (unsigned long long)d->key);
            if (sent_pages && last_sent_n != SM_SENT_PER_PAGE) BAD("name index: page %lu is not full", (unsigned long)sent_pages - 1);
            last_sent_n = check_sent_block(b, d->usize, d->key, ix.h.bbox, info->ntowns, &ic);
            sent_pages++;
            sent_total += last_sent_n;
        } else if (d->kind == SMB_PORTALS) {
            uint32_t np, q;
            if (d->usize < 4) BAD("portals block too small");
            else {
                memcpy(&np, b, 4);
                if (4 + (size_t)np * sizeof(sm_portal_t) != d->usize) BAD("portals block size");
                else {
                    const sm_portal_t *p = (const sm_portal_t *)(b + 4);
                    for (q = 0; q < np; q++) {
                        size_t gi;
                        int found = 0;
                        if (SM_KEY_DEPTH(p[q].key) != info->g1_depth || SM_KEY_BAND(p[q].key) != 0) {
                            BAD("portal %u: bad square key", q); break;
                        }
                        for (gi = 0; gi < ng1; gi++) if (g1k[gi] == p[q].key) {
                            if (p[q].idx >= g1n[gi]) { BAD("portal %u: node index out of range", q); }
                            found = 1; break;
                        }
                        if (!found) { BAD("portal %u: G1 square not found", q); break; }
                        if (p[q].x < ix.h.bbox[0] || p[q].x > ix.h.bbox[2] ||
                            p[q].y < ix.h.bbox[1] || p[q].y > ix.h.bbox[3]) {
                            BAD("portal %u: outside the map bbox", q); break;
                        }
                    }
                }
                g_cc.portals += np;
            }
        }
        xfree(b);
    }
    if (ix.h.nblocks) {
        snprintf(extra, sizeof extra, "blocks %u", ix.h.nblocks);
        mm_progress("check index", ix.h.nblocks, ix.h.nblocks, extra, &lp);
        mm_progress_end();
    }
    if (have_sidx && !sent_total) BAD("name index: tokens without entity records");
    else if (have_sidx && ic.have_sid && ic.max_sid >= sent_total) BAD("name index: entity id out of range");
    if (sent_total && (!ic.have_ent || ic.max_ent + 1 != sent_total)) BAD("name index: entity pages are not contiguous");
    g_cc.idx_tokens += ic.tokens;
    g_cc.idx_postings += ic.postings;
    g_cc.idx_entities += sent_total;
    mm_logf("check: index pass done in %.1f s", now_s() - tchk);
    rf_close(&ix);
    check_flush_tls();
    for (i = 1; i <= SMB_SENT; i++)
        printf("      %-9s %7ld blocks %8.1f MB (%7.1f MB uncompressed)\n", names[i], g_acc.kind_n[i], g_acc.kind_c[i] / 1048576.0, g_acc.kind_u[i] / 1048576.0);
    printf("      cells: %ld, %ld objects, %.1f M points\n", g_acc.cells, g_acc.cell_objs, g_acc.cell_pts / 1e6);
    printf("      graph: %ld nodes, %ld edges (%ld turn restrictions, %ld lane records); main roads: %ld nodes, %ld edges, %ld chain items\n",
           g_acc.nodes, g_acc.edges, g_acc.crestr, g_acc.lanes, g_acc.g1nodes, g_acc.g1edges, g_acc.chain);
    printf("      search: %ld towns, %ld streets, %ld houses; %ld POIs, %ld cameras; %ld portals\n", g_acc.towns, g_acc.streets, g_acc.houses, g_acc.pois, g_acc.cams, g_acc.portals);
    printf("      name index: %ld buckets, %ld tokens, %ld postings, %ld entities\n", g_acc.kind_n[SMB_SIDX], g_acc.idx_tokens, g_acc.idx_postings, g_acc.idx_entities);
    printf("%s: %d error(s)\n", g_acc_err ? "CHECK FAILED" : "check ok", g_acc_err);
    mm_logf("check: %s: %d error(s)%s", g_acc_err ? "FAILED" : "ok", g_acc_err,
            g_acc_err > 20 ? " (first 20 reported)" : "");
    xfree(infob); xfree(g_g0); g_g0 = NULL; g_ng0 = g_g0cap = 0; xfree(g1n); xfree(g1k);
    g_g1n_c = NULL; g_g1k_c = NULL; g_ng1_c = 0;
    mm_mutex_destroy(&g_chk_mu); g_chk_mu_ok = 0;
    (void)total;
    return g_acc_err ? -1 : 0;
}
