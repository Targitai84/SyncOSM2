/*
 * navdb.c -- roads (graph squares in caches), search, speed cameras of
 * SyncOSM 2.0 maps.
 */
#include "navdb.h"
#include "smap.h"
#include "navnorm.h"
#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>

#define G0_DEPTH 13
#define G1_DEPTH 10

double nav_m_per_mg(double y) { return 1.0 / cosh(y / 6371000.0); }
int  g_depth(int level) { return level ? G1_DEPTH : G0_DEPTH; }
void g_square_of(int level, int32_t x, int32_t y, uint32_t *ix, uint32_t *iy)
{
    int d = g_depth(level);
    *ix = sm_index(d, x);
    *iy = sm_index(d, y);
}

static char g_lang[16] = "en";
static pthread_mutex_t g_lang_mx = PTHREAD_MUTEX_INITIALIZER;
void navdb_set_language(const char *lang)
{
    pthread_mutex_lock(&g_lang_mx);
    snprintf(g_lang, sizeof(g_lang), "%s", lang && *lang ? lang : "en");
    pthread_mutex_unlock(&g_lang_mx);
}

/* the shown part of a 0x1F-separated name, into buf: UI language, then the
 * main (native) name, then English, then the first non-empty part */
const char *navdb_name(int map, const char *s, char *buf, size_t cap)
{
    char lang[16];
    const char *p;
    size_t l = 0;
    if (!cap) return buf;
    if (!s) { buf[0] = 0; return buf; }
    pthread_mutex_lock(&g_lang_mx);
    snprintf(lang, sizeof(lang), "%s", g_lang);
    pthread_mutex_unlock(&g_lang_mx);
    p = smap_name_pick(s, strlen(s), map, lang, &l);
    if (l >= cap) l = cap - 1;
    if (l) memcpy(buf, p, l);
    buf[l] = 0;
    return buf;
}

/* ------------------------------------------------------------ graph squares */

#define NBUCKET 1024
struct gcache {
    gtile_t *b[NBUCKET];
    size_t   bytes, budget;
    unsigned tick;
    int      ntiles;
};

gcache_t *gcache_new(size_t budget) { gcache_t *c = (gcache_t *)calloc(1, sizeof(gcache_t)); if (c) c->budget = budget; return c; }
size_t gcache_bytes(const gcache_t *c) { return c ? c->bytes : 0; }

static void tile_destroy(gtile_t *t) { free(t->raw); free(t->pts); free(t->pts0); free(t); }

void gcache_free(gcache_t *c)
{
    int i;
    if (!c) return;
    for (i = 0; i < NBUCKET; i++) while (c->b[i]) { gtile_t *t = c->b[i]; c->b[i] = t->next; tile_destroy(t); }
    free(c);
}

static unsigned bucket(int map, int level, uint64_t key)
{
    uint64_t h = (key ^ ((uint64_t)map << 50) ^ ((uint64_t)level << 49)) * 0x9E3779B97F4A7C15ULL;
    return (unsigned)(h >> 40) & (NBUCKET - 1);
}

static int parse(gtile_t *t, uint8_t *b, size_t n)
{
    size_t need;
    const uint8_t *p = b;
    if (n < sizeof(sm_graph_hdr_t)) return -1;
    memcpy(&t->h, b, sizeof(t->h));
    need = sizeof(t->h) + (size_t)t->h.nnb * 8 + (size_t)t->h.ng0 * 8 + (size_t)t->h.nnodes * sizeof(sm_node_t) +
           (size_t)t->h.nadj * 4 + (size_t)t->h.nedges * sizeof(sm_edge_t) + (size_t)t->h.nrestr * sizeof(sm_restr_t) +
           (size_t)t->h.nlanes * sizeof(sm_lanes_t) + t->h.geom_bytes + t->h.str_bytes;
    if (need != n) return -1;
    p += sizeof(t->h);
    t->nb = (const uint64_t *)p; p += (size_t)t->h.nnb * 8;
    t->g0 = (const uint64_t *)p; p += (size_t)t->h.ng0 * 8;
    t->nodes = (const sm_node_t *)p; p += (size_t)t->h.nnodes * sizeof(sm_node_t);
    t->adj = (const uint32_t *)p; p += (size_t)t->h.nadj * 4;
    t->edges = (const sm_edge_t *)p; p += (size_t)t->h.nedges * sizeof(sm_edge_t);
    t->restr = (const sm_restr_t *)p; p += (size_t)t->h.nrestr * sizeof(sm_restr_t);
    t->lanes = (const sm_lanes_t *)p; p += (size_t)t->h.nlanes * sizeof(sm_lanes_t);
    t->geom = p; p += t->h.geom_bytes;
    t->str = (const char *)p;
    return 0;
}

static void evict(gcache_t *c, gtile_t *keep)
{
    while (c->bytes > c->budget) {
        gtile_t *victim = NULL, **vp = NULL;
        int i;
        for (i = 0; i < NBUCKET; i++) {
            gtile_t **pp;
            for (pp = &c->b[i]; *pp; pp = &(*pp)->next) {
                gtile_t *t = *pp;
                if (t == keep || t->pins) continue;
                if (!victim || t->last_use < victim->last_use) { victim = t; vp = pp; }
            }
        }
        if (!victim) break;
        *vp = victim->next;
        c->bytes -= victim->bytes;
        c->ntiles--;
        tile_destroy(victim);
    }
}

gtile_t *gtile_get(gcache_t *c, int map, int level, uint32_t ix, uint32_t iy)
{
    uint64_t key = SM_KEY(0, g_depth(level), ix, iy);
    unsigned bi = bucket(map, level, key);
    gtile_t *t;
    uint8_t *raw;
    size_t len;
    for (t = c->b[bi]; t; t = t->next)
        if (t->key == key && t->level == level && t->map == map) {
            t->last_use = ++c->tick;
            if (!t->raw) return NULL;            /* known: nothing there */
            t->pins++;
            return t;
        }
    t = (gtile_t *)calloc(1, sizeof(gtile_t));
    if (!t) return NULL;
    t->map = map; t->level = level; t->key = key;
    raw = smap_read(map, level ? SMB_G1 : SMB_G0, key, &len);
    if (raw && parse(t, raw, len) != 0) {
        navlog("route: graph square %d/%u,%u is damaged", level, ix, iy);
        free(raw);
        raw = NULL;
    }
    t->raw = raw;
    t->bytes = sizeof(gtile_t) + (raw ? len : 0);
    t->last_use = ++c->tick;
    t->next = c->b[bi];
    c->b[bi] = t;
    c->bytes += t->bytes;
    c->ntiles++;
    evict(c, t);
    if (!raw) return NULL;
    t->pins = 1;
    return t;
}

void gtile_unpin(gtile_t *t) { if (t && t->pins > 0) t->pins--; }

const char *gtile_str(const gtile_t *t, uint32_t off) { return off < t->h.str_bytes ? t->str + off : ""; }

typedef struct { const uint8_t *p, *e; } rd_t;
static uint64_t rd_varint(rd_t *r)
{
    uint64_t v = 0;
    int s = 0;
    while (r->p < r->e) {
        uint8_t ch = *r->p++;
        v |= (uint64_t)(ch & 0x7F) << s;
        if (!(ch & 0x80)) return v;
        s += 7;
        if (s > 63) break;
    }
    return 0;
}
static int64_t rd_zz(rd_t *r) { uint64_t v = rd_varint(r); return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }

/* the points of every edge of a G0 square, decoded once */
static int decode_points(gtile_t *t)
{
    uint32_t e, total = 0;
    int64_t x0 = sm_x0(G0_DEPTH, SM_KEY_IX(t->key)), y0 = sm_x0(G0_DEPTH, SM_KEY_IY(t->key));
    for (e = 0; e < t->h.nedges; e++) total += t->edges[e].npts;
    t->pts = (int32_t *)malloc((size_t)(total ? total : 1) * 2 * sizeof(int32_t));
    t->pts0 = (uint32_t *)malloc((size_t)(t->h.nedges ? t->h.nedges : 1) * sizeof(uint32_t));
    if (!t->pts || !t->pts0) { free(t->pts); free(t->pts0); t->pts = NULL; t->pts0 = NULL; return -1; }
    total = 0;
    for (e = 0; e < t->h.nedges; e++) {
        const sm_edge_t *ed = &t->edges[e];
        rd_t r;
        int64_t x, y;
        uint32_t k;
        t->pts0[e] = total;
        r.p = t->geom + ed->geom; r.e = t->geom + t->h.geom_bytes;
        x = x0 + rd_zz(&r); y = y0 + rd_zz(&r);
        for (k = 0; k < ed->npts; k++) {
            if (k) { x += rd_zz(&r); y += rd_zz(&r); }
            t->pts[2 * (total + k)] = (int32_t)x;
            t->pts[2 * (total + k) + 1] = (int32_t)y;
        }
        total += ed->npts;
    }
    t->bytes += (size_t)total * 8 + (size_t)t->h.nedges * 4;
    return 0;
}

const int32_t *gtile_edge_points(gtile_t *t, uint32_t e, int *n)
{
    if (t->level || e >= t->h.nedges) { *n = 0; return NULL; }
    if (!t->pts && decode_points(t) != 0) { *n = 0; return NULL; }
    *n = t->edges[e].npts;
    return t->pts + 2 * t->pts0[e];
}

/* ------------------------------------------------------------ the shared cache */

static gcache_t *g_shared;
static pthread_mutex_t g_shmx = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------ open */

#define TGRID_DEPTH 10
static inline uint32_t tgrid_cell(int32_t x, int32_t y)
{
    return (sm_index(TGRID_DEPTH, y) << TGRID_DEPTH) | sm_index(TGRID_DEPTH, x);
}

static int cmp_tcell(const void *a, const void *b)
{
    const nav_tcell_t *x = (const nav_tcell_t *)a, *y = (const nav_tcell_t *)b;
    if (x->cell != y->cell) return x->cell < y->cell ? -1 : 1;
    return x->town < y->town ? -1 : x->town > y->town;
}

static const char *g_tstr_sort;
static pthread_mutex_t g_sort_mx = PTHREAD_MUTEX_INITIALIZER;

static int tok_cmp_str(const char *a, const char *b)
{
    for (;;) {
        unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
        int ea = (ca == 0 || ca == ' ' || ca == SM_NAME_SEP);
        int eb = (cb == 0 || cb == ' ' || cb == SM_NAME_SEP);
        if (ea && eb) return 0;
        if (ea) return -1;
        if (eb) return 1;
        if (ca != cb) return ca < cb ? -1 : 1;
        a++; b++;
    }
}

static int cmp_ttok(const void *a, const void *b)
{
    const nav_ttok_t *x = (const nav_ttok_t *)a, *y = (const nav_ttok_t *)b;
    int c = tok_cmp_str(g_tstr_sort + x->off, g_tstr_sort + y->off);
    if (c) return c;
    return x->town < y->town ? -1 : x->town > y->town;
}

static void build_town_index(navdb_t *db, size_t str_len)
{
    uint32_t i, cap = 0;
    if (!db->towns || !db->ntowns) return;
    db->tgrid = (nav_tcell_t *)malloc((size_t)db->ntowns * sizeof(nav_tcell_t));
    if (db->tgrid) {
        for (i = 0; i < db->ntowns; i++) {
            db->tgrid[i].cell = tgrid_cell(db->towns[i].x, db->towns[i].y);
            db->tgrid[i].town = i;
        }
        qsort(db->tgrid, db->ntowns, sizeof(nav_tcell_t), cmp_tcell);
    }
    cap = db->ntowns ? db->ntowns : 1;
    db->ttok = (nav_ttok_t *)malloc((size_t)cap * sizeof(nav_ttok_t));
    if (!db->ttok) return;
    for (i = 0; i < db->ntowns; i++) {
        uint32_t off = db->towns[i].norm;
        const char *p;
        if (off >= str_len) continue;
        p = db->tstr + off;
        while (*p && (size_t)(p - db->tstr) < str_len) {
            while (*p == ' ' || *p == SM_NAME_SEP) p++;
            if (!*p || (size_t)(p - db->tstr) >= str_len) break;
            if (db->nttok == cap) {
                uint32_t nc = cap ? cap * 2 : 1024;
                nav_ttok_t *nt = (nav_ttok_t *)realloc(db->ttok, (size_t)nc * sizeof(nav_ttok_t));
                if (!nt) break;
                db->ttok = nt; cap = nc;
            }
            db->ttok[db->nttok].off = (uint32_t)(p - db->tstr);
            db->ttok[db->nttok].town = i;
            db->nttok++;
            while (*p && *p != ' ' && *p != SM_NAME_SEP && (size_t)(p - db->tstr) < str_len) p++;
        }
    }
    if (db->nttok) {
        nav_ttok_t *nt = (nav_ttok_t *)realloc(db->ttok, (size_t)db->nttok * sizeof(nav_ttok_t));
        if (nt) db->ttok = nt;
    } else {
        free(db->ttok); db->ttok = NULL;
    }
    if (db->nttok > 1) {
        pthread_mutex_lock(&g_sort_mx);
        g_tstr_sort = db->tstr;
        qsort(db->ttok, db->nttok, sizeof(nav_ttok_t), cmp_ttok);
        pthread_mutex_unlock(&g_sort_mx);
    }
}

int navdb_open(navdb_t *db, int map)
{
    size_t len;
    int r;
    memset(db, 0, sizeof(*db));
    db->map = map;
    pthread_mutex_lock(&g_shmx);
    if (!g_shared) g_shared = gcache_new(8u << 20);
    pthread_mutex_unlock(&g_shmx);
    db->townblock = smap_read(map, SMB_TOWNS, 0, &len);
    if (db->townblock && len >= 4) {
        memcpy(&db->ntowns, db->townblock, 4);
        if (4 + (size_t)db->ntowns * sizeof(sm_town_t) <= len) {
            size_t hdr = 4 + (size_t)db->ntowns * sizeof(sm_town_t);
            db->towns = (const sm_town_t *)(db->townblock + 4);
            db->tstr = (const char *)(db->townblock + hdr);
            build_town_index(db, len - hdr);
        } else db->ntowns = 0;
    }
    /* speed cameras of every region */
    for (r = 0; r < smap_nregions(map); r++) {
        uint8_t *b = smap_read_region(map, r, SMB_CAMS, 0, &len);
        uint32_t n, k;
        if (!b) continue;
        memcpy(&n, b, 4);
        if (4 + (size_t)n * sizeof(sm_cam_t) <= len && n) {
            nav_cam_t *nc = (nav_cam_t *)realloc(db->cams, (db->h.ncams + n) * sizeof(nav_cam_t));
            if (nc) {
                const sm_cam_t *c = (const sm_cam_t *)(b + 4);
                db->cams = nc;
                for (k = 0; k < n; k++) {
                    nav_cam_t *o = &db->cams[db->h.ncams++];
                    o->x = c[k].x; o->y = c[k].y; o->maxspeed = c[k].maxspeed; o->dir = c[k].dir; o->pad = 0;
                }
            }
        }
        free(b);
    }
    /* border portals of the map (G1 nodes inside its bbox) */
    {
        uint8_t *b = smap_read(map, SMB_PORTALS, 0, &len);
        if (b && len >= 4) {
            uint32_t n;
            memcpy(&n, b, 4);
            if (4 + (size_t)n * sizeof(sm_portal_t) <= len && n) {
                db->portals = (sm_portal_t *)malloc((size_t)n * sizeof(sm_portal_t));
                if (db->portals) {
                    memcpy(db->portals, b + 4, (size_t)n * sizeof(sm_portal_t));
                    db->nportals = n;
                }
            }
        }
        free(b);
    }
    navlog("nav: %s: %u towns, %u speed cameras, %u portals", smap_info(map)->name, db->ntowns, db->h.ncams, db->nportals);
    return 0;
}

