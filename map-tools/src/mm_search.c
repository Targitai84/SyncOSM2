/*
 * mapmaker: towns, streets and house numbers for the search; POIs and speed
 * cameras per region.
 *
 * Explicit locality tags win; settlement boundaries are used when they are
 * available, with the nearest town as the final fallback. A street name
 * appears once per town. House numbers join the street of the
 * same name in their town; a house with only addr:place joins a "street"
 * named after the place. A number on a building and on a node inside it
 * (the same number within ~100 m) is kept once.
 */
#include "mm.h"
#include "../../src/navnorm.h"

typedef struct { uint32_t town, key, name; int32_t x, y; uint32_t *houses; uint32_t nh, hcap; } street_t;   /* key: main name */
static street_t *g_st;
static size_t g_nst, g_stcap;
static uint32_t *g_sth;              /* hash (town, name) -> street + 1 */
static size_t g_sthcap;
static uint32_t *g_town_nst;         /* per place: its streets (indexes into g_st) */
static uint32_t **g_town_st;
static uint32_t *g_town_stcap;
static long g_cnt_house_dupes, g_cnt_house_lost;

typedef struct { uint64_t hash; char *key; uint32_t head; } town_name_slot_t;
typedef struct { uint32_t town, next; } town_name_link_t;
static town_name_slot_t *g_name_slot;
static size_t g_name_cap;
static town_name_link_t *g_name_link;
static size_t g_name_nlink, g_name_linkcap;
static int g_name_ready;

/* y-strip index of one ring: each edge is put in the y bins it covers, so a
 * point test only looks at the edges of its own strip */
typedef struct {
    int32_t y0, y1;
    uint32_t nbins;
    uint32_t *off;
    uint32_t *edges;
} ring_idx_t;
typedef struct {
    uint32_t town;
    int32_t *xy;
    int *rlen;
    uint8_t *inner;
    int nrings;
    int32_t bb[4];
    double area;
    ring_idx_t *ridx;
} town_bound_t;
typedef struct { uint64_t key; uint32_t bound; } bound_cell_t;
static town_bound_t *g_bound;
static size_t g_nbound, g_boundcap;
static MM_TLS town_bound_t *t_bound;
static MM_TLS size_t t_nbound, t_boundcap;
static MM_TLS int t_bound_active;
static bound_cell_t *g_bound_cell;
static size_t g_nbound_cell, g_bound_cellcap;
static int g_bound_indexed;
static unsigned long g_assigned_tag, g_assigned_boundary, g_assigned_near, g_unassigned;

/* ------------------------------------------------------------ towns near a point */

#define TG_DEPTH 11
static uint64_t *g_tg_key;           /* grid square of each town (non-district) */
static uint32_t *g_tg_idx;           /* towns sorted by grid key */
static size_t    g_ntg;

static int cmp_tg(const void *a, const void *b)
{
    uint32_t ia = *(const uint32_t *)a, ib = *(const uint32_t *)b;
    uint64_t x = g_tg_key[ia], y = g_tg_key[ib];
    if (x != y) return x < y ? -1 : 1;
    return ia < ib ? -1 : ia > ib;      /* stable across C libraries */
}

static void towns_index(void)
{
    size_t i;
    g_tg_key = (uint64_t *)xmalloc(g_nplaces * 8 + 8);
    g_tg_idx = (uint32_t *)xmalloc(g_nplaces * 4 + 4);
    for (i = 0; i < g_nplaces; i++) {
        g_tg_key[i] = SM_KEY(0, TG_DEPTH, sm_index(TG_DEPTH, g_places[i].x), sm_index(TG_DEPTH, g_places[i].y));
        if (!g_places[i].district) g_tg_idx[g_ntg++] = (uint32_t)i;
    }
    qsort(g_tg_idx, g_ntg, 4, cmp_tg);
}

static uint64_t town_name_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h ? h : 1;
}

static void town_name_add(uint32_t town, const char *name)
{
    char key[512];
    uint64_t h;
    size_t k;
    uint32_t q;
    if (!name || !*name) return;
    nav_normalize(name, key, sizeof(key));
    if (!*key) return;
    h = town_name_hash(key);
    k = (size_t)h & (g_name_cap - 1);
    while (g_name_slot[k].hash &&
           (g_name_slot[k].hash != h || strcmp(g_name_slot[k].key, key)))
        k = (k + 1) & (g_name_cap - 1);
    if (!g_name_slot[k].hash) {
        g_name_slot[k].hash = h;
        g_name_slot[k].key = xstrdup(key);
    } else {
        for (q = g_name_slot[k].head; q; q = g_name_link[q - 1].next)
            if (g_name_link[q - 1].town == town) return;
    }
    GROW(g_name_link, g_name_nlink, g_name_linkcap, 4096);
    g_name_link[g_name_nlink].town = town;
    g_name_link[g_name_nlink].next = g_name_slot[k].head;
    g_name_slot[k].head = (uint32_t)++g_name_nlink;
}

static void town_name_index_build(void)
{
    size_t i, cap = 16;
    if (g_name_ready) return;
    while (cap < g_nplaces * 4 + 1) cap *= 2;
    g_name_slot = (town_name_slot_t *)xcalloc(cap, sizeof(*g_name_slot));
    g_name_cap = cap;
    for (i = 0; i < g_nplaces; i++) if (!g_places[i].district) {
        const char *s = str_get(g_places[i].name);
        while (s) {
            const char *e = strchr(s, SM_NAME_SEP);
            size_t n = e ? (size_t)(e - s) : strlen(s);
            char part[512];
            if (n >= sizeof(part)) n = sizeof(part) - 1;
            memcpy(part, s, n); part[n] = 0;
            town_name_add((uint32_t)i, part);
            s = e ? e + 1 : NULL;
        }
    }
    g_name_ready = 1;
}

static double town_name_score(uint32_t town, int32_t x, int32_t y)
{
    static const double radius[4] = { 1500, 3000, 7000, 15000 };
    const place_t *p = &g_places[town];
    double dx = (double)p->x - x, dy = (double)p->y - y;
    return sqrt(dx * dx + dy * dy) * m_per_mg(y) / radius[p->size];
}

static uint32_t town_named(const char *name, int32_t x, int32_t y, double *score)
{
    char key[512];
    uint64_t h;
    size_t k;
    uint32_t q, best = SM_NONE;
    double bs = 1e100;
    if (!name || !*name) return SM_NONE;
    town_name_index_build();
    nav_normalize(name, key, sizeof(key));
    if (!*key) return SM_NONE;
    h = town_name_hash(key);
    k = (size_t)h & (g_name_cap - 1);
    while (g_name_slot[k].hash &&
           (g_name_slot[k].hash != h || strcmp(g_name_slot[k].key, key)))
        k = (k + 1) & (g_name_cap - 1);
    if (!g_name_slot[k].hash) return SM_NONE;
    for (q = g_name_slot[k].head; q; q = g_name_link[q - 1].next) {
        uint32_t t = g_name_link[q - 1].town;
        double s = town_name_score(t, x, y);
        if (s < bs) { bs = s; best = t; }
    }
    if (score) *score = bs;
    return best;
}

static uint32_t town_from_value(const char *value, int32_t x, int32_t y)
{
    char part[1024];
    uint32_t best = SM_NONE;
    int best_size = 4;
    double best_score = 1e100;
    size_t n, i, start = 0;
    if (!value || !*value) return SM_NONE;
    n = strlen(value);
    if (n >= sizeof(part)) n = sizeof(part) - 1;
    memcpy(part, value, n); part[n] = 0;
    if (!strchr(part, ';') && !strchr(part, ',')) return town_named(part, x, y, NULL);
    for (i = 0; i <= n; i++) if (part[i] == ';' || part[i] == ',' || part[i] == 0) {
        char *a = part + start, *b = part + i;
        uint32_t t;
        double s;
        int size;
        while (*a == ' ' || *a == '\t') a++;
        while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
        { char save = *b; *b = 0; t = town_named(a, x, y, &s); *b = save; }
        if (t != SM_NONE) {
            size = g_places[t].size;
            if (size < best_size || (size == best_size && s < best_score)) {
                best = t; best_size = size; best_score = s;
            }
        }
        if (!part[i]) break;
        part[i] = 0;
        start = i + 1;
    }
    return best;
}

static uint32_t town_from_tags(uint32_t is_in_city, uint32_t addr_city, uint32_t is_in,
                              int32_t x, int32_t y)
{
    uint32_t t;
    if (is_in_city && (t = town_from_value(str_get(is_in_city), x, y)) != SM_NONE) return t;
    if (addr_city && (t = town_from_value(str_get(addr_city), x, y)) != SM_NONE) return t;
    if (is_in && (t = town_from_value(str_get(is_in), x, y)) != SM_NONE) return t;
    return SM_NONE;
}

/* osm node id -> first non-district place with that id (hash; rebuilt when
 * the place list grows, so early calls see the places known at that moment) */
static int64_t  *g_tid_key;          /* 0 = empty slot */
static uint32_t *g_tid_val;
static size_t    g_tid_cap, g_tid_built = (size_t)-1;

static void town_id_index_build(void)
{
    size_t i, cap = 16;
    if (g_tid_built == g_nplaces) return;
    xfree(g_tid_key); xfree(g_tid_val);
    while (cap < g_nplaces * 2 + 16) cap *= 2;
    g_tid_key = (int64_t *)xcalloc(cap, 8);
    g_tid_val = (uint32_t *)xcalloc(cap, 4);
    g_tid_cap = cap;
    for (i = 0; i < g_nplaces; i++) {
        int64_t id = g_places[i].id;
        size_t k;
        if (!id || g_places[i].district) continue;
        k = (size_t)(((uint64_t)id * 0x9E3779B97F4A7C15ULL) >> 33) & (cap - 1);
        while (g_tid_key[k] && g_tid_key[k] != id) k = (k + 1) & (cap - 1);
        if (!g_tid_key[k]) { g_tid_key[k] = id; g_tid_val[k] = (uint32_t)i; }   /* first place wins */
    }
    g_tid_built = g_nplaces;
}

static uint32_t town_by_id(int64_t id)
{
    size_t k;
    if (!id) return SM_NONE;
    town_id_index_build();
    k = (size_t)(((uint64_t)id * 0x9E3779B97F4A7C15ULL) >> 33) & (g_tid_cap - 1);
    while (g_tid_key[k] && g_tid_key[k] != id) k = (k + 1) & (g_tid_cap - 1);
    return g_tid_key[k] == id ? g_tid_val[k] : SM_NONE;
}
void search_prepare_classify(void)
{
    town_name_index_build();
    town_id_index_build();
}
void search_bound_begin(void)
{
    t_bound_active = 1;
    t_bound = NULL;
    t_nbound = t_boundcap = 0;
}
void search_bound_take(void *out)
{
    struct { void *bounds; size_t nbounds; } *o = (void *)out;
    o->bounds = t_bound; o->nbounds = t_nbound;
    t_bound = NULL; t_nbound = t_boundcap = 0; t_bound_active = 0;
}
void search_bound_merge(void *out)
{
    struct { void *bounds; size_t nbounds; } *o = (void *)out;
    town_bound_t *src = (town_bound_t *)o->bounds;
    if (src && o->nbounds) {
        size_t n = o->nbounds, i;
        GROW(g_bound, g_nbound + n, g_boundcap, 64);
        for (i = 0; i < n; i++) g_bound[g_nbound++] = src[i];
        g_bound_indexed = 0;
    }
    xfree(src);
    o->bounds = NULL; o->nbounds = 0;
}

static uint32_t town_from_boundary_name(uint32_t name, int32_t x, int32_t y)
{
    const char *s = str_get(name);
    uint32_t t;
    char part[512], norm[512];
    const char *e = strchr(s, SM_NAME_SEP);
    size_t n = e ? (size_t)(e - s) : strlen(s);
    if (n >= sizeof(part)) n = sizeof(part) - 1;
    memcpy(part, s, n); part[n] = 0;
    t = town_named(part, x, y, NULL);
    if (t != SM_NONE) return t;
    nav_normalize(part, norm, sizeof(norm));
    if (!strncmp(norm, "granica ", 8)) return town_named(norm + 8, x, y, NULL);
    if (!strncmp(norm, "boundary of ", 12)) return town_named(norm + 12, x, y, NULL);
    return SM_NONE;
}

static int boundary_name_matches_town(uint32_t name, uint32_t town)
{
    const char *s = str_get(name), *e = strchr(s, SM_NAME_SEP);
    char part[512], norm[512], candidate[512];
    size_t n = e ? (size_t)(e - s) : strlen(s);
    const char *p;
    if (n >= sizeof(part)) n = sizeof(part) - 1;
    memcpy(part, s, n); part[n] = 0;
    nav_normalize(part, norm, sizeof(norm));
    if (!strncmp(norm, "granica ", 8)) memmove(norm, norm + 8, strlen(norm + 8) + 1);
    else if (!strncmp(norm, "boundary of ", 12)) memmove(norm, norm + 12, strlen(norm + 12) + 1);
    p = str_get_main(g_places[town].name);
    while (p) {
        const char *pe = strchr(p, SM_NAME_SEP);
        size_t pn = pe ? (size_t)(pe - p) : strlen(p);
        if (pn >= sizeof(candidate)) pn = sizeof(candidate) - 1;
        memcpy(candidate, p, pn); candidate[pn] = 0;
        nav_normalize(candidate, candidate, sizeof(candidate));
        if (!strcmp(norm, candidate)) return 1;
        p = pe ? pe + 1 : NULL;
    }
    return 0;
}

void search_add_boundary(uint32_t name, uint32_t place, int64_t place_node,
                         const int32_t *xy, const int *rlen, const uint8_t *inner, int nrings)
{
    uint32_t town;
    int npts = 0, r, j;
    town_name_index_build();
    if (place) {
        const char *p = str_get(place);
        if (strcmp(p, "city") && strcmp(p, "town") && strcmp(p, "village") &&
            strcmp(p, "hamlet") && strcmp(p, "isolated_dwelling")) return;
    }
    town = town_by_id(place_node);
    if (town != SM_NONE && !place && !boundary_name_matches_town(name, town)) town = SM_NONE;
    if (town == SM_NONE) town = town_from_boundary_name(name, xy[0], xy[1]);
    if (town == SM_NONE || nrings <= 0) return;
    for (r = 0; r < nrings; r++) npts += rlen[r];
    if (npts < 3) return;
    {
        town_bound_t **pb = t_bound_active ? &t_bound : &g_bound;
        size_t *pn = t_bound_active ? &t_nbound : &g_nbound;
        size_t *pc = t_bound_active ? &t_boundcap : &g_boundcap;
    GROW(*pb, *pn, *pc, 64);
    {
        town_bound_t *b = &(*pb)[(*pn)++];
        b->town = town; b->nrings = nrings;
        b->xy = (int32_t *)xmalloc((size_t)npts * 8);
        b->rlen = (int *)xmalloc((size_t)nrings * sizeof(int));
        b->inner = (uint8_t *)xmalloc((size_t)nrings);
        memcpy(b->xy, xy, (size_t)npts * 8);
        memcpy(b->rlen, rlen, (size_t)nrings * sizeof(int));
        if (inner) memcpy(b->inner, inner, (size_t)nrings);
        else memset(b->inner, 0, (size_t)nrings);
        b->bb[0] = b->bb[2] = xy[0]; b->bb[1] = b->bb[3] = xy[1];
        for (j = 1; j < npts; j++) {
            int32_t px = xy[2 * j], py = xy[2 * j + 1];
            if (px < b->bb[0]) b->bb[0] = px;
            if (px > b->bb[2]) b->bb[2] = px;
            if (py < b->bb[1]) b->bb[1] = py;
            if (py > b->bb[3]) b->bb[3] = py;
        }
        b->area = (double)((int64_t)b->bb[2] - b->bb[0]) * (double)((int64_t)b->bb[3] - b->bb[1]);
        b->ridx = NULL;
    }
    if (!t_bound_active) g_bound_indexed = 0;
    }
}

static int cmp_bound_cell(const void *a, const void *b)
{
    const bound_cell_t *x = (const bound_cell_t *)a, *y = (const bound_cell_t *)b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    /* old Windows qsort put the later boundary first among equal keys */
    return x->bound < y->bound ? 1 : x->bound > y->bound ? -1 : 0;
}