void navdb_close(navdb_t *db)
{
    free(db->townblock);
    free(db->tgrid);
    free(db->ttok);
    free(db->cams);
    free(db->portals);
    memset(db, 0, sizeof(*db));
}

/* ------------------------------------------------------------ nearest road */

static double angdiff(double a, double b)
{
    double d = fmod(fabs(a - b), 360.0);
    return d > 180.0 ? 360.0 - d : d;
}

int navdb_nearest_c(gcache_t *c, const navdb_t *db, double x, double y, double max_m, double heading,
                    int need_name, nav_snap_t *out)
{
    double mpm = nav_m_per_mg(y), r = max_m / mpm, best = 1e30;
    uint32_t ix0, iy0, ix1, iy1, ix, iy;
    int found = 0;
    g_square_of(0, (int32_t)(x - r), (int32_t)(y - r), &ix0, &iy0);
    g_square_of(0, (int32_t)(x + r), (int32_t)(y + r), &ix1, &iy1);
    for (iy = iy0; iy <= iy1; iy++) for (ix = ix0; ix <= ix1; ix++) {
        gtile_t *t = gtile_get(c, db->map, 0, ix, iy);
        uint32_t e;
        if (!t) continue;
        for (e = 0; e < t->h.nedges; e++) {
            const sm_edge_t *s = &t->edges[e];
            const int32_t *pts;
            int n, k;
            double along = 0;
            if (need_name == 1 && !s->name) continue;
            if (need_name == 2 && (s->cls == RC_PEDESTRIAN || (s->flags & SEF_ISOLATED))) continue;
            pts = gtile_edge_points(t, e, &n);
            if (!pts) continue;
            for (k = 0; k + 1 < n; k++) {
                const int32_t *p = pts + 2 * k;
                double ax = p[0], ay = p[1], bx = p[2], by = p[3];
                double vx = bx - ax, vy = by - ay, l2 = vx * vx + vy * vy, tt = 0, px, py, d, cost, dir;
                if (fabs(ax - x) > r + fabs(vx) && fabs(bx - x) > r + fabs(vx)) { along += sqrt(l2) * mpm; continue; }
                if (l2 > 0) {
                    tt = ((x - ax) * vx + (y - ay) * vy) / l2;
                    if (tt < 0) tt = 0;
                    if (tt > 1) tt = 1;
                }
                px = ax + tt * vx;
                py = ay + tt * vy;
                d = sqrt((x - px) * (x - px) + (y - py) * (y - py)) * mpm;
                dir = fmod(atan2(vx, vy) * 180.0 / M_PI + 360.0, 360.0);
                cost = d;
                if (heading >= 0 && l2 > 0) {
                    double a = angdiff(dir, heading);
                    if (!(s->flags & (SEF_ONEWAY | SEF_ONEWAYREV))) a = a > 90 ? 180 - a : a;
                    else if (s->flags & SEF_ONEWAYREV) a = 180 - a;
                    cost += a / 90.0 * 25.0;          /* 90 deg off = 25 m worse */
                }
                if (d <= max_m && cost < best) {
                    char nb[96];
                    best = cost;
                    out->edge = H_MAKE(db->map, 0, ix, iy, e);
                    {
                        uint64_t ak = t->nb[SM_REF_SLOT(s->a)], bk = t->nb[SM_REF_SLOT(s->b)];
                        out->a = H_MAKE(db->map, 0, SM_KEY_IX(ak), SM_KEY_IY(ak), SM_REF_IDX(s->a));
                        out->b = H_MAKE(db->map, 0, SM_KEY_IX(bk), SM_KEY_IY(bk), SM_REF_IDX(s->b));
                    }
                    out->piece = k;
                    out->t = tt;
                    out->px = px; out->py = py;
                    out->dist_m = d;
                    out->along_m = along + sqrt(l2) * tt * mpm;
                    out->dir_deg = dir;
                    out->len_m = s->len_m;
                    out->cls = s->cls; out->flags = s->flags; out->maxspeed = s->maxspeed; out->npts = n;
                    snprintf(out->name, sizeof(out->name), "%s", navdb_name(db->map, gtile_str(t, s->name), nb, sizeof(nb)));
                    found = 1;
                }
                along += sqrt(l2) * mpm;
            }
        }
        gtile_unpin(t);
    }
    return found ? 0 : -1;
}

int navdb_nearest(const navdb_t *db, double x, double y, double max_m, double heading, int need_name, nav_snap_t *out)
{
    int rc;
    if (!g_shared) return -1;
    pthread_mutex_lock(&g_shmx);
    rc = navdb_nearest_c(g_shared, db, x, y, max_m, heading, need_name, out);
    pthread_mutex_unlock(&g_shmx);
    return rc;
}

/* ------------------------------------------------------------ search */

typedef struct { nav_hit_t h; double score; } scored_t;

static int cmp_scored(const void *a, const void *b)
{
    double x = ((const scored_t *)a)->score, y = ((const scored_t *)b)->score;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void add_hit(scored_t *res, int *n, int cap, const nav_hit_t *h, double score)
{
    int i, worst = 0;
    for (i = 0; i < *n; i++) {
        if (res[i].h.kind == h->kind && fabs(res[i].h.dist_m - h->dist_m) < 400.0 &&
            strcmp(res[i].h.title, h->title) == 0 && strcmp(res[i].h.sub, h->sub) == 0) {
            if (score > res[i].score) { res[i].h = *h; res[i].score = score; }
            return;
        }
    }
    if (*n < cap) { res[*n].h = *h; res[*n].score = score; (*n)++; return; }
    for (i = 1; i < cap; i++) if (res[i].score < res[worst].score) worst = i;
    if (score > res[worst].score) { res[worst].h = *h; res[worst].score = score; }
}

static int house_cmp(const char *num, const char *q)
{
    char a[32];
    nav_normalize(num, a, sizeof(a));
    if (strcmp(a, q) == 0) return 2;
    if (strncmp(a, q, strlen(q)) == 0) return 1;
    return 0;
}

/* any of the 0x1F-separated keys matches */
static int keys_match(const char *keys, const char *q)
{
    char one[256];
    const char *p = keys;
    while (p && *p) {
        const char *e = strchr(p, SM_NAME_SEP);
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l >= sizeof(one)) l = sizeof(one) - 1;
        memcpy(one, p, l); one[l] = 0;
        if (nav_words_match(one, q)) return 1;
        p = e ? e + 1 : NULL;
    }
    return 0;
}
static int keys_prefix(const char *keys, const char *q)
{
    const char *p = keys;
    size_t ql = strlen(q);
    while (p && *p) {
        if (!strncmp(p, q, ql)) return 1;
        p = strchr(p, SM_NAME_SEP);
        if (p) p++;
    }
    return 0;
}

/* LRU cache of towns' street blocks */
#define STREET_CACHE 16
#define STREET_CACHE_BYTES (4u << 20)
static struct { int map; uint32_t town; uint8_t *b; size_t len; unsigned used; } g_sc[STREET_CACHE];
static size_t g_sc_bytes;
static unsigned g_sc_clock;
static pthread_mutex_t g_smx = PTHREAD_MUTEX_INITIALIZER;