/* edge e of the ring goes from vertex e-1 (wrapping) to e, as in point_in_ring */
static void ring_idx_build(ring_idx_t *ri, const int32_t *p, int n)
{
    int i;
    int32_t y0, y1;
    uint32_t nbins, b;
    int64_t span;
    if (n < 16) { ri->nbins = 0; ri->off = NULL; ri->edges = NULL; return; }
    y0 = y1 = p[1];
    for (i = 1; i < n; i++) {
        int32_t y = p[2 * i + 1];
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    nbins = (uint32_t)(n / 4);
    if (nbins > 512) nbins = 512;
    if (!nbins) nbins = 1;
    ri->y0 = y0; ri->y1 = y1; ri->nbins = nbins;
    ri->off = (uint32_t *)xcalloc(nbins + 1, 4);
    span = (int64_t)y1 - y0 + 1;
    for (i = 0; i < n; i++) {
        int j = i ? i - 1 : n - 1;
        int32_t ey0 = p[2 * i + 1], ey1 = p[2 * j + 1];
        int32_t lo = ey0 < ey1 ? ey0 : ey1, hi = ey0 > ey1 ? ey0 : ey1;
        int64_t b0 = (int64_t)(lo - y0) * nbins / span;
        int64_t b1 = (int64_t)(hi - y0) * nbins / span;
        if (b0 < 0) b0 = 0;
        if (b0 >= nbins) b0 = nbins - 1;
        if (b1 >= nbins) b1 = nbins - 1;
        for (b = (uint32_t)b0; b <= (uint32_t)b1; b++) ri->off[b + 1]++;
    }
    for (b = 0; b < nbins; b++) ri->off[b + 1] += ri->off[b];
    ri->edges = (uint32_t *)xmalloc(((size_t)ri->off[nbins] + 1) * 4);
    {
        uint32_t *cur = (uint32_t *)xmalloc((size_t)nbins * 4 + 4);
        memcpy(cur, ri->off, (size_t)nbins * 4);
        for (i = 0; i < n; i++) {
            int j = i ? i - 1 : n - 1;
            int32_t ey0 = p[2 * i + 1], ey1 = p[2 * j + 1];
            int32_t lo = ey0 < ey1 ? ey0 : ey1, hi = ey0 > ey1 ? ey0 : ey1;
            int64_t b0 = (int64_t)(lo - y0) * nbins / span;
            int64_t b1 = (int64_t)(hi - y0) * nbins / span;
            if (b0 < 0) b0 = 0;
            if (b0 >= nbins) b0 = nbins - 1;
            if (b1 >= nbins) b1 = nbins - 1;
            for (b = (uint32_t)b0; b <= (uint32_t)b1; b++) ri->edges[cur[b]++] = (uint32_t)i;
        }
        xfree(cur);
    }
}

static void boundary_index_build(void)
{
    size_t i;
    if (g_bound_indexed) return;
    for (i = 0; i < g_nbound; i++) {
        town_bound_t *b = &g_bound[i];
        int r, off = 0;
        if (b->ridx) continue;
        b->ridx = (ring_idx_t *)xcalloc((size_t)b->nrings + 1, sizeof(ring_idx_t));
        for (r = 0; r < b->nrings; r++) {
            ring_idx_build(&b->ridx[r], b->xy + 2 * off, b->rlen[r]);
            off += b->rlen[r];
        }
    }
    for (i = 0; i < g_nbound; i++) {
        town_bound_t *b = &g_bound[i];
        uint32_t x0 = sm_index(TG_DEPTH, b->bb[0]), x1 = sm_index(TG_DEPTH, b->bb[2]);
        uint32_t y0 = sm_index(TG_DEPTH, b->bb[1]), y1 = sm_index(TG_DEPTH, b->bb[3]);
        uint64_t cells = (uint64_t)(x1 - x0 + 1) * (y1 - y0 + 1);
        uint32_t x, y;
        if (cells > 4096) continue;
        for (y = y0; y <= y1; y++) for (x = x0; x <= x1; x++) {
            GROW(g_bound_cell, g_nbound_cell, g_bound_cellcap, 4096);
            g_bound_cell[g_nbound_cell].key = SM_KEY(0, TG_DEPTH, x, y);
            g_bound_cell[g_nbound_cell++].bound = (uint32_t)i;
        }
    }
    if (g_nbound_cell > 1) qsort(g_bound_cell, g_nbound_cell, sizeof(*g_bound_cell), cmp_bound_cell);
    g_bound_indexed = 1;
}

/* 1: point on the edge, 2: crossing (toggle), 0: nothing */
static inline int ring_edge(const int32_t *p, int i, int j, int32_t x, int32_t y)
{
    int64_t cross = (int64_t)(x - p[2 * i]) * (p[2 * j + 1] - p[2 * i + 1]) -
                    (int64_t)(y - p[2 * i + 1]) * (p[2 * j] - p[2 * i]);
    if (!cross && x >= (p[2 * i] < p[2 * j] ? p[2 * i] : p[2 * j]) &&
        x <= (p[2 * i] > p[2 * j] ? p[2 * i] : p[2 * j]) &&
        y >= (p[2 * i + 1] < p[2 * j + 1] ? p[2 * i + 1] : p[2 * j + 1]) &&
        y <= (p[2 * i + 1] > p[2 * j + 1] ? p[2 * i + 1] : p[2 * j + 1])) return 1;
    if ((p[2 * i + 1] > y) != (p[2 * j + 1] > y) &&
        (double)x < (double)(p[2 * j] - p[2 * i]) * (y - p[2 * i + 1]) /
                    (double)(p[2 * j + 1] - p[2 * i + 1]) + p[2 * i]) return 2;
    return 0;
}

static MM_TLS uint64_t t_pir_calls, t_pir_verts;
static void pir_flush_main(void)
{
    g_mc.pir_calls += t_pir_calls;
    g_mc.pir_verts += t_pir_verts;
    t_pir_calls = t_pir_verts = 0;
}
static int point_in_ring(int32_t x, int32_t y, const int32_t *p, int n, const ring_idx_t *ri)
{
    int i, j, k, inside = 0;
    t_pir_calls++;
    t_pir_verts += (uint64_t)n;
    if (ri && ri->nbins) {
        uint32_t b;
        if (y < ri->y0 || y > ri->y1) return 0;
        b = (uint32_t)(((int64_t)y - ri->y0) * ri->nbins / ((int64_t)ri->y1 - ri->y0 + 1));
        if (b >= ri->nbins) b = ri->nbins - 1;
        for (k = (int)ri->off[b]; k < (int)ri->off[b + 1]; k++) {
            int e = ring_edge(p, (int)ri->edges[k], ri->edges[k] ? (int)ri->edges[k] - 1 : n - 1, x, y);
            if (e == 1) return 1;
            if (e == 2) inside = !inside;
        }
        return inside;
    }
    for (i = 0, j = n - 1; i < n; j = i++) {
        int e = ring_edge(p, i, j, x, y);
        if (e == 1) return 1;
        if (e == 2) inside = !inside;
    }
    return inside;
}

static int point_in_boundary(const town_bound_t *b, int32_t x, int32_t y)
{
    int r, off = 0, outer = 0;
    for (r = 0; r < b->nrings; r++) {
        int n = b->rlen[r];
        int inside = n >= 3 && point_in_ring(x, y, b->xy + 2 * off, n, b->ridx ? &b->ridx[r] : NULL);
        if (inside && b->inner[r]) return 0;
        if (inside && !b->inner[r]) outer = 1;
        off += n;
    }
    return outer;
}

static uint32_t town_in_boundary(int32_t x, int32_t y)
{
    uint64_t key;
    size_t lo = 0, hi = g_nbound_cell;
    uint32_t best = SM_NONE;
    double best_area = 1e100;
    if (!g_nbound) return SM_NONE;
    boundary_index_build();
    key = SM_KEY(0, TG_DEPTH, sm_index(TG_DEPTH, x), sm_index(TG_DEPTH, y));
    while (lo < hi) { size_t m = (lo + hi) / 2; if (g_bound_cell[m].key < key) lo = m + 1; else hi = m; }
    for (; lo < g_nbound_cell && g_bound_cell[lo].key == key; lo++) {
        town_bound_t *b = &g_bound[g_bound_cell[lo].bound];
        const place_t *bp;
        if (x < b->bb[0] || x > b->bb[2] || y < b->bb[1] || y > b->bb[3] || !point_in_boundary(b, x, y)) continue;
        bp = &g_places[b->town];
        if (best == SM_NONE || bp->size < g_places[best].size ||
            (bp->size == g_places[best].size && b->area < best_area)) {
            best = b->town; best_area = b->area;
        }
    }
    return best;
}

static uint32_t town_of(int32_t x, int32_t y);

static uint32_t town_for_hints(uint32_t is_in_city, uint32_t addr_city, uint32_t is_in,
                               int32_t x, int32_t y)
{
    uint32_t t = town_from_tags(is_in_city, addr_city, is_in, x, y);
    if (t != SM_NONE) { g_assigned_tag++; return t; }
    t = town_in_boundary(x, y);
    if (t != SM_NONE) { g_assigned_boundary++; return t; }
    g_assigned_near++;
    t = town_of(x, y);
    if (t == SM_NONE) g_unassigned++;
    return t;
}

static void search_aux_free(void)
{
    size_t i;
    for (i = 0; i < g_nbound; i++) {
        xfree(g_bound[i].xy); xfree(g_bound[i].rlen); xfree(g_bound[i].inner);
        if (g_bound[i].ridx) {
            int r;
            for (r = 0; r < g_bound[i].nrings; r++) {
                if (g_bound[i].ridx[r].off) xfree(g_bound[i].ridx[r].off);
                if (g_bound[i].ridx[r].edges) xfree(g_bound[i].ridx[r].edges);
            }
            xfree(g_bound[i].ridx);
        }
    }
    xfree(g_bound); g_bound = NULL; g_nbound = g_boundcap = 0;
    xfree(g_bound_cell); g_bound_cell = NULL; g_nbound_cell = g_bound_cellcap = 0;
    for (i = 0; i < g_name_cap; i++) xfree(g_name_slot[i].key);
    xfree(g_name_slot); g_name_slot = NULL; g_name_cap = 0;
    xfree(g_name_link); g_name_link = NULL; g_name_nlink = g_name_linkcap = 0;
    xfree(g_tg_key); g_tg_key = NULL;
    xfree(g_tg_idx); g_tg_idx = NULL; g_ntg = 0;
    xfree(g_tid_key); g_tid_key = NULL;
    xfree(g_tid_val); g_tid_val = NULL; g_tid_cap = 0; g_tid_built = (size_t)-1;
    g_name_ready = g_bound_indexed = 0;
}

static uint32_t town_of(int32_t x, int32_t y)
{
    static const double radius[4] = { 1500, 3000, 7000, 15000 };
    uint32_t ix = sm_index(TG_DEPTH, x), iy = sm_index(TG_DEPTH, y), best = SM_NONE;
    double bs = 1.0, mpm = m_per_mg(y);
    int dx, dy;
    for (dy = -1; dy <= 1; dy++) for (dx = -1; dx <= 1; dx++) {
        uint64_t k = SM_KEY(0, TG_DEPTH, ix + (uint32_t)dx, iy + (uint32_t)dy);
        size_t lo = 0, hi = g_ntg;
        while (lo < hi) { size_t m = (lo + hi) / 2; if (g_tg_key[g_tg_idx[m]] < k) lo = m + 1; else hi = m; }
        for (; lo < g_ntg && g_tg_key[g_tg_idx[lo]] == k; lo++) {
            const place_t *p = &g_places[g_tg_idx[lo]];
            double ddx = (double)p->x - x, ddy = (double)p->y - y;
            double s = sqrt(ddx * ddx + ddy * ddy) * mpm / radius[p->size];
            if (s < bs) { bs = s; best = g_tg_idx[lo]; }
        }
    }
    return best;
}

/* ------------------------------------------------------------ streets */

static uint32_t main_name(uint32_t label);

static uint32_t street_get(uint32_t town, uint32_t key, uint32_t name, int32_t x, int32_t y)
{
    uint64_t h;
    size_t k;
    if ((g_nst + 1) * 2 > g_sthcap) {
        size_t nc = g_sthcap ? g_sthcap * 2 : (1u << 16), i;
        uint32_t *t = (uint32_t *)xcalloc(nc, 4);
        for (i = 0; i < g_nst; i++) {
            uint64_t hh = ((uint64_t)g_st[i].town * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)g_st[i].key * 0xC2B2AE3D27D4EB4FULL);
            size_t j = (size_t)(hh >> 20) & (nc - 1);
            while (t[j]) j = (j + 1) & (nc - 1);
            t[j] = (uint32_t)i + 1;
        }
        xfree(g_sth);
        g_sth = t;
        g_sthcap = nc;
    }
    h = ((uint64_t)town * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)key * 0xC2B2AE3D27D4EB4FULL);
    k = (size_t)(h >> 20) & (g_sthcap - 1);
    while (g_sth[k]) {
        street_t *s = &g_st[g_sth[k] - 1];
        if (s->town == town && s->key == key) return g_sth[k] - 1;
        k = (k + 1) & (g_sthcap - 1);
    }
    GROW(g_st, g_nst, g_stcap, 4096);
    memset(&g_st[g_nst], 0, sizeof(street_t));
    g_st[g_nst].town = town; g_st[g_nst].key = key; g_st[g_nst].name = name; g_st[g_nst].x = x; g_st[g_nst].y = y;
    g_sth[k] = (uint32_t)g_nst + 1;
    GROW(g_town_st[town], g_town_nst[town], g_town_stcap[town], 16);
    g_town_st[town][g_town_nst[town]++] = (uint32_t)g_nst;
    return (uint32_t)g_nst++;
}