static const uint8_t *streets_of(const navdb_t *db, uint32_t town, uint32_t *ns, uint32_t *nh,
                                 const sm_street_t **st, const sm_house_t **hs, const char **str)
{
    int i, slot = 0;
    for (i = 0; i < STREET_CACHE; i++)
        if (g_sc[i].b && g_sc[i].map == db->map && g_sc[i].town == town) break;
    if (i == STREET_CACHE) {
        size_t len = 0;
        uint8_t *b = smap_read_region(db->map, db->towns[town].region, SMB_STREETS, town, &len);
        if (!b || len < 8) { free(b); return NULL; }
        {
            uint32_t a, bb;
            memcpy(&a, b, 4); memcpy(&bb, b + 4, 4);
            if (8 + (size_t)a * sizeof(sm_street_t) + (size_t)bb * sizeof(sm_house_t) > len) {
                free(b); return NULL;
            }
        }
        for (;;) {
            slot = -1;
            for (i = 0; i < STREET_CACHE; i++)
                if (!g_sc[i].b) { slot = i; break; }
            if (slot < 0) {
                slot = 0;
                for (i = 1; i < STREET_CACHE; i++)
                    if (g_sc[i].used < g_sc[slot].used) slot = i;
            }
            if (!g_sc[slot].b || g_sc_bytes + len <= STREET_CACHE_BYTES) break;
            g_sc_bytes -= g_sc[slot].len;
            free(g_sc[slot].b); g_sc[slot].b = NULL;
            g_sc[slot].len = 0; g_sc[slot].map = -1; g_sc[slot].town = 0;
        }
        if (g_sc[slot].b) { g_sc_bytes -= g_sc[slot].len; free(g_sc[slot].b); }
        g_sc[slot].map = db->map; g_sc[slot].town = town;
        g_sc[slot].b = b; g_sc[slot].len = len;
        g_sc_bytes += len;
        i = slot;
    }
    g_sc[i].used = ++g_sc_clock;
    memcpy(ns, g_sc[i].b, 4); memcpy(nh, g_sc[i].b + 4, 4);
    *st = (const sm_street_t *)(g_sc[i].b + 8);
    *hs = (const sm_house_t *)(g_sc[i].b + 8 + (size_t)*ns * sizeof(sm_street_t));
    *str = (const char *)(g_sc[i].b + 8 + (size_t)*ns * sizeof(sm_street_t) + (size_t)*nh * sizeof(sm_house_t));
    return g_sc[i].b;
}

#define MAX_STOWNS 12
#define MAX_NAMED_TOWNS 24

/* compare token in tstr against query word w of length wl (prefix) */
static int tok_prefix_cmp(const char *tok, const char *w, size_t wl)
{
    size_t i;
    for (i = 0; i < wl; i++) {
        unsigned char ct = (unsigned char)tok[i];
        if (ct == 0 || ct == ' ' || ct == SM_NAME_SEP) return -1;
        if (ct != (unsigned char)w[i]) return ct < (unsigned char)w[i] ? -1 : 1;
    }
    return 0;
}

static void ttok_prefix_range(const navdb_t *db, const char *w, size_t wl, uint32_t *out_lo, uint32_t *out_hi)
{
    uint32_t lo = 0, hi = db->nttok, a, b;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (tok_prefix_cmp(db->tstr + db->ttok[m].off, w, wl) < 0) lo = m + 1;
        else hi = m;
    }
    a = lo; hi = db->nttok;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (tok_prefix_cmp(db->tstr + db->ttok[m].off, w, wl) <= 0) lo = m + 1;
        else hi = m;
    }
    b = lo;
    *out_lo = a; *out_hi = b;
}

static uint32_t tgrid_lower(const navdb_t *db, uint32_t cell)
{
    uint32_t lo = 0, hi = db->ntowns;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (db->tgrid[m].cell < cell) lo = m + 1;
        else hi = m;
    }
    return lo;
}


/* ------------------------------------------------------------ global name index
 * Optional blocks in index.smi (SMB_SIDX/SMB_SENT). The local search above
 * remains untouched; this only adds streets and POIs whose names match away
 * from the car/map. Only the token buckets of the query words and the name
 * pages of the resulting candidate ids are read. */
#define INDEX_CAND 4096

static int town_near(const navdb_t *db, double x, double y);