/* the main name of a label (before the first 0x1F) as its own string */
static uint32_t main_name(uint32_t label)
{
    const char *s = str_get(label), *e = strchr(s, SM_NAME_SEP);
    char buf[512];
    size_t n;
    if (!e) return label;
    n = (size_t)(e - s) < sizeof(buf) - 1 ? (size_t)(e - s) : sizeof(buf) - 1;
    memcpy(buf, s, n); buf[n] = 0;
    return str_add(buf);
}

/* house dedup: (number, street, ~100 m square) */
static uint64_t *g_hd;
static size_t g_hdcap, g_nhd;
static int house_seen(const house_t *h)
{
    uint64_t key = ((uint64_t)h->num * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)(h->street ? h->street : h->place) * 0xC2B2AE3D27D4EB4FULL) ^
                   ((uint64_t)(uint32_t)(h->x >> 7) << 20) ^ ((uint64_t)(uint32_t)(h->y >> 7) << 40);
    size_t k;
    if (!key) key = 1;
    if ((g_nhd + 1) * 2 > g_hdcap) {
        size_t nc = g_hdcap ? g_hdcap * 2 : (1u << 16), i;
        uint64_t *t = (uint64_t *)xcalloc(nc, 8);
        for (i = 0; i < g_hdcap; i++) if (g_hd[i]) {
            size_t j = (size_t)(g_hd[i] >> 17) & (nc - 1);
            while (t[j]) j = (j + 1) & (nc - 1);
            t[j] = g_hd[i];
        }
        xfree(g_hd);
        g_hd = t;
        g_hdcap = nc;
    }
    k = (size_t)(key >> 17) & (g_hdcap - 1);
    while (g_hd[k]) { if (g_hd[k] == key) return 1; k = (k + 1) & (g_hdcap - 1); }
    g_hd[k] = key;
    g_nhd++;
    return 0;
}

/* Resolve road-to-town assignments while the PBF node coordinate index is
 * still available. The graph builder calls this after roads_clean(); keeping
 * this work separate lets it discard the node index as soon as graph geometry
 * has been materialized. */
#define PR_MAX_TH 16
#define PR_TASK_ROADS 100000
typedef struct { int32_t x, y; uint32_t town; } pr_town_t;
typedef struct {
    uint32_t r0, r1;
    uint8_t *kind;          /* 0 skip, 1 tag, 2 boundary, 3 nearest */
    uint32_t *town;         /* kind 1 and 3 */
    int32_t *rxy;           /* kind 1 and 3: x, y */
    uint32_t *seq0, *seqn;  /* kind 2: range in seq[] */
    pr_town_t *seq; size_t nseq, seqcap;
    uint64_t nxy_calls, nxy_hits, pir_calls, pir_verts;
} pr_work_t;

static void *pr_worker(void *arg)
{
    pr_work_t *w = (pr_work_t *)arg;
    uint32_t i, n = w->r1 - w->r0;
    t_pir_calls = t_pir_verts = 0;
    w->kind = (uint8_t *)xcalloc(n ? n : 1, 1);
    w->town = (uint32_t *)xmalloc((size_t)(n ? n : 1) * 4);
    w->rxy = (int32_t *)xmalloc((size_t)(n ? n : 1) * 8);
    w->seq0 = (uint32_t *)xcalloc(n ? n : 1, 4);
    w->seqn = (uint32_t *)xcalloc(n ? n : 1, 4);
    for (i = 0; i < n; i++) {
        uint32_t ri = w->r0 + i;
        road_t *r = &g_roads[ri];
        int32_t xy[2];
        uint32_t t, k;
        size_t s0;
        if (!r->name || r->rc == RC_FERRY) continue;
        w->nxy_calls++;
        if (!node_xy_q(g_rrefs[r->ref0 + r->nref / 2], xy)) continue;
        w->nxy_hits++;
        t = town_from_tags(r->is_in_city, r->addr_city, r->is_in, xy[0], xy[1]);
        if (t != SM_NONE) {
            w->kind[i] = 1; w->town[i] = t;
            w->rxy[2 * i] = xy[0]; w->rxy[2 * i + 1] = xy[1];
            continue;
        }
        /* A way can cross town boundaries; add it to every town it enters. */
        s0 = w->nseq;
        for (k = 0; k < r->nref; k++) {
            int32_t pxy[2];
            w->nxy_calls++;
            if (!node_xy_q(g_rrefs[r->ref0 + k], pxy)) continue;
            w->nxy_hits++;
            t = town_in_boundary(pxy[0], pxy[1]);
            if (t == SM_NONE) continue;
            GROW(w->seq, w->nseq, w->seqcap, 4096);
            w->seq[w->nseq].x = pxy[0]; w->seq[w->nseq].y = pxy[1];
            w->seq[w->nseq].town = t;
            w->nseq++;
        }
        if (w->nseq > s0) {
            w->kind[i] = 2;
            w->seq0[i] = (uint32_t)s0;
            w->seqn[i] = (uint32_t)(w->nseq - s0);
        } else {
            w->kind[i] = 3;
            w->town[i] = town_of(xy[0], xy[1]);
            w->rxy[2 * i] = xy[0]; w->rxy[2 * i + 1] = xy[1];
        }
    }
    w->pir_calls += t_pir_calls;
    w->pir_verts += t_pir_verts;
    t_pir_calls = t_pir_verts = 0;
    return NULL;
}