static int idx_u32_cmp(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static const char *idx_str(const char *pool, size_t cap, uint32_t off)
{
    if (off >= cap || !memchr(pool + off, 0, cap - off)) return NULL;
    return pool + off;
}

/* append up to cap ids of one query word from one token bucket */
static int index_word_ids(const navdb_t *db, const char *word, uint32_t *out, int cap)
{
    uint32_t bucket = nav_token_bucket(word);
    size_t len = 0, str_start, wl = strlen(word);
    uint8_t *b;
    sm_sidx_hdr_t h;
    const sm_stok_t *st;
    const uint32_t *ids;
    const char *pool;
    int pass, n = 0;
    uint32_t t;
    if (!bucket || cap <= 0) return 0;
    b = smap_read(db->map, SMB_SIDX, bucket, &len);
    if (!b) return 0;
    if (len < sizeof(h)) goto done;
    memcpy(&h, b, sizeof(h));
    if (h.ntok > (len - sizeof(h)) / sizeof(sm_stok_t)) goto done;
    st = (const sm_stok_t *)(b + sizeof(h));
    str_start = sizeof(h) + (size_t)h.ntok * sizeof(sm_stok_t);
    if (h.nids > (len - str_start) / sizeof(uint32_t)) goto done;
    ids = (const uint32_t *)(b + str_start);
    str_start += (size_t)h.nids * sizeof(uint32_t);
    if (h.str_bytes > len - str_start) goto done;
    pool = (const char *)(b + str_start);
    for (pass = 0; pass < 2; pass++) {
        for (t = 0; t < h.ntok; t++) {
            const char *tok;
            uint32_t j;
            if (st[t].id0 > h.nids || st[t].nids > h.nids - st[t].id0) continue;
            tok = idx_str(pool, h.str_bytes, st[t].token);
            if (!tok) continue;
            if (strncmp(tok, word, wl) != 0) continue;
            if ((pass == 0) != (tok[wl] == 0)) continue;   /* exact matches first */
            for (j = 0; j < st[t].nids && n < cap; j++) out[n++] = ids[st[t].id0 + j];
            if (n == cap) goto done;
        }
    }
done:
    free(b);
    return n;
}

static int index_candidates(const navdb_t *db, const char *words, uint32_t *out, int cap)
{
    struct { const char *p; size_t l; } wd[64];
    const char *w = words;
    int n = 0, nw = 0, i, j;
    /* Longer words are usually the selective part of a street name; putting
     * them first keeps the common word of a long query from filling cap. */
    while (*w && nw < (int)(sizeof(wd) / sizeof(wd[0]))) {
        const char *e = strchr(w, ' ');
        size_t wl = e ? (size_t)(e - w) : strlen(w);
        char one[256];
        if (wl >= 3 && wl < sizeof(one)) {
            memcpy(one, w, wl); one[wl] = 0;
            if (!nav_is_stopword(one)) { wd[nw].p = w; wd[nw].l = wl; nw++; }
        }
        if (!e) break;
        w = e + 1;
    }
    for (i = 1; i < nw; i++) {
        for (j = i; j > 0 && wd[j].l > wd[j - 1].l; j--) {
            const char *tp = wd[j].p; size_t tl = wd[j].l;
            wd[j].p = wd[j - 1].p; wd[j].l = wd[j - 1].l;
            wd[j - 1].p = tp; wd[j - 1].l = tl;
        }
    }
    for (i = 0; i < nw && n < cap; i++) {
        char one[256];
        memcpy(one, wd[i].p, wd[i].l); one[wd[i].l] = 0;
        n += index_word_ids(db, one, out + n, cap - n);
    }
    if (n > 1) {
        int k = 1;
        qsort(out, (size_t)n, sizeof(*out), idx_u32_cmp);
        for (i = 1; i < n; i++) if (out[i] != out[k - 1]) out[k++] = out[i];
        n = k;
    }
    return n;
}

/* street name + town name, any pair of language variants */
static int index_combined_match(const char *sn, const char *tn, const char *words)
{
    char one[512];
    const char *pp = sn;
    while (pp && *pp) {
        const char *e = strchr(pp, SM_NAME_SEP);
        size_t l = e ? (size_t)(e - pp) : strlen(pp);
        const char *tp = tn;
        while (tp && *tp) {
            const char *te = strchr(tp, SM_NAME_SEP);
            size_t tl = te ? (size_t)(te - tp) : strlen(tp);
            snprintf(one, sizeof(one), "%.*s %.*s", (int)l, pp, (int)tl, tp);
            if (nav_words_match(one, words)) return 1;
            tp = te ? te + 1 : NULL;
        }
        pp = e ? e + 1 : NULL;
    }
    return 0;
}

/* search the optional global index of one map */
static int search_index_scored(const navdb_t *db, const char *words, double refx, double refy,
                               scored_t *res, int cap, int nres)
{
    uint32_t *cand, curpage = 0xFFFFFFFFu;
    uint8_t *b = NULL;
    char nb[128];
    size_t blen = 0;
    int nc, i, page_ok = 0;
    double mpm = nav_m_per_mg(refy);
    if (!words[0] || cap <= 0) return nres;
    cand = (uint32_t *)malloc(INDEX_CAND * sizeof(*cand));
    if (!cand) return nres;
    nc = index_candidates(db, words, cand, INDEX_CAND);
    for (i = 0; i < nc; i++) {
        uint32_t id = cand[i], page = id / SM_SENT_PER_PAGE;
        sm_sent_hdr_t h;
        const sm_sent_t *r;
        const char *pool, *name, *norm, *sn;
        size_t start;
        int k, ok = 0, base, tn = -1;
        nav_hit_t hit;
        double d, dx, dy;
        if (page != curpage) {
            free(b); b = NULL; blen = 0; page_ok = 0; curpage = page;
            b = smap_read(db->map, SMB_SENT, page, &blen);
            if (b && blen >= sizeof(h)) {
                memcpy(&h, b, sizeof(h));
                start = sizeof(h) + (size_t)h.n * sizeof(sm_sent_t);
                if (h.n <= (blen - sizeof(h)) / sizeof(sm_sent_t) && h.str_bytes <= blen - start) {
                    pool = (const char *)(b + start);
                    page_ok = 1;
                }
            }
        }
        if (!page_ok) continue;
        memcpy(&h, b, sizeof(h));
        k = (int)(id % SM_SENT_PER_PAGE);
        if (k >= (int)h.n) continue;
        r = (const sm_sent_t *)(b + sizeof(h)) + k;
        pool = (const char *)(b + sizeof(h) + (size_t)h.n * sizeof(sm_sent_t));
        name = idx_str(pool, h.str_bytes, r->name);
        norm = idx_str(pool, h.str_bytes, r->norm);
        if (!name || !norm) continue;
        sn = norm;
        memset(&hit, 0, sizeof(hit));
        dx = ((double)r->x - refx) * mpm;
        dy = ((double)r->y - refy) * mpm;
        d = sqrt(dx * dx + dy * dy);
        if (r->kind == 0) {
            const sm_town_t *t;
            if (r->town >= db->ntowns) continue;
            t = &db->towns[r->town];
            if (keys_match(sn, words)) {
                base = 2.5;
                ok = 1;
            } else if (index_combined_match(sn, db->tstr + t->norm, words)) {
                base = 2.0;
                ok = 1;
            }
            if (!ok) continue;
            base += t->size * 0.3;
            hit.kind = 1;
            snprintf(hit.title, sizeof(hit.title), "%s", navdb_name(db->map, name, nb, sizeof(nb)));
            navdb_name(db->map, db->tstr + t->name, hit.sub, sizeof(hit.sub));
            hit.x = r->x; hit.y = r->y; hit.dist_m = d;
            add_hit(res, &nres, cap, &hit, base - log10(1.0 + d / 1000.0));
        } else if (r->kind == 1) {
            tn = town_near(db, r->x, r->y);
            if (keys_match(sn, words)) { base = 2.2; ok = 1; }
            else if (tn >= 0 && index_combined_match(sn, db->tstr + db->towns[tn].norm, words)) {
                base = 2.1; ok = 1;
            }
            if (!ok) continue;
            hit.kind = 3; hit.cls = r->cls;
            navdb_name(db->map, name, hit.title, sizeof(hit.title));
            if (tn >= 0) navdb_name(db->map, db->tstr + db->towns[tn].name, hit.sub, sizeof(hit.sub));
            hit.x = r->x; hit.y = r->y; hit.dist_m = d;
            add_hit(res, &nres, cap, &hit, base - log10(1.0 + d / 1000.0));
        }
    }
    free(b);
    free(cand);
    return nres;
}

static int search_map_scored(const navdb_t *db, const char *query, double refx, double refy, scored_t *res, int cap)
{
    char q[256], words[256], num[32], nb[128];
    int nres = 0, i, nst = 0, nne = 0, nnamed = 0, has_long = 0;
    uint32_t stowns[MAX_NAMED_TOWNS + MAX_STOWNS], near_towns[MAX_STOWNS];
    uint32_t named_towns[MAX_NAMED_TOWNS];
    double named_score[MAX_NAMED_TOWNS], near_dist[MAX_STOWNS];
    const char *p;
    double mpm = nav_m_per_mg(refy);
    uint8_t *seen;

    if (!db->towns || cap <= 0) return 0;
    nav_normalize(query, q, sizeof(q));
    words[0] = num[0] = '\0';
    for (p = q; *p;) {                      /* the last word, when it starts with a digit and is not
                                             * the only one: a house number ("40 лет победы 12");
                                             * digits elsewhere belong to the name ("40 лет победы") */
        const char *e = strchr(p, ' ');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (!e && p != q && *p >= '0' && *p <= '9' && l < sizeof(num)) {
            memcpy(num, p, l);
            num[l] = '\0';
        } else {
            size_t used = strlen(words), take;
            if (used && used + 1 < sizeof(words)) words[used++] = ' ';
            take = l < sizeof(words) - used - 1 ? l : sizeof(words) - used - 1;
            memcpy(words + used, p, take); words[used + take] = '\0';
            if (l >= 3) has_long = 1;
        }
        if (!e) break;
        p = e + 1;
    }
    if (!words[0]) return 0;
    seen = (uint8_t *)calloc((size_t)((db->ntowns + 7) / 8) + 1, 1);
    if (!seen) return 0;

    /* Binary search towns by normalized word prefix; keep top MAX_NAMED_TOWNS
     * for street lookup and MAX_STOWNS nearest towns via spatial grid. */
    if (db->ttok && db->nttok) {
        const char *w = words;
        while (*w) {
            const char *we = strchr(w, ' ');
            size_t wl = we ? (size_t)(we - w) : strlen(w);
            if (wl && (!has_long || wl >= 3)) {
                uint32_t lo, hi, idx;
                ttok_prefix_range(db, w, wl, &lo, &hi);
                for (idx = lo; idx < hi; idx++) {
                    uint32_t k = db->ttok[idx].town;
                    const sm_town_t *t;
                    const char *norm;
                    double d;
                    int named = 0;
                    if (seen[k >> 3] & (1u << (k & 7))) continue;
                    seen[k >> 3] |= (uint8_t)(1u << (k & 7));
                    t = &db->towns[k];
                    norm = db->tstr + t->norm;
                    d = sqrt(((double)t->x - refx) * ((double)t->x - refx) + ((double)t->y - refy) * ((double)t->y - refy)) * mpm;
                    if (!num[0] && keys_match(norm, words)) {
                        nav_hit_t h;
                        memset(&h, 0, sizeof(h));
                        h.kind = 0;
                        snprintf(h.title, sizeof(h.title), "%s", navdb_name(db->map, db->tstr + t->name, nb, sizeof(nb)));
                        h.x = t->x; h.y = t->y; h.dist_m = d;
                        add_hit(res, &nres, cap, &h, 3.0 + t->size * 0.7 + (keys_prefix(norm, words) ? 1.0 : 0.0) - log10(1.0 + d / 1000.0));
                    }
                    if (!t->nstreets) continue;
                    {
                        const char *ww = words;
                        while (*ww && !named) {
                            const char *wwe = strchr(ww, ' ');
                            char one[64];
                            size_t l = wwe ? (size_t)(wwe - ww) : strlen(ww);
                            if (l >= 3 && l < sizeof(one)) {
                                memcpy(one, ww, l); one[l] = 0;
                                if (keys_prefix(norm, one)) named = 1;
                            }
                            ww = wwe ? wwe + 1 : ww + l;
                        }
                    }
                    if (named) {
                        double sc = t->size * 0.7 - log10(1.0 + d / 1000.0);
                        if (nnamed < MAX_NAMED_TOWNS) {
                            named_towns[nnamed] = k; named_score[nnamed] = sc; nnamed++;
                        } else {
                            int worst = 0, j;
                            for (j = 1; j < nnamed; j++) if (named_score[j] < named_score[worst]) worst = j;
                            if (sc > named_score[worst]) { named_towns[worst] = k; named_score[worst] = sc; }
                        }
                    }
                }
            }
            w = we ? we + 1 : w + wl;
        }
    }
    if (db->tgrid) {
        uint32_t cx = sm_index(TGRID_DEPTH, (int64_t)refx), cy = sm_index(TGRID_DEPTH, (int64_t)refy);
        uint32_t max_c = (1u << TGRID_DEPTH) - 1;
        int dx, dy;
        for (dy = -1; dy <= 1; dy++) for (dx = -1; dx <= 1; dx++) {
            int32_t nx = (int32_t)cx + dx, ny = (int32_t)cy + dy;
            uint32_t cell, pos;
            if (nx < 0 || ny < 0 || (uint32_t)nx > max_c || (uint32_t)ny > max_c) continue;
            cell = ((uint32_t)ny << TGRID_DEPTH) | (uint32_t)nx;
            for (pos = tgrid_lower(db, cell); pos < db->ntowns && db->tgrid[pos].cell == cell; pos++) {
                uint32_t k = db->tgrid[pos].town;
                const sm_town_t *t = &db->towns[k];
                double d;
                int skip = 0, j;
                if (!t->nstreets) continue;
                for (j = 0; j < nnamed; j++) if (named_towns[j] == k) { skip = 1; break; }
                if (skip) continue;
                d = sqrt(((double)t->x - refx) * ((double)t->x - refx) + ((double)t->y - refy) * ((double)t->y - refy)) * mpm;
                if (d > 40000.0) continue;
                if (nne < MAX_STOWNS) { near_towns[nne] = k; near_dist[nne] = d; nne++; }
                else {
                    int worst = 0;
                    for (j = 1; j < nne; j++) if (near_dist[j] > near_dist[worst]) worst = j;
                    if (d < near_dist[worst]) { near_towns[worst] = k; near_dist[worst] = d; }
                }
            }
        }
    }
    free(seen);
    for (i = 0; i < nnamed; i++) stowns[nst++] = named_towns[i];
    for (i = 0; i < nne; i++) stowns[nst++] = near_towns[i];
    /* streets and house numbers of those towns */
    pthread_mutex_lock(&g_smx);
    for (i = 0; i < nst; i++) {
        const sm_town_t *t = &db->towns[stowns[i]];
        uint32_t ns, nh, s;
        const sm_street_t *st;
        const sm_house_t *hs;
        const char *str, *tnorm = db->tstr + t->norm;
        char tname[96];
        navdb_name(db->map, db->tstr + t->name, tname, sizeof(tname));
        if (!streets_of(db, stowns[i], &ns, &nh, &st, &hs, &str)) continue;
        for (s = 0; s < ns; s++) {
            const char *sn = str + st[s].norm;
            double d, base;
            nav_hit_t h;
            if (!keys_match(sn, words)) {
                /* "street town": street words + town words together */
                char one[256];
                const char *pp = sn;
                int ok = 0;
                while (pp && *pp && !ok) {
                    const char *e = strchr(pp, SM_NAME_SEP);
                    size_t l = e ? (size_t)(e - pp) : strlen(pp);
                    const char *tp = tnorm;
                    while (tp && *tp && !ok) {
                        const char *te = strchr(tp, SM_NAME_SEP);
                        size_t tl = te ? (size_t)(te - tp) : strlen(tp);
                        snprintf(one, sizeof(one), "%.*s %.*s", (int)l, pp, (int)tl, tp);
                        if (nav_words_match(one, words)) ok = 1;
                        tp = te ? te + 1 : NULL;
                    }
                    pp = e ? e + 1 : NULL;
                }
                if (!ok) continue;
                base = 2.0;
            } else base = 2.5;
            base += t->size * 0.3;
            memset(&h, 0, sizeof(h));
            snprintf(h.sub, sizeof(h.sub), "%.*s", (int)sizeof(h.sub) - 1, tname);
            if (num[0] && keys_match(sn, q)) {      /* the number is part of the street name */
                d = sqrt(((double)st[s].x - refx) * ((double)st[s].x - refx) + ((double)st[s].y - refy) * ((double)st[s].y - refy)) * mpm;
                h.kind = 1;
                snprintf(h.title, sizeof(h.title), "%s", navdb_name(db->map, str + st[s].name, nb, sizeof(nb)));
                h.x = st[s].x; h.y = st[s].y; h.dist_m = d;
                add_hit(res, &nres, cap, &h, base + 0.5 - log10(1.0 + d / 1000.0));
            }
            if (num[0]) {
                uint32_t j;
                for (j = 0; j < st[s].nhouse && st[s].house0 + j < nh; j++) {
                    const sm_house_t *hh = &hs[st[s].house0 + j];
                    int m = house_cmp(str + hh->num, num);
                    if (!m) continue;
                    d = sqrt(((double)hh->x - refx) * ((double)hh->x - refx) + ((double)hh->y - refy) * ((double)hh->y - refy)) * mpm;
                    h.kind = 2;
                    snprintf(h.title, sizeof(h.title), "%s %s", navdb_name(db->map, str + st[s].name, nb, sizeof(nb)), str + hh->num);
                    h.x = hh->x; h.y = hh->y; h.dist_m = d;
                    add_hit(res, &nres, cap, &h, base + 1.0 + m - log10(1.0 + d / 1000.0));
                }
            } else {
                d = sqrt(((double)st[s].x - refx) * ((double)st[s].x - refx) + ((double)st[s].y - refy) * ((double)st[s].y - refy)) * mpm;
                h.kind = 1;
                snprintf(h.title, sizeof(h.title), "%s", navdb_name(db->map, str + st[s].name, nb, sizeof(nb)));
                h.x = st[s].x; h.y = st[s].y; h.dist_m = d;
                add_hit(res, &nres, cap, &h, base - log10(1.0 + d / 1000.0));
            }
        }
    }
    pthread_mutex_unlock(&g_smx);
    if (!num[0]) {                          /* POIs by name, nearby */
        nav_hit_t ph[10];
        int np = navdb_poi_search(db, -1, words, refx, refy, 30000.0, ph, 10);
        for (i = 0; i < np; i++) add_hit(res, &nres, cap, &ph[i], 2.2 - log10(1.0 + ph[i].dist_m / 1000.0));
    }
    if (!num[0]) nres = search_index_scored(db, words, refx, refy, res, cap, nres);
    return nres;
}

static int output_scored(scored_t *res, int nres, nav_hit_t *out, int max)
{
    int i;
    qsort(res, (size_t)nres, sizeof(scored_t), cmp_scored);
    if (nres > max) nres = max;
    for (i = 0; i < nres; i++) out[i] = res[i].h;
    return nres;
}

static int town_near(const navdb_t *db, double x, double y);
static int town_near(const navdb_t *db, double x, double y)
{
    static const double reach[4] = { 2500, 4000, 8000, 20000 };
    uint32_t i;
    int best = -1;
    double bs = 1e30, mpm = nav_m_per_mg(y);
    if (db->tgrid) {
        uint32_t cx = sm_index(TGRID_DEPTH, (int64_t)x), cy = sm_index(TGRID_DEPTH, (int64_t)y);
        uint32_t max_c = (1u << TGRID_DEPTH) - 1;
        int dx, dy;
        for (dy = -2; dy <= 2; dy++) for (dx = -2; dx <= 2; dx++) {
            int32_t nx = (int32_t)cx + dx, ny = (int32_t)cy + dy;
            uint32_t cell, pos;
            if (nx < 0 || ny < 0 || (uint32_t)nx > max_c || (uint32_t)ny > max_c) continue;
            cell = ((uint32_t)ny << TGRID_DEPTH) | (uint32_t)nx;
            for (pos = tgrid_lower(db, cell); pos < db->ntowns && db->tgrid[pos].cell == cell; pos++) {
                uint32_t k = db->tgrid[pos].town;
                double ddx, ddy, s;
                if (db->towns[k].pad) continue;
                ddx = ((double)db->towns[k].x - x) * mpm;
                ddy = ((double)db->towns[k].y - y) * mpm;
                s = sqrt(ddx * ddx + ddy * ddy) / reach[db->towns[k].size & 3];
                if (s < bs) { bs = s; best = (int)k; }
            }
        }
        return bs < 4.0 ? best : -1;
    }
    for (i = 0; i < db->ntowns; i++) {
        double dx = ((double)db->towns[i].x - x) * mpm, dy = ((double)db->towns[i].y - y) * mpm;
        double s = sqrt(dx * dx + dy * dy) / reach[db->towns[i].size & 3];
        if (db->towns[i].pad) continue;                      /* districts: not for the address line */
        if (s < bs) { bs = s; best = (int)i; }
    }
    return bs < 4.0 ? best : -1;
}


/* ------------------------------------------------------------ POIs */

/* the POI blocks of the last regions used */
#define POI_CACHE 16
#define POI_CACHE_BYTES (4u << 20)
static struct { int map, r; uint8_t *b; size_t len; unsigned used; } g_pc[POI_CACHE];
static size_t g_pc_bytes;
static unsigned g_pc_clock;
static pthread_mutex_t g_pmx = PTHREAD_MUTEX_INITIALIZER;

static const sm_poi_t *pois_of(int map, int r, uint32_t *n, const char **str)
{
    int i, slot = 0;
    for (i = 0; i < POI_CACHE; i++) if (g_pc[i].b && g_pc[i].map == map && g_pc[i].r == r) break;
    if (i == POI_CACHE) {
        size_t len = 0;
        uint8_t *b;
        b = smap_read_region(map, r, SMB_POI, 0, &len);
        if (!b || len < 4) { free(b); return NULL; }
        for (;;) {
            slot = -1;
            for (i = 0; i < POI_CACHE; i++) if (!g_pc[i].b) { slot = i; break; }
            if (slot < 0) {
                slot = 0;
                for (i = 1; i < POI_CACHE; i++) if (g_pc[i].used < g_pc[slot].used) slot = i;
            }
            if (!g_pc[slot].b || g_pc_bytes + len <= POI_CACHE_BYTES) break;
            g_pc_bytes -= g_pc[slot].len;
            free(g_pc[slot].b); g_pc[slot].b = NULL;
            g_pc[slot].len = 0; g_pc[slot].map = -1; g_pc[slot].r = -1;
        }
        if (g_pc[slot].b) { g_pc_bytes -= g_pc[slot].len; free(g_pc[slot].b); }
        g_pc[slot].map = map; g_pc[slot].r = r; g_pc[slot].b = b; g_pc[slot].len = len;
        g_pc_bytes += len;
        i = slot;
    }
    g_pc[i].used = ++g_pc_clock;
    memcpy(n, g_pc[i].b, 4);
    if (4 + (size_t)*n * sizeof(sm_poi_t) > g_pc[i].len) return NULL;
    *str = (const char *)(g_pc[i].b + 4 + (size_t)*n * sizeof(sm_poi_t));
    return (const sm_poi_t *)(g_pc[i].b + 4);
}

/* any part of a 0x1F-separated name has the (normalized) words */
static int name_has_words(const char *name, const char *words)
{
    char part[160], norm[256];
    const char *p = name;
    while (p && *p) {
        const char *e = strchr(p, SM_NAME_SEP);
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l >= sizeof(part)) l = sizeof(part) - 1;
        memcpy(part, p, l); part[l] = 0;
        nav_normalize(part, norm, sizeof(norm));
        if (norm[0] && nav_words_match(norm, words)) return 1;
        p = e ? e + 1 : NULL;
    }
    return 0;
}