void search_prepare_roads(void)
{
    int lastp = -1, t, nthreads;
    double t0 = now_s(), last_log = t0;
    char extra[160];
    uint32_t next = 0;
    const char *env_t = getenv("MM_THREADS");
    towns_index();
    town_name_index_build();
    boundary_index_build();
    g_town_nst = (uint32_t *)xcalloc(g_nplaces + 1, 4);
    g_town_st = (uint32_t **)xcalloc(g_nplaces + 1, sizeof(uint32_t *));
    g_town_stcap = (uint32_t *)xcalloc(g_nplaces + 1, 4);
    nthreads = mm_cpu_count();
    if (env_t && atoi(env_t) > 0) nthreads = atoi(env_t);
    if (nthreads > PR_MAX_TH) nthreads = PR_MAX_TH;
    if (nthreads < 1) nthreads = 1;
    /* streets from named roads: workers find the towns, the main thread adds
     * the streets in the original road order, so the output stays the same */
    mm_progress("prepare roads", 0, (uint64_t)g_nroads, "start", &lastp);
    while (next < g_nroads) {
        mm_thread_t th[PR_MAX_TH];
        int started[PR_MAX_TH];
        pr_work_t ws[PR_MAX_TH];
        int nt = 0;
        memset(ws, 0, sizeof ws);
        memset(th, 0, sizeof th);
        for (t = 0; t < nthreads && next < g_nroads; t++) {
            ws[t].r0 = next;
            ws[t].r1 = g_nroads - next > PR_TASK_ROADS ? next + PR_TASK_ROADS : (uint32_t)g_nroads;
            next = ws[t].r1;
            started[t] = mm_thread_create(&th[t], pr_worker, &ws[t]) == 0;
            if (!started[t]) pr_worker(&ws[t]);
            nt++;
        }
        for (t = 0; t < nt; t++) if (started[t]) mm_thread_join(th[t]);
        for (t = 0; t < nt; t++) {
            pr_work_t *w = &ws[t];
            uint32_t k, n = w->r1 - w->r0;
            g_mc.node_xy_calls += w->nxy_calls;
            g_mc.node_xy_hits += w->nxy_hits;
            g_mc.pir_calls += w->pir_calls;
            g_mc.pir_verts += w->pir_verts;
            for (k = 0; k < n; k++) {
                uint32_t ri = w->r0 + k;
                road_t *r = &g_roads[ri];
                if (w->kind[k] == 1) {
                    g_assigned_tag++;
                    street_get(w->town[k], main_name(r->name), r->name, w->rxy[2 * k], w->rxy[2 * k + 1]);
                } else if (w->kind[k] == 2) {
                    uint32_t q, q0 = w->seq0[k], q1 = q0 + w->seqn[k];
                    g_assigned_boundary++;
                    for (q = q0; q < q1; q++)
                        street_get(w->seq[q].town, main_name(r->name), r->name, w->seq[q].x, w->seq[q].y);
                } else if (w->kind[k] == 3) {
                    g_assigned_near++;
                    if (w->town[k] != SM_NONE)
                        street_get(w->town[k], main_name(r->name), r->name, w->rxy[2 * k], w->rxy[2 * k + 1]);
                    else g_unassigned++;
                }
            }
            xfree(w->kind); xfree(w->town); xfree(w->rxy);
            xfree(w->seq0); xfree(w->seqn); xfree(w->seq);
        }
        {
            double nt = now_s();
            snprintf(extra, sizeof extra, "roads %u/%zu, streets %zu, tag %lu bnd %lu near %lu none %lu",
                     next, g_nroads, g_nst, g_assigned_tag, g_assigned_boundary, g_assigned_near, g_unassigned);
            mm_progress("prepare roads", next, (uint64_t)g_nroads, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("search: prepare_roads %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
    }
    snprintf(extra, sizeof extra, "roads %zu, streets %zu", g_nroads, g_nst);
    mm_progress("prepare roads", (uint64_t)g_nroads, (uint64_t)g_nroads, extra, &lastp);
    mm_progress_end();
    mm_logf("search: prepare roads done: %zu roads, %zu streets in %.1f s", g_nroads, g_nst, now_s() - t0);
}

void search_build(void)
{
    size_t i;
    int lastp = -1;
    double t0 = now_s(), last_log = t0;
    char extra[160];
    /* houses */
    mm_progress("search houses", 0, (uint64_t)g_nhouses, "start", &lastp);
    for (i = 0; i < g_nhouses; i++) {
        house_t *h = &g_houses[i];
        uint32_t t, s, nm;
        int32_t xy[2];
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "houses %zu/%zu, streets %zu, dupes %ld, no town/street %ld",
                     i, g_nhouses, g_nst, g_cnt_house_dupes, g_cnt_house_lost);
            mm_progress("search houses", i, g_nhouses, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[3/6] search houses %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
        if (house_seen(h)) { g_cnt_house_dupes++; continue; }
        xy[0] = h->x; xy[1] = h->y;
        obj_add(SC_HOUSENUM, 0, h->num, xy, 1);
        nm = h->street ? h->street : h->place;
        if (!nm) { g_cnt_house_lost++; continue; }
        t = town_for_hints(h->is_in_city, h->city, h->is_in, h->x, h->y);
        if (t == SM_NONE) { g_cnt_house_lost++; continue; }
        s = street_get(t, nm, nm, h->x, h->y);      /* addr:street (or addr:place) is the street's main name */
        GROW(g_st[s].houses, g_st[s].nh, g_st[s].hcap, 8);
        g_st[s].houses[g_st[s].nh++] = (uint32_t)i;
    }
    snprintf(extra, sizeof extra, "houses %zu, streets %zu, dupes %ld, no town/street %ld",
             g_nhouses, g_nst, g_cnt_house_dupes, g_cnt_house_lost);
    mm_progress("search houses", (uint64_t)g_nhouses, (uint64_t)g_nhouses, extra, &lastp);
    mm_progress_end();
    mm_logf("[3/6] search houses done: %s in %.1f s", extra, now_s() - t0);
    xfree(g_hd); g_hd = NULL;
    printf("      search: %zu towns, %zu streets, %.2f M house numbers (%ld duplicates dropped, %ld without a street or town)\n",
           g_nplaces, g_nst, (g_nhouses - g_cnt_house_dupes) / 1e6, g_cnt_house_dupes, g_cnt_house_lost);
    printf("      street/house town assignment: %lu tags, %lu boundaries, %lu nearest, %lu unassigned\n",
           g_assigned_tag, g_assigned_boundary, g_assigned_near, g_unassigned);
    pir_flush_main();
    search_aux_free();
}

uint32_t search_ntowns(void) { return (uint32_t)g_nplaces; }

/* ------------------------------------------------------------ writing */

typedef struct { buf_t b; } pool_t;
static uint32_t pool_add(pool_t *p, const char *s)
{
    uint32_t off;
    if (!p->b.n) buf_u8(&p->b, 0);
    if (!s || !*s) return 0;
    off = (uint32_t)p->b.n;
    buf_put(&p->b, s, strlen(s) + 1);
    return off;
}

/* search keys of every part of a name, 0x1F separated, duplicates dropped */
static uint32_t pool_norm(pool_t *p, const char *name)
{
    char out[1024], part[512], key[512];
    size_t n = 0;
    const char *s = name;
    out[0] = 0;
    while (s) {
        const char *e = strchr(s, SM_NAME_SEP);
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l >= sizeof(part)) l = sizeof(part) - 1;
        memcpy(part, s, l); part[l] = 0;
        if (l) {
            nav_normalize(part, key, sizeof(key));
            if (*key) {
                /* skip a key already there */
                const char *q = out;
                int dup = 0;
                while (*q) {
                    const char *qe = strchr(q, SM_NAME_SEP);
                    size_t ql = qe ? (size_t)(qe - q) : strlen(q);
                    if (ql == strlen(key) && !memcmp(q, key, ql)) { dup = 1; break; }
                    if (!qe) break;
                    q = qe + 1;
                }
                if (!dup && n + strlen(key) + 2 < sizeof(out))
                    n += (size_t)snprintf(out + n, sizeof(out) - n, "%s%s", n ? "\x1F" : "", key);
            }
        }
        s = e ? e + 1 : NULL;
    }
    return pool_add(p, out);
}

/* ------------------------------------------------------------ per-region buckets
 * Towns, POIs and cameras grouped by region once (stable order: inside a
 * region they keep the order of the original arrays), so writing a region
 * no longer scans every object of the map. All three record types start
 * with x,y. Objects outside every region are dropped, as before. */
static uint32_t *g_town_reg0, *g_town_by_reg;
static uint32_t *g_poi_reg0,  *g_poi_by_reg;
static uint32_t *g_cam_reg0,  *g_cam_by_reg;
static size_t    g_search_nreg;

static void reg_bucket_build(const void *base, size_t stride, size_t n,
                             uint32_t **start_out, uint32_t **idx_out,
                             uint16_t (*region_of)(int32_t x, int32_t y), size_t nreg,
                             const char *what)
{
    uint32_t *start = (uint32_t *)xcalloc(nreg + 1, 4), *cur, *idx;
    size_t i, dropped = 0;
    int lastp = -1;
    double t0 = now_s(), last_log = t0;
    char extra[128];
    mm_progress(what, 0, (uint64_t)n, "count per region", &lastp);
    for (i = 0; i < n; i++) {
        const int32_t *xy = (const int32_t *)((const char *)base + i * stride);
        uint16_t r = region_of(xy[0], xy[1]);
        if (r != 0xFFFF && (size_t)r < nreg) start[r + 1]++;
        else dropped++;
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "%zu/%zu, outside %zu", i, n, dropped);
            mm_progress(what, i, n, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[4/6] group %s %d%% - %s (%.0f s)", what, lastp, extra, nt - t0); last_log = nt; }
        }
    }
    for (i = 0; i < nreg; i++) start[i + 1] += start[i];
    idx = (uint32_t *)xmalloc(n * 4 + 4);
    cur = (uint32_t *)xmalloc(nreg * 4 + 4);
    memcpy(cur, start, nreg * 4);
    for (i = 0; i < n; i++) {
        const int32_t *xy = (const int32_t *)((const char *)base + i * stride);
        uint16_t r = region_of(xy[0], xy[1]);
        if (r != 0xFFFF && (size_t)r < nreg) idx[cur[r]++] = (uint32_t)i;
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "%zu/%zu grouped", i, n);
            mm_progress(what, i, n, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[4/6] group %s %d%% - %s (%.0f s)", what, lastp, extra, nt - t0); last_log = nt; }
        }
    }
    snprintf(extra, sizeof extra, "%zu grouped", n);
    mm_progress(what, (uint64_t)n, (uint64_t)n, extra, &lastp);
    mm_progress_end();
    xfree(cur);
    *start_out = start;
    *idx_out = idx;
    mm_logf("search: %s grouped by region (%zu outside every region) in %.1f s", what, dropped, now_s() - t0);
}

void search_index_regions(uint16_t (*region_of)(int32_t x, int32_t y), size_t nreg)
{
    if (g_town_reg0 || !nreg) return;
    g_search_nreg = nreg;
    reg_bucket_build(g_places, sizeof(place_t), g_nplaces, &g_town_reg0, &g_town_by_reg, region_of, nreg, "towns");
    reg_bucket_build(g_pois, sizeof(poi_t), g_npois, &g_poi_reg0, &g_poi_by_reg, region_of, nreg, "POIs");
    reg_bucket_build(g_cams, sizeof(cam_t), g_ncams, &g_cam_reg0, &g_cam_by_reg, region_of, nreg, "cameras");
}

void search_write_towns(buf_t *out, uint16_t (*region_of)(int32_t x, int32_t y))
{
    pool_t pool = { { 0, 0, 0 } };
    sm_town_t *t = (sm_town_t *)xcalloc(g_nplaces + 1, sizeof(sm_town_t));
    uint32_t n = (uint32_t)g_nplaces;
    size_t i;
    pool_add(&pool, NULL);
    for (i = 0; i < g_nplaces; i++) {
        const place_t *p = &g_places[i];
        t[i].x = p->x; t[i].y = p->y;
        t[i].name = pool_add(&pool, str_get(p->name));
        t[i].norm = pool_norm(&pool, str_get(p->name));
        t[i].size = p->district ? 0 : p->size;
        t[i].pad = p->district;
        t[i].region = region_of(p->x, p->y);
        t[i].nstreets = g_town_nst[i];
    }
    out->n = 0;
    buf_put(out, &n, 4);
    buf_put(out, t, g_nplaces * sizeof(sm_town_t));
    buf_put(out, pool.b.p, pool.b.n);
    xfree(t);
    buf_free(&pool.b);
}

static int cmp_street_norm(const void *a, const void *b)
{
    uint32_t ia = *(const uint32_t *)a, ib = *(const uint32_t *)b;
    const street_t *sa = &g_st[ia];
    const street_t *sb = &g_st[ib];
    char na[256], nb[256];
    int c;
    nav_normalize(str_get(sa->key), na, sizeof(na));
    nav_normalize(str_get(sb->key), nb, sizeof(nb));
    c = strcmp(na, nb);
    if (!c) c = strcmp(str_get(sa->name), str_get(sb->name));
    if (c) return c;
    return ia < ib ? -1 : ia > ib;      /* stable across C libraries */
}

static int cmp_house_num(const void *a, const void *b)
{
    uint32_t ia = *(const uint32_t *)a, ib = *(const uint32_t *)b;
    const char *sa = str_get(g_houses[ia].num);
    const char *sb = str_get(g_houses[ib].num);
    char na[64], nb[64];
    int c;
    nav_normalize(sa, na, sizeof(na));
    nav_normalize(sb, nb, sizeof(nb));
    c = strcmp(na, nb);
    if (!c) c = strcmp(sa, sb);
    if (c) return c;
    return ia < ib ? -1 : ia > ib;      /* stable across C libraries */
}

void search_write_streets_r(size_t region_idx, void (*put)(uint64_t key, const buf_t *b))
{
    size_t pos;
    buf_t out = { 0, 0, 0 };
    if (!g_town_reg0 || region_idx >= g_search_nreg) die("search region index not built");
    for (pos = g_town_reg0[region_idx]; pos < g_town_reg0[region_idx + 1]; pos++) {
        size_t i = g_town_by_reg[pos];
        pool_t pool = { { 0, 0, 0 } };
        uint32_t ns = g_town_nst[i], nh = 0, k, h0 = 0;
        sm_street_t *st;
        sm_house_t *hs;
        if (!ns) continue;
        qsort(g_town_st[i], ns, 4, cmp_street_norm);
        for (k = 0; k < ns; k++) {
            street_t *s = &g_st[g_town_st[i][k]];
            if (s->nh > 1) qsort(s->houses, s->nh, 4, cmp_house_num);
            nh += s->nh;
        }
        st = (sm_street_t *)xcalloc(ns, sizeof(sm_street_t));
        hs = (sm_house_t *)xcalloc(nh + 1, sizeof(sm_house_t));
        pool_add(&pool, NULL);
        for (k = 0; k < ns; k++) {
            street_t *s = &g_st[g_town_st[i][k]];
            uint32_t q;
            st[k].x = s->x; st[k].y = s->y;
            st[k].name = pool_add(&pool, str_get(s->name));
            st[k].norm = pool_norm(&pool, str_get(s->name));
            st[k].house0 = h0;
            st[k].nhouse = s->nh;
            for (q = 0; q < s->nh; q++) {
                const house_t *h = &g_houses[s->houses[q]];
                hs[h0].x = h->x; hs[h0].y = h->y;
                hs[h0].num = pool_add(&pool, str_get(h->num));
                h0++;
            }
        }
        out.n = 0;
        buf_put(&out, &ns, 4);
        buf_put(&out, &nh, 4);
        buf_put(&out, st, ns * sizeof(sm_street_t));
        buf_put(&out, hs, nh * sizeof(sm_house_t));
        buf_put(&out, pool.b.p, pool.b.n);
        put((uint64_t)i, &out);
        xfree(st); xfree(hs);
        buf_free(&pool.b);
    }
    buf_free(&out);
}

void search_write_pois_r(size_t region_idx, buf_t *out)
{
    pool_t pool = { { 0, 0, 0 } };
    sm_poi_t *p = NULL;
    size_t cap = 0, pos;
    uint32_t n = 0;
    if (!g_poi_reg0 || region_idx >= g_search_nreg) die("search region index not built");
    pool_add(&pool, NULL);
    for (pos = g_poi_reg0[region_idx]; pos < g_poi_reg0[region_idx + 1]; pos++) {
        const poi_t *poi = &g_pois[g_poi_by_reg[pos]];
        GROW(p, n, cap, 256);
        memset(&p[n], 0, sizeof(sm_poi_t));
        p[n].x = poi->x; p[n].y = poi->y;
        p[n].cls = poi->cls;
        p[n].name = pool_add(&pool, str_get(poi->name));
        n++;
    }
    out->n = 0;
    if (!n) { xfree(p); buf_free(&pool.b); return; }
    buf_put(out, &n, 4);
    buf_put(out, p, n * sizeof(sm_poi_t));
    buf_put(out, pool.b.p, pool.b.n);
    xfree(p);
    buf_free(&pool.b);
}

void search_write_cams_r(size_t region_idx, buf_t *out)
{
    uint32_t n = 0;
    size_t pos;
    if (!g_cam_reg0 || region_idx >= g_search_nreg) die("search region index not built");
    out->n = 0;
    buf_put(out, &n, 4);
    for (pos = g_cam_reg0[region_idx]; pos < g_cam_reg0[region_idx + 1]; pos++) {
        const cam_t *cam = &g_cams[g_cam_by_reg[pos]];
        sm_cam_t c;
        c.x = cam->x; c.y = cam->y;
        c.maxspeed = (uint16_t)cam->maxspeed;
        c.dir = (int16_t)cam->dir;
        buf_put(out, &c, sizeof(c));
        n++;
    }
    if (!n) out->n = 0;
    else memcpy(out->p, &n, 4);
}


/* ------------------------------------------------------------ global name index
 * A word -> entity index in index.smi. The map already keeps a street name
 * once per town and POIs separately; here we only add the postings needed to
 * look for a name outside the current town and outside the current map. Local
 * search does not use this structure at all.
 *
 * Tokens are normalized words of the stored names. A token is not shortened
 * to a prefix and the city is not repeated for every street: a record has
 * its town, so a query like "via appia roma" is verified against the street
 * name plus the town's name at read time. */
typedef struct { uint32_t page, n; pool_t sp; sm_sent_t rec[SM_SENT_PER_PAGE]; } sent_writer_t;
static uint32_t *g_ktok_off;
static uint64_t *g_ktok_hv;
static size_t g_ktok_n, g_ktok_offcap, g_ktok_hvcap;
static uint32_t *g_ktok_slot;              /* token id + 1 */
static size_t g_ktok_slotcap;
static buf_t g_ktok_str;
static uint64_t *g_kocc;
static size_t g_kocc_n, g_kocc_cap;
static uint32_t *g_kord;

static uint64_t tok_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h;
}

static const char *tok_new_str(uint32_t id)
{
    return (const char *)g_ktok_str.p + g_ktok_off[g_kord[id]];
}

static void tok_rehash(size_t ncap)
{
    uint32_t *ns = (uint32_t *)xcalloc(ncap, sizeof(*ns));
    size_t i;
    for (i = 0; i < g_ktok_n; i++) {
        size_t k = (size_t)(g_ktok_hv[i] & (ncap - 1));
        while (ns[k]) k = (k + 1) & (ncap - 1);
        ns[k] = (uint32_t)i + 1;
    }
    xfree(g_ktok_slot);
    g_ktok_slot = ns;
    g_ktok_slotcap = ncap;
}

static uint32_t tok_intern(const char *tok)
{
    uint64_t h = tok_hash(tok);
    size_t k;
    if (!g_ktok_slotcap) tok_rehash(1u << 16);
    if ((g_ktok_n + 1) * 2 > g_ktok_slotcap) tok_rehash(g_ktok_slotcap * 2);
    k = (size_t)(h & (g_ktok_slotcap - 1));
    for (;;) {
        uint32_t id;
        if (!g_ktok_slot[k]) break;
        id = g_ktok_slot[k] - 1;
        if (g_ktok_hv[id] == h && !strcmp((const char *)g_ktok_str.p + g_ktok_off[id], tok)) return id;
        k = (k + 1) & (g_ktok_slotcap - 1);
    }
    GROW(g_ktok_off, g_ktok_n, g_ktok_offcap, 4096);
    GROW(g_ktok_hv, g_ktok_n, g_ktok_hvcap, 4096);
    {
        uint32_t id = (uint32_t)g_ktok_n;
        g_ktok_off[id] = (uint32_t)g_ktok_str.n;
        buf_put(&g_ktok_str, tok, strlen(tok) + 1);
        g_ktok_hv[id] = h;
        g_ktok_slot[k] = id + 1;
        g_ktok_n++;
        return id;
    }
}

/* normalized name -> postings. Stop words and <3 letters are not indexed;
 * they still stay in the stored norm and take part in the final check. */