static double box_dist_m(const int32_t *bb, double x, double y, double mpm)
{
    double dx = x < bb[0] ? bb[0] - x : x > bb[2] ? x - bb[2] : 0;
    double dy = y < bb[1] ? bb[1] - y : y > bb[3] ? y - bb[3] : 0;
    return sqrt(dx * dx + dy * dy) * mpm;
}

int navdb_poi_search(const navdb_t *db, int cls, const char *words, double refx, double refy,
                     double max_m, nav_hit_t *out, int max)
{
    int nr = smap_nregions(db->map), i, n = 0, *ord;
    double *rd, mpm = nav_m_per_mg(refy);
    char nb[128];
    if (max <= 0 || nr <= 0) return 0;
    ord = (int *)malloc((size_t)nr * sizeof(int));
    rd = (double *)malloc((size_t)nr * sizeof(double));
    if (!ord || !rd) { free(ord); free(rd); return 0; }
    for (i = 0; i < nr; i++) {                  /* regions, nearest first (insertion sort: few) */
        const sm_region_t *r = smap_region(db->map, i);
        double d = r ? box_dist_m(r->bbox, refx, refy, mpm) : 1e30;
        int j = i;
        while (j > 0 && rd[j - 1] > d) { rd[j] = rd[j - 1]; ord[j] = ord[j - 1]; j--; }
        rd[j] = d; ord[j] = i;
    }
    pthread_mutex_lock(&g_pmx);
    for (i = 0; i < nr; i++) {
        uint32_t np, k;
        const char *str;
        const sm_poi_t *p;
        if (rd[i] > max_m) break;
        if (n == max && rd[i] > out[n - 1].dist_m) break;       /* nothing nearer there */
        if (!(p = pois_of(db->map, ord[i], &np, &str))) continue;
        for (k = 0; k < np; k++) {
            double dx, dy, d;
            int j;
            if (cls >= 0 && p[k].cls != cls) continue;
            dx = ((double)p[k].x - refx) * mpm; dy = ((double)p[k].y - refy) * mpm;
            d = sqrt(dx * dx + dy * dy);
            if (d > max_m || (n == max && d >= out[n - 1].dist_m)) continue;
            if (words && (!str[p[k].name] || !name_has_words(str + p[k].name, words))) continue;
            j = n < max ? n++ : n - 1;          /* insert sorted by distance */
            while (j > 0 && out[j - 1].dist_m > d) { out[j] = out[j - 1]; j--; }
            memset(&out[j], 0, sizeof(out[j]));
            out[j].kind = 3;
            out[j].cls = p[k].cls;
            snprintf(out[j].title, sizeof(out[j].title), "%s", navdb_name(db->map, str + p[k].name, nb, sizeof(nb)));
            out[j].x = p[k].x; out[j].y = p[k].y; out[j].dist_m = d;
        }
    }
    pthread_mutex_unlock(&g_pmx);
    free(ord); free(rd);
    /* the town of each, for the second line */
    for (i = 0; i < n; i++) {
        int t = town_near(db, out[i].x, out[i].y);
        if (t >= 0) navdb_name(db->map, db->tstr + db->towns[t].name, out[i].sub, sizeof(out[i].sub));
    }
    return n;
}