static void idx_name(uint32_t ent, const char *norm)
{
    uint32_t ids[256];
    int nids = 0;
    const char *p = norm;
    while (*p) {
        char tok[512];
        size_t l = 0;
        int i, dup = 0;
        while (*p && *p != ' ' && *p != SM_NAME_SEP) {
            if (l + 1 < sizeof(tok)) tok[l] = *p;
            if (l + 1 < sizeof(tok)) l++;
            p++;
        }
        if (*p) p++;
        tok[l] = 0;
        if (l < 3 || nav_is_stopword(tok)) continue;
        {
            uint32_t id = tok_intern(tok);
            for (i = 0; i < nids; i++) if (ids[i] == id) { dup = 1; break; }
            if (dup || nids == (int)(sizeof(ids) / sizeof(ids[0]))) continue;
            ids[nids++] = id;
            GROW(g_kocc, g_kocc_n, g_kocc_cap, 8192);
            g_kocc[g_kocc_n++] = ((uint64_t)id << 32) | ent;
        }
    }
}

static void sent_flush(sent_writer_t *w, void (*put)(int kind, uint64_t key, const buf_t *b))
{
    sm_sent_hdr_t h;
    buf_t out = { 0, 0, 0 };
    if (!w->n) return;
    memset(&h, 0, sizeof(h));
    h.n = w->n;
    h.str_bytes = (uint32_t)w->sp.b.n;
    buf_put(&out, &h, sizeof(h));
    buf_put(&out, w->rec, w->n * sizeof(w->rec[0]));
    buf_put(&out, w->sp.b.p, w->sp.b.n);
    put(SMB_SENT, w->page, &out);
    buf_free(&out);
    w->page++;
    w->n = 0;
    w->sp.b.n = 0;
    buf_u8(&w->sp.b, 0);
}

static void sent_add(sent_writer_t *w, void (*put)(int kind, uint64_t key, const buf_t *b),
                     int32_t x, int32_t y, uint32_t town, uint8_t kind, uint8_t cls,
                     const char *name, uint32_t ent)
{
    sm_sent_t *r;
    if (w->n == SM_SENT_PER_PAGE) sent_flush(w, put);
    r = &w->rec[w->n];
    memset(r, 0, sizeof(*r));
    r->x = x; r->y = y; r->town = town;
    r->kind = kind; r->cls = cls;
    r->name = pool_add(&w->sp, name);
    r->norm = pool_norm(&w->sp, name);
    idx_name(ent, (const char *)(w->sp.b.p + r->norm));
    w->n++;
}

static int cmp_tok_new(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    const char *sx = (const char *)g_ktok_str.p + g_ktok_off[x];
    const char *sy = (const char *)g_ktok_str.p + g_ktok_off[y];
    return strcmp(sx, sy);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

void search_write_name_index(void (*put)(int kind, uint64_t key, const buf_t *b))
{
    sent_writer_t w;
    size_t i, ntext;
    uint32_t ent = 0, *ord = NULL, *remap = NULL, *id0 = NULL, *nids = NULL;
    double t0 = now_s();
    memset(&w, 0, sizeof(w));
    buf_u8(&w.sp.b, 0);
    for (i = 0; i < g_nst; i++) {
        street_t *s = &g_st[i];
        if (!str_get(s->name)[0]) continue;
        ent = (uint32_t)(w.page * SM_SENT_PER_PAGE + w.n);
        sent_add(&w, put, s->x, s->y, s->town, 0, 0, str_get(s->name), ent);
    }
    for (i = 0; i < g_npois; i++) {
        poi_t *p = &g_pois[i];
        if (!str_get(p->name)[0]) continue;
        ent = (uint32_t)(w.page * SM_SENT_PER_PAGE + w.n);
        sent_add(&w, put, p->x, p->y, SM_NONE, 1, p->cls, str_get(p->name), ent);
    }
    ntext = (size_t)w.page * SM_SENT_PER_PAGE + w.n;
    sent_flush(&w, put);
    buf_free(&w.sp.b);
    printf("      search index: %zu entities, %zu words\n", ntext, g_ktok_n);
    mm_logf("search index: %zu entities, %zu words, %zu postings in %.1f s",
            ntext, g_ktok_n, g_kocc_n, now_s() - t0);
    if (!g_ktok_n) goto done;

    ord = (uint32_t *)xmalloc(g_ktok_n * sizeof(*ord));
    remap = (uint32_t *)xmalloc(g_ktok_n * sizeof(*remap));
    g_kord = ord;
    for (i = 0; i < g_ktok_n; i++) ord[i] = (uint32_t)i;
    qsort(ord, g_ktok_n, sizeof(*ord), cmp_tok_new);
    for (i = 0; i < g_ktok_n; i++) remap[ord[i]] = (uint32_t)i;
    for (i = 0; i < g_kocc_n; i++) {
        uint32_t old = (uint32_t)(g_kocc[i] >> 32);
        g_kocc[i] = ((uint64_t)remap[old] << 32) | (g_kocc[i] & 0xFFFFFFFFu);
    }
    qsort(g_kocc, g_kocc_n, sizeof(g_kocc[0]), cmp_u64);
    id0 = (uint32_t *)xcalloc(g_ktok_n, sizeof(*id0));
    nids = (uint32_t *)xcalloc(g_ktok_n, sizeof(*nids));
    {
        size_t p = 0, t;
        for (t = 0; t < g_ktok_n; t++) {
            id0[t] = (uint32_t)p;
            while (p < g_kocc_n && (uint32_t)(g_kocc[p] >> 32) == t) p++;
            nids[t] = (uint32_t)(p - id0[t]);
        }
    }
    for (i = 0; i < g_ktok_n; ) {
        uint32_t bucket = nav_token_bucket(tok_new_str((uint32_t)i));
        size_t e = i + 1, k, nid = 0, strb = 0;
        while (e < g_ktok_n && nav_token_bucket(tok_new_str((uint32_t)e)) == bucket) e++;
        for (k = i; k < e; k++) { strb += strlen(tok_new_str((uint32_t)k)) + 1; nid += nids[k]; }
        if (nid <= 0xFFFFFFFFu && strb <= 0xFFFFFFFFu && e - i <= 0xFFFFFFFFu) {
            sm_sidx_hdr_t h;
            sm_stok_t *rec = (sm_stok_t *)xcalloc(e - i, sizeof(*rec));
            uint32_t *ids = (uint32_t *)xmalloc((nid ? nid : 1) * sizeof(*ids));
            buf_t out = { 0, 0, 0 }, sp = { 0, 0, 0 };
            uint32_t ci = 0;
            for (k = i; k < e; k++) {
                size_t q = k - i;
                const char *s = tok_new_str((uint32_t)k);
                rec[q].token = (uint32_t)sp.n;
                buf_put(&sp, s, strlen(s) + 1);
                rec[q].id0 = ci;
                rec[q].nids = nids[k];
                if (nids[k]) {
                    size_t z;
                    for (z = 0; z < nids[k]; z++) ids[ci + z] = (uint32_t)g_kocc[id0[k] + z];
                }
                ci += nids[k];
            }
            memset(&h, 0, sizeof(h));
            h.ntok = (uint32_t)(e - i);
            h.nids = (uint32_t)nid;
            h.str_bytes = (uint32_t)sp.n;
            buf_put(&out, &h, sizeof(h));
            buf_put(&out, rec, (e - i) * sizeof(*rec));
            buf_put(&out, ids, nid * sizeof(*ids));
            buf_put(&out, sp.p, sp.n);
            put(SMB_SIDX, bucket, &out);
            buf_free(&out); buf_free(&sp); xfree(rec); xfree(ids);
        }
        i = e;
    }
    xfree(ord); xfree(remap); xfree(id0); xfree(nids);
    g_kord = NULL;
    mm_logf("search index: wrote buckets in %.1f s", now_s() - t0);
done:
    xfree(g_ktok_off); xfree(g_ktok_hv); xfree(g_ktok_slot);
    xfree(g_kocc); buf_free(&g_ktok_str);
    g_ktok_off = NULL; g_ktok_hv = NULL; g_ktok_slot = NULL;
    g_kocc = NULL; g_ktok_n = g_ktok_offcap = g_ktok_hvcap = g_ktok_slotcap = g_kocc_n = g_kocc_cap = 0;
}