void navdb_describe(const navdb_t *db, double x, double y, char *title, size_t tcap, char *sub, size_t scap)
{
    nav_snap_t sn;
    double mpm = nav_m_per_mg(y), bestd = 35.0 / mpm;
    int town;
    char nb[128];
    title[0] = sub[0] = '\0';
    if (!db->towns) return;
    town = town_near(db, x, y);
    if (town >= 0 && db->towns[town].nstreets) {          /* the nearest house number of that town */
        uint32_t ns, nh, s, j;
        const sm_street_t *st;
        const sm_house_t *hs;
        const char *str;
        pthread_mutex_lock(&g_smx);
        if (streets_of(db, (uint32_t)town, &ns, &nh, &st, &hs, &str)) {
            int bh = -1, bs = -1;
            for (s = 0; s < ns; s++) for (j = 0; j < st[s].nhouse && st[s].house0 + j < nh; j++) {
                const sm_house_t *h = &hs[st[s].house0 + j];
                double dx = h->x - x, dy = h->y - y, d;
                if (fabs(dx) > bestd || fabs(dy) > bestd) continue;
                d = sqrt(dx * dx + dy * dy);
                if (d < bestd) { bestd = d; bh = (int)(st[s].house0 + j); bs = (int)s; }
            }
            if (bh >= 0) snprintf(title, tcap, "%s %s", navdb_name(db->map, str + st[bs].name, nb, sizeof(nb)), str + hs[bh].num);
        }
        pthread_mutex_unlock(&g_smx);
    }
    if (!title[0] && navdb_nearest(db, x, y, 80.0, -1, 1, &sn) == 0) snprintf(title, tcap, "%s", sn.name);
    if (town >= 0) {
        navdb_name(db->map, db->tstr + db->towns[town].name, nb, sizeof(nb));
        if (title[0]) snprintf(sub, scap, "%s", nb);
        else snprintf(title, tcap, "%s", nb);
    }
    {   /* a named POI right there: its name first, the address below */
        nav_hit_t ph;
        if (navdb_poi_search(db, -1, NULL, x, y, 25.0, &ph, 1) == 1 && ph.title[0]) {
            char addr[160];
            if (title[0] && sub[0]) snprintf(addr, sizeof(addr), "%s, %s", title, sub);
            else snprintf(addr, sizeof(addr), "%s", title);
            snprintf(title, tcap, "%s", ph.title);
            snprintf(sub, scap, "%s", addr);
        }
    }
}

/* ------------------------------------------------------------ cross-map portals */

static navdb_t *g_list;
static int      g_nlist;

void navdb_set_list(navdb_t *dbs, int n) { g_list = dbs; g_nlist = n; }

/* search every opened map and merge the results by the same score */
int navdb_search_all(const char *query, double refx, double refy, nav_hit_t *out, int max)
{
    scored_t *res, *one;
    int cap = max * 3, nres = 0, k, n1, i;
    if (max <= 0) return 0;
    res = (scored_t *)malloc((size_t)cap * sizeof(scored_t));
    one = (scored_t *)malloc((size_t)cap * sizeof(scored_t));
    if (!res || !one) { free(res); free(one); return 0; }
    for (k = 0; k < g_nlist; k++) {
        n1 = search_map_scored(&g_list[k], query, refx, refy, one, cap);
        for (i = 0; i < n1; i++) add_hit(res, &nres, cap, &one[i].h, one[i].score);
    }
    free(one);
    nres = output_scored(res, nres, out, max);
    free(res);
    return nres;
}
int navdb_count(void) { return g_nlist; }
navdb_t *navdb_at(int i) { return i >= 0 && i < g_nlist ? &g_list[i] : NULL; }

#define PL_BUCKET 65536
typedef struct { nid_t key; uint8_t n; nid_t to[8]; } plink_t;
static plink_t *g_pl;

static plink_t *pl_slot(nid_t h)
{
    uint64_t k = h | (1ULL << 62);
    size_t i = (size_t)((h * 0x9E3779B97F4A7C15ULL) >> 20) & (PL_BUCKET - 1);
    while (g_pl[i].key && g_pl[i].key != k) i = (i + 1) & (PL_BUCKET - 1);
    if (!g_pl[i].key) g_pl[i].key = k;
    return &g_pl[i];
}

typedef struct { int32_t x, y; int map, uno; uint64_t key; uint32_t idx; } pent_t;

static int cmp_pent(const void *a, const void *b)
{
    const pent_t *p = (const pent_t *)a, *q = (const pent_t *)b;
    if (p->x != q->x) return p->x < q->x ? -1 : 1;
    if (p->y != q->y) return p->y < q->y ? -1 : 1;
    return p->map < q->map ? -1 : p->map > q->map;
}

int navdb_link_portals(void)
{
    size_t total = 0, n = 0, i, j;
    int nd = navdb_count(), k, links = 0;
    pent_t *arr;
    if (nd < 2) return 0;
    for (k = 0; k < nd; k++) total += navdb_at(k)->nportals;
    if (!total) return 0;
    if (!g_pl) g_pl = (plink_t *)calloc(PL_BUCKET, sizeof(plink_t));
    if (!g_pl) return 0;
    memset(g_pl, 0, PL_BUCKET * sizeof(plink_t));
    arr = (pent_t *)malloc(total * sizeof(pent_t));
    if (!arr) return 0;
    for (k = 0; k < nd; k++) {
        const navdb_t *db = navdb_at(k);
        uint32_t q;
        for (q = 0; q < db->nportals; q++) {
            const sm_portal_t *p = &db->portals[q];
            arr[n].x = p->x; arr[n].y = p->y; arr[n].map = db->map; arr[n].uno = db->unofficial;
            arr[n].key = p->key; arr[n].idx = p->idx; n++;
        }
    }
    qsort(arr, n, sizeof(pent_t), cmp_pent);
    for (i = 0; i < n; ) {
        for (j = i + 1; j < n && arr[j].x == arr[i].x && arr[j].y == arr[i].y; j++) { }
        if (j - i >= 2) {
            size_t a, b;
            int has_off = 0;
            for (a = i; a < j; a++) if (!arr[a].uno) has_off = 1;
            for (a = i; a < j; a++) for (b = i; b < j; b++) {
                nid_t ha, hb;
                plink_t *sl;
                int q, dup = 0;
                if (a == b || arr[a].map == arr[b].map) continue;
                if (has_off && (arr[a].uno || arr[b].uno)) continue;   /* the official map wins */
                ha = H_MAKE(arr[a].map, 1, SM_KEY_IX(arr[a].key), SM_KEY_IY(arr[a].key), arr[a].idx);
                hb = H_MAKE(arr[b].map, 1, SM_KEY_IX(arr[b].key), SM_KEY_IY(arr[b].key), arr[b].idx);
                sl = pl_slot(ha);
                for (q = 0; q < sl->n; q++) if (sl->to[q] == hb) dup = 1;
                if (!dup && sl->n < 8) { sl->to[sl->n++] = hb; links++; }
            }
        }
        i = j;
    }
    free(arr);
    return links;
}

int navdb_portal_links(nid_t h, nid_t *out, int max)
{
    uint64_t k = h | (1ULL << 62);
    size_t i;
    int n, q;
    if (!g_pl || max <= 0) return 0;
    i = (size_t)((h * 0x9E3779B97F4A7C15ULL) >> 20) & (PL_BUCKET - 1);
    while (g_pl[i].key && g_pl[i].key != k) i = (i + 1) & (PL_BUCKET - 1);
    if (!g_pl[i].key) return 0;
    n = g_pl[i].n < max ? g_pl[i].n : max;
    for (q = 0; q < n; q++) out[q] = g_pl[i].to[q];
    return n;
}

void navdb_shutdown(void)
{
    int i;
    pthread_mutex_lock(&g_shmx);
    gcache_free(g_shared);
    g_shared = NULL;
    pthread_mutex_unlock(&g_shmx);
    free(g_pl);
    g_pl = NULL;
    g_list = NULL;
    g_nlist = 0;
    pthread_mutex_lock(&g_smx);
    for (i = 0; i < STREET_CACHE; i++) {
        free(g_sc[i].b);
        memset(&g_sc[i], 0, sizeof(g_sc[i]));
        g_sc[i].map = -1;
    }
    g_sc_bytes = 0;
    pthread_mutex_unlock(&g_smx);
    pthread_mutex_lock(&g_pmx);
    for (i = 0; i < POI_CACHE; i++) {
        free(g_pc[i].b);
        memset(&g_pc[i], 0, sizeof(g_pc[i]));
        g_pc[i].map = g_pc[i].r = -1;
    }
    g_pc_bytes = 0;
    pthread_mutex_unlock(&g_pmx);
}
