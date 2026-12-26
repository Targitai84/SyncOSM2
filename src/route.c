/*
 * route.c -- routing on the graph squares of a SyncOSM 2.0 map, turn
 * instructions, progress.
 *
 * Cost = travel time (g_route_shortest: metres, yards and tracks dearer): edge length / speed of its road class (or 90% of its
 * maxspeed). One-way roads are followed, turn restrictions apply at their
 * via node, pedestrian ways only at the very end.
 *
 * Two levels: near the start and the destination (ROUTE_NEAR_M) the search
 * uses every road (G0); further away it rides the main-road graph (G1),
 * whose edges are whole chains of main roads. Afterwards the G1 edges are
 * opened into their G0 edges, so the line and the instructions are the same
 * as for a plain search. Short routes use G0 only.
 */

#include "route.h"
#include "smap.h"
#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/time.h>

double g_route_speed[RC_COUNT] = {
    110, /* motorway */   90, /* trunk */      70, /* primary */   60, /* secondary */
     50, /* tertiary */   30, /* residential */ 35, /* unclassified */ 15, /* service */
     50, /* ramp */       20, /* track good */  8, /* track bad */  0, /* pedestrian */
     15, /* ferry */      15  /* living street */
};

#define HEUR_KMH      130.0
#define ROUTE_NEAR_M  12000.0      /* every road within this of start / destination */
#define ROUTE_LONG_M  (3 * ROUTE_NEAR_M)
#define DEST_NEAR_M   3000.0       /* private / destination-only roads: only this close to an end */
#define MAX_VISITED   4000000

size_t g_route_cache_mb = 48;
static gcache_t *g_rc;             /* the route worker's squares */

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

int g_route_shortest;       /* 0 the fastest way (time), 1 the shortest (metres) */
int g_route_avoid_toll;     /* 1: avoid toll roads (a strong penalty, still used if no other way) */
#define TOLL_AVOID_FACTOR 50.0  /* toll edges cost this much more when avoiding them */

static double edge_speed_ms(int cls, int maxspeed, int flags);

/* the "speed" the search divides lengths by: real speed for the fastest way;
 * for the shortest 1 m/s, a bit less on yards and tracks (a shortcut through
 * them saves little and costs a lot) */
static double cost_speed(int cls, int maxspeed, int flags)
{
    double v;
    if (!g_route_shortest) v = edge_speed_ms(cls, maxspeed, flags);
    else switch (cls) {
    case RC_SERVICE: case RC_LIVING: v = 1.0 / 1.5; break;
    case RC_TRACK_GOOD: v = 0.5; break;
    case RC_TRACK_BAD: v = 1.0 / 3.0; break;
    default: v = 1.0; break;
    }
    /* avoiding toll: make the edge much "slower" so the search routes round it */
    if (g_route_avoid_toll && (flags & SEF_TOLL)) v /= TOLL_AVOID_FACTOR;
    return v;
}

static double edge_speed_ms(int cls, int maxspeed, int flags)
{
    double v = g_route_speed[cls < RC_COUNT ? cls : RC_UNCLASSIFIED];
    if (maxspeed > 0) {
        double m = maxspeed * 0.9;
        if (m < v * 1.4) v = m;
    }
    if (flags & SEF_BADSURF) v *= SM_BADSURF_FACTOR;
    if (v < 3) v = 3;
    return v / 3.6;
}

static int dir_ok(int flags, int rev) { return rev ? !(flags & SEF_ONEWAY) : !(flags & SEF_ONEWAYREV); }

static double wrap180(double a)
{
    while (a > 180) a -= 360;
    while (a <= -180) a += 360;
    return a;
}

/* ------------------------------------------------------------ handles */

static nid_t ref_handle(const gtile_t *t, uint32_t ref)
{
    uint64_t k = t->nb[SM_REF_SLOT(ref)];
    return H_MAKE(t->map, t->level, SM_KEY_IX(k), SM_KEY_IY(k), SM_REF_IDX(ref));
}

static gtile_t *tile_of(nid_t h) { return gtile_get(g_rc, H_MAP(h), H_LEVEL(h), H_IX(h), H_IY(h)); }

static int node_xy(nid_t h, double *x, double *y)
{
    gtile_t *t = tile_of(h);
    if (!t) return -1;
    if (H_IDX(h) >= t->h.nnodes) { gtile_unpin(t); return -1; }
    *x = t->nodes[H_IDX(h)].x;
    *y = t->nodes[H_IDX(h)].y;
    gtile_unpin(t);
    return 0;
}

/* G0 node <-> G1 node */
static nid_t up_handle(const gtile_t *t0, uint32_t idx)
{
    uint32_t ix, iy;
    if (t0->nodes[idx].g1 == SM_NONE) return NID_NONE;
    g_square_of(1, t0->nodes[idx].x, t0->nodes[idx].y, &ix, &iy);
    return H_MAKE(t0->map, 1, ix, iy, t0->nodes[idx].g1);
}
static nid_t down_handle(const gtile_t *t1, uint32_t idx)
{
    uint32_t r = t1->nodes[idx].g1;
    uint64_t k;
    if (SM_REF_SLOT(r) >= t1->h.ng0) return NID_NONE;
    k = t1->g0[SM_REF_SLOT(r)];
    return H_MAKE(t1->map, 0, SM_KEY_IX(k), SM_KEY_IY(k), SM_REF_IDX(r));
}

/* ------------------------------------------------------------ workspace: visited nodes only */

enum { V_START = 0, V_G0, V_G1, V_SWITCH };
typedef struct {
    nid_t    key;                  /* NID_NONE: empty */
    nid_t    pred;
    eid_t    via;                  /* edge used to arrive (handle of the edge in pred's square) */
    float    g;
    uint8_t  kind, dir, closed, pad;
} vis_t;
static vis_t  *g_vis;
static size_t  g_viscap, g_nvis;


static size_t vis_slot(nid_t k)
{
    size_t i = (size_t)((k * 0x9E3779B97F4A7C15ULL) >> 20) & (g_viscap - 1);
    while (g_vis[i].key != NID_NONE && g_vis[i].key != k) i = (i + 1) & (g_viscap - 1);
    return i;
}

static int vis_grow(void)
{
    size_t oc = g_viscap, i;
    vis_t *old = g_vis;
    size_t nc = oc ? oc * 2 : (1u << 16);
    g_vis = (vis_t *)malloc(nc * sizeof(vis_t));
    if (!g_vis) { g_vis = old; return -1; }
    for (i = 0; i < nc; i++) g_vis[i].key = NID_NONE;
    g_viscap = nc;
    for (i = 0; i < oc; i++) if (old[i].key != NID_NONE) g_vis[vis_slot(old[i].key)] = old[i];
    free(old);
    return 0;
}

/* the entry of a node (created on first use); NULL when out of memory */
static vis_t *vis_get(nid_t k, int *isnew)
{
    size_t i;
    if ((g_nvis + 1) * 2 > g_viscap && vis_grow() != 0) return NULL;   /* entry pointers taken before are stale now */
    i = vis_slot(k);
    *isnew = g_vis[i].key == NID_NONE;
    if (*isnew) {
        memset(&g_vis[i], 0, sizeof(vis_t));
        g_vis[i].key = k;
        g_nvis++;
    }
    return &g_vis[i];
}

static void vis_reset(void)
{
    size_t i;
    if (g_viscap > (1u << 20)) { free(g_vis); g_vis = NULL; g_viscap = 0; }   /* give big tables back */
    if (!g_vis) vis_grow();
    for (i = 0; i < g_viscap; i++) g_vis[i].key = NID_NONE;
    g_nvis = 0;
}

/* heap of node keys (keys survive a table rehash, slots do not) */
typedef struct { float f; nid_t k; } hent_t;
static hent_t *g_hp;
static size_t  g_nhp, g_hpcap;

void route_reset(void)
{
    if (g_rc) { gcache_free(g_rc); g_rc = NULL; }
    if (g_viscap > (1u << 20)) { free(g_vis); g_vis = NULL; g_viscap = 0; }
    g_nvis = 0;
    free(g_hp); g_hp = NULL; g_nhp = 0; g_hpcap = 0;
}

static int heap_push(float f, nid_t k)
{
    size_t i;
    if (g_nhp == g_hpcap) {
        size_t nc = g_hpcap ? g_hpcap * 2 : 65536;
        hent_t *n = (hent_t *)realloc(g_hp, nc * sizeof(hent_t));
        if (!n) return -1;
        g_hp = n;
        g_hpcap = nc;
    }
    i = g_nhp++;
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (g_hp[p].f <= f) break;
        g_hp[i] = g_hp[p];
        i = p;
    }
    g_hp[i].f = f;
    g_hp[i].k = k;
    return 0;
}

static hent_t heap_pop(void)
{
    hent_t top = g_hp[0], last = g_hp[--g_nhp];
    size_t i = 0;
    for (;;) {
        size_t c = 2 * i + 1;
        if (c >= g_nhp) break;
        if (c + 1 < g_nhp && g_hp[c + 1].f < g_hp[c].f) c++;
        if (g_hp[c].f >= last.f) break;
        g_hp[i] = g_hp[c];
        i = c;
    }
    if (g_nhp) g_hp[i] = last;
    return top;
}

/* ------------------------------------------------------------- polyline */

typedef struct {
    double *pts, *cum_m, *cum_s;
    int n, cap;
} poly_t;

static int poly_add(poly_t *p, double x, double y, double speed_ms, double mpm)
{
    if (p->n == p->cap) {
        int cap = p->cap ? p->cap * 2 : 1024;
        double *a = (double *)realloc(p->pts, (size_t)cap * 2 * sizeof(double));
        double *b, *c;
        if (!a) return -1;
        p->pts = a;
        b = (double *)realloc(p->cum_m, (size_t)cap * sizeof(double));
        if (!b) return -1;
        p->cum_m = b;
        c = (double *)realloc(p->cum_s, (size_t)cap * sizeof(double));
        if (!c) return -1;
        p->cum_s = c;
        p->cap = cap;
    }
    if (p->n > 0) {
        double dx = x - p->pts[2 * (p->n - 1)], dy = y - p->pts[2 * (p->n - 1) + 1];
        double d = sqrt(dx * dx + dy * dy) * mpm;
        if (d < 0.05) return 0;                 /* duplicate point */
        p->cum_m[p->n] = p->cum_m[p->n - 1] + d;
        p->cum_s[p->n] = p->cum_s[p->n - 1] + d / speed_ms;
    } else {
        p->cum_m[0] = 0;
        p->cum_s[0] = 0;
    }
    p->pts[2 * p->n] = x;
    p->pts[2 * p->n + 1] = y;
    p->n++;
    return 0;
}


/* ------------------------------------------------------------ maneuvers */

/* bearing of the route around point j: back (dir -1) or forward (+1), ~20 m */
static double route_bearing(const poly_t *p, int j, int dir)
{
    int k = j;
    double x0 = p->pts[2 * j], y0 = p->pts[2 * j + 1];
    for (;;) {
        int nk = k + dir;
        if (nk < 0 || nk >= p->n) break;
        k = nk;
        if (fabs(p->cum_m[k] - p->cum_m[j]) >= 20.0) break;
    }
    if (k == j) return 0;
    if (dir < 0) return fmod(atan2(x0 - p->pts[2 * k], y0 - p->pts[2 * k + 1]) * 180 / M_PI + 360, 360);
    return fmod(atan2(p->pts[2 * k] - x0, p->pts[2 * k + 1] - y0) * 180 / M_PI + 360, 360);
}

static int class_rank(int c)
{
    switch (c) {
    case RC_MOTORWAY: return 0;
    case RC_TRUNK: return 1;
    case RC_PRIMARY: case RC_RAMP: return 2;
    case RC_SECONDARY: return 3;
    case RC_TERTIARY: return 4;
    case RC_RESIDENTIAL: case RC_UNCLASSIFIED: return 5;
    case RC_SERVICE: return 6;
    default: return 7;
    }
}


static int add_mv(route_t *r, int *cap, int type, int exit_no, int pt, double at, double ang, const char *street)
{
    maneuver_t *m;
    if (r->nmv == *cap) {
        int nc = *cap ? *cap * 2 : 64;
        maneuver_t *nm = (maneuver_t *)realloc(r->mv, (size_t)nc * sizeof(maneuver_t));
        if (!nm) return -1;
        r->mv = nm;
        *cap = nc;
    }
    m = &r->mv[r->nmv++];
    m->type = type;
    m->exit_no = exit_no;
    m->pt = pt;
    m->at_m = at;
    m->angle = ang;
    snprintf(m->street, sizeof(m->street), "%s", street ? street : "");
    m->lanes[0] = '\0';
    m->lanes_mask = 0;
    return 0;
}

/* does lane token tok ("left", "slight_right", "through", ...) suit maneuver type t */
static int lane_fits(const char *tok, size_t len, int t, int strict)
{
#define IS(s) (len == sizeof(s) - 1 && !strncmp(tok, s, len))
    int through = len == 0 || IS("through") || IS("none");
    switch (t) {
    case MV_LEFT:        return IS("left") || (!strict && (IS("sharp_left") || IS("slight_left")));
    case MV_SHARP_LEFT:  return IS("sharp_left") || (!strict && IS("left"));
    case MV_SLIGHT_LEFT: return IS("slight_left") || (!strict && IS("left"));
    case MV_KEEP_LEFT:   return IS("slight_left") || (!strict && (IS("left") || through));
    case MV_RIGHT:       return IS("right") || (!strict && (IS("sharp_right") || IS("slight_right")));
    case MV_SHARP_RIGHT: return IS("sharp_right") || (!strict && IS("right"));
    case MV_SLIGHT_RIGHT:return IS("slight_right") || (!strict && IS("right"));
    case MV_KEEP_RIGHT:  return IS("slight_right") || (!strict && (IS("right") || through));
    case MV_UTURN:       return IS("reverse") || (!strict && IS("left"));
    case MV_STRAIGHT:    return through;
    default:             return 0;
    }
#undef IS
}

/* lanes that fit: first the exact direction, else the near ones; for "keep"
 * at a fork with only through lanes, the left / right-most of them */
static unsigned lanes_mask_for(const char *lanes, int t)
{
    unsigned m = 0;
    int strict;
    for (strict = 1; strict >= 0 && !m; strict--) {
        const char *p = lanes;
        int lane = 0;
        while (*p && lane < 16) {
            const char *e = strchr(p, '|'), *q = p;
            if (!e) e = p + strlen(p);
            while (q <= e) {               /* tokens of one lane, ';' separated */
                const char *te = q;
                while (te < e && *te != ';') te++;
                if (lane_fits(q, (size_t)(te - q), t, strict)) m |= 1u << lane;
                q = te + 1;
            }
            lane++;
            p = *e ? e + 1 : e;
        }
        if (!strict && m && (t == MV_KEEP_LEFT || t == MV_KEEP_RIGHT)) {
            /* only through lanes fit loosely: take the outer one on that side */
            int k, first = -1, last = -1;
            for (k = 0; k < 16; k++) if (m & (1u << k)) { if (first < 0) first = k; last = k; }
            m = 1u << (t == MV_KEEP_LEFT ? first : last);
        }
    }
    return m;
}


/* ------------------------------------------------------------ path elements */

typedef struct {
    int      map;                  /* smap index of the map holding the edge */
    uint32_t ix, iy, e;            /* G0 edge: its square and index there */
    int      dir;                  /* 1: driven b -> a */
    int      pt;                   /* index in the polyline of the node it starts at */
    nid_t    from, to;             /* the nodes it is driven from / to */
    int      cls, flags, maxspeed;
    float    len;
    char     name[96];
    char     lanes[64];            /* OSM turn:lanes for the driving direction */
} elem_t;

/* fills an element from its edge; 0 ok */
static int elem_fill(int map, elem_t *el, uint32_t ix, uint32_t iy, uint32_t e, int dir)
{
    gtile_t *t = gtile_get(g_rc, map, 0, ix, iy);
    const sm_edge_t *s;
    char nb[96];
    if (!t) return -1;
    if (e >= t->h.nedges) { gtile_unpin(t); return -1; }
    s = &t->edges[e];
    memset(el, 0, sizeof(*el));
    el->map = map; el->ix = ix; el->iy = iy; el->e = e; el->dir = dir;
    el->from = ref_handle(t, dir ? s->b : s->a);
    el->to = ref_handle(t, dir ? s->a : s->b);
    el->cls = s->cls; el->flags = s->flags; el->maxspeed = s->maxspeed; el->len = s->len_m;
    snprintf(el->name, sizeof(el->name), "%s", navdb_name(map, gtile_str(t, s->name), nb, sizeof(nb)));
    if (s->lanes && s->lanes <= t->h.nlanes) {
        const sm_lanes_t *l = &t->lanes[s->lanes - 1];
        snprintf(el->lanes, sizeof(el->lanes), "%s", gtile_str(t, dir ? l->bwd : l->fwd));
    }
    gtile_unpin(t);
    return 0;
}

/* points k0..k1 of an element's edge (inclusive, either direction) into the polyline */
static void poly_edge_range(poly_t *p, const elem_t *el, int k0, int k1, double mpm)
{
    gtile_t *t = gtile_get(g_rc, el->map, 0, el->ix, el->iy);
    double v = edge_speed_ms(el->cls, el->maxspeed, el->flags);
    const int32_t *pts;
    int n, k, step = k1 >= k0 ? 1 : -1;
    if (!t) return;
    pts = gtile_edge_points(t, el->e, &n);
    if (pts && k0 >= 0 && k1 >= 0 && k0 < n && k1 < n)
        for (k = k0;; k += step) {
            poly_add(p, pts[2 * k], pts[2 * k + 1], v, mpm);
            if (k == k1) break;
        }
    gtile_unpin(t);
}

static int elem_npts(const elem_t *el)
{
    gtile_t *t = gtile_get(g_rc, el->map, 0, el->ix, el->iy);
    int n = 0;
    if (t) { if (el->e < t->h.nedges) n = t->edges[el->e].npts; gtile_unpin(t); }
    return n;
}

/* ------------------------------------------------------------ junctions */

typedef struct { double bear; int cls, rb, allowed; } alt_t;
#define MAX_ALT 16

/* bearing of edge e of square t leaving its end `from_b` (0: a, 1: b), first ~20 m */
static double edge_bearing_from(gtile_t *t, uint32_t e, int from_b)
{
    const int32_t *pts;
    int n, k;
    double mpm, dist = 0, px, py;
    const int32_t *c0, *c;
    pts = gtile_edge_points(t, e, &n);
    if (!pts || n < 2) return 0;
    c0 = pts + 2 * (from_b ? n - 1 : 0);
    mpm = nav_m_per_mg(c0[1]); px = c0[0]; py = c0[1];
    c = c0;
    for (k = 1; k < n; k++) {
        c = pts + 2 * (from_b ? n - 1 - k : k);
        dist += sqrt((c[0] - px) * (c[0] - px) + (c[1] - py) * (c[1] - py)) * mpm;
        px = c[0]; py = c[1];
        if (dist >= 20.0) break;
    }
    return fmod(atan2(c[0] - c0[0], c[1] - c0[1]) * 180 / M_PI + 360, 360);
}

/* the other roads at the node where el[i] starts (not el[i-1], not el[i]) */
static int junction_alts(const elem_t *el, int i, alt_t *alt, int *out_rb)
{
    nid_t v = el[i].from;
    gtile_t *t = tile_of(v);
    uint32_t vi, k, end;
    int n = 0, skip_in = 0, skip_out = 0;
    *out_rb = (el[i].flags & SEF_ROUNDABOUT) != 0;
    if (!t) return 0;
    vi = H_IDX(v);
    if (vi >= t->h.nnodes) { gtile_unpin(t); return 0; }
    end = vi + 1 < t->h.nnodes ? t->nodes[vi + 1].adj0 : t->h.nadj;
    for (k = t->nodes[vi].adj0; k < end; k++) {
        uint32_t e = t->adj[k] >> 1;
        int isb = (int)(t->adj[k] & 1);
        const sm_edge_t *s = &t->edges[e];
        nid_t other = ref_handle(t, isb ? s->a : s->b);
        if (!skip_out && other == el[i].to && fabsf(s->len_m - el[i].len) < 0.5f) { skip_out = 1; continue; }
        if (!skip_in && other == el[i - 1].from && fabsf(s->len_m - el[i - 1].len) < 0.5f) { skip_in = 1; continue; }
        if (n >= MAX_ALT) break;
        alt[n].allowed = dir_ok(s->flags, isb) && s->cls != RC_PEDESTRIAN;
        alt[n].cls = s->cls;
        alt[n].rb = (s->flags & SEF_ROUNDABOUT) != 0;
        alt[n].bear = edge_bearing_from(t, e, isb);
        n++;
    }
    gtile_unpin(t);
    return n;
}

static const char *elem_name(const elem_t *el, int i, int n)
{
    int k;
    for (k = i; k < n && k < i + 6; k++) if (el[k].name[0]) return el[k].name;
    return "";
}

/* lanes of the road into the maneuver at element i (the last piece before
 * the node, or one before it when that piece is short) */
static void mv_lanes(maneuver_t *m, const elem_t *el, int i)
{
    int k;
    double back = 0;
    if (m->type == MV_ROUNDABOUT || m->type == MV_ARRIVE) return;
    for (k = i - 1; k >= 0 && k >= i - 3 && back < 150.0; k--) {
        if (el[k].lanes[0]) {
            snprintf(m->lanes, sizeof(m->lanes), "%s", el[k].lanes);
            m->lanes_mask = lanes_mask_for(el[k].lanes, m->type);
            return;
        }
        back += el[k].len;
    }
}

static void build_maneuvers(route_t *r, const poly_t *p, const elem_t *el, int n)
{
    int i, cap = 0;
    alt_t alt[MAX_ALT];
    for (i = 1; i < n; i++) {
        const elem_t *in = &el[i - 1], *out = &el[i];
        int j = el[i].pt, alts = 0, fork_left = 0, fork_right = 0, na, out_rb, k;
        double bin = route_bearing(p, j, -1), bout = route_bearing(p, j, +1);
        double ang = wrap180(bout - bin);

        na = junction_alts(el, i, alt, &out_rb);
        if ((out->flags & SEF_ROUNDABOUT) && !(in->flags & SEF_ROUNDABOUT)) {
            /* entering: count the exits up to where we leave */
            int q, exits = 0;
            for (q = i + 1; q < n; q++) {
                alt_t qa[MAX_ALT];
                int qn, qrb, a;
                qn = junction_alts(el, q, qa, &qrb);
                for (a = 0; a < qn; a++) if (!qa[a].rb && qa[a].allowed) exits++;
                if (!(el[q].flags & SEF_ROUNDABOUT)) { exits++; break; }
            }
            if (q >= n) exits = exits > 0 ? exits : 1;
            add_mv(r, &cap, MV_ROUNDABOUT, exits > 0 ? exits : 1, j, p->cum_m[j], ang, q < n ? elem_name(el, q, n) : "");
            continue;
        }
        if (in->flags & SEF_ROUNDABOUT) continue;     /* inside or leaving: announced at entry */
        {
            int renamed = strcmp(in->name, out->name) != 0, sig = 0, t = MV_NONE, straighter = 0;
            double a = fabs(ang);
            for (k = 0; k < na; k++) {
                int significant;
                double da;
                if (!alt[k].allowed) continue;
                alts++;
                if (fabs(wrap180(alt[k].bear - bin)) + 10.0 < a) straighter = 1;
                significant = class_rank(alt[k].cls) <= class_rank(out->cls) + 1 &&
                              (class_rank(alt[k].cls) <= 5 || class_rank(out->cls) >= 6);
                da = wrap180(alt[k].bear - bout);
                if (fabs(da) < 40.0 && class_rank(alt[k].cls) <= 6) {
                    if (da > 0) fork_left = 1;
                    else fork_right = 1;
                }
                if (significant) sig++;
            }
            if (alts == 0) continue;               /* the road just bends */
            if (a < 30) {
                if (fork_left && !fork_right) t = MV_KEEP_LEFT;
                else if (fork_right && !fork_left) t = MV_KEEP_RIGHT;
                if (t != MV_NONE && !sig && !renamed && out->cls == in->cls) t = MV_NONE;
            } else if (a < 65) {
                t = ang > 0 ? MV_SLIGHT_RIGHT : MV_SLIGHT_LEFT;
                if (!renamed && !straighter && !fork_left && !fork_right && out->cls == in->cls) t = MV_NONE;
            } else {
                if (a < 140) t = ang > 0 ? MV_RIGHT : MV_LEFT;
                else if (a < 172) t = ang > 0 ? MV_SHARP_RIGHT : MV_SHARP_LEFT;
                else t = MV_UTURN;
            }
            if (t != MV_NONE && add_mv(r, &cap, t, 0, j, p->cum_m[j], ang, elem_name(el, i, n)) == 0)
                mv_lanes(&r->mv[r->nmv - 1], el, i);
        }
    }
    /* two turns a few metres apart (dual carriageway): one instruction */
    {
        int w = 0;
        for (i = 0; i < r->nmv; i++) {
            if (w > 0 && r->mv[i].type != MV_ROUNDABOUT && r->mv[w - 1].type != MV_ROUNDABOUT &&
                r->mv[i].at_m - r->mv[w - 1].at_m < 35.0) {
                maneuver_t *m = &r->mv[w - 1];
                double ang2 = wrap180(m->angle + r->mv[i].angle), a2 = fabs(ang2);
                m->angle = ang2;
                m->type = a2 < 30 ? MV_STRAIGHT : a2 < 65 ? (ang2 > 0 ? MV_SLIGHT_RIGHT : MV_SLIGHT_LEFT) :
                          a2 < 140 ? (ang2 > 0 ? MV_RIGHT : MV_LEFT) : a2 < 172 ? (ang2 > 0 ? MV_SHARP_RIGHT : MV_SHARP_LEFT) : MV_UTURN;
                memmove(m->street, r->mv[i].street, sizeof(m->street));
                if (m->type == MV_STRAIGHT) w--;
                continue;
            }
            r->mv[w++] = r->mv[i];
        }
        r->nmv = w;
    }
    add_mv(r, &cap, MV_ARRIVE, 0, p->n - 1, p->cum_m[p->n - 1], 0, r->dest_name);
}

/* --------------------------------------------------------------- A* */

static int turn_forbidden(const gtile_t *t, uint32_t from_local, uint32_t v, uint32_t to_local)
{
    uint32_t k;
    int only_hit = 0, only_ok = 0;
    for (k = 0; k < t->h.nrestr; k++) {
        const sm_restr_t *r = &t->restr[k];
        if (r->via != v || r->from != from_local) continue;
        if (r->only) { only_hit = 1; if (r->to == to_local) only_ok = 1; }
        else if (r->to == to_local) return 1;
    }
    return only_hit && !only_ok;
}

static double dist_m(double ax, double ay, double bx, double by, double mpm)
{
    return sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by)) * mpm;
}

/* a path step, start to end */
typedef struct { int kind, dir; eid_t via; nid_t to; } step_t;

int route_compute(const navdb_t *db, double sx, double sy, double heading,
                  double dx, double dy, route_t *out, double *ms_taken)
{
    nav_snap_t ss, ds;
    double t0 = now_ms(), mpm = nav_m_per_mg(sy), best = 1e30;
    double vS, vD, cS, cD, sa, da, crow;
    double heur_v = g_route_shortest ? 1.0 : HEUR_KMH / 3.6;   /* nothing is cheaper per metre */
    int fwd_pref = 1, best_end = -1, longr, i, rc = 0;
    nid_t endA, endB;
    double extraA = -1, extraB = -1;
    poly_t p;
    elem_t *el = NULL;
    int nel = 0;
    step_t *steps = NULL;
    int nsteps = 0;
    size_t visited = 0;

    memset(out, 0, sizeof(*out));
    memset(&p, 0, sizeof(p));
    if (!g_rc) g_rc = gcache_new(g_route_cache_mb << 20);
    if (!g_rc) return -3;
    if (navdb_nearest_c(g_rc, db, sx, sy, 250.0, heading, 2, &ss) != 0) { route_reset(); return -1; }
    {
        int have_d = navdb_nearest_c(g_rc, db, dx, dy, 2000.0, -1, 2, &ds) == 0;
        if (!have_d) {                  /* the destination is in another map */
            int nd = navdb_count(), k, pass;
            for (pass = 0; pass < 2 && !have_d; pass++) {
                double bestd = 1e30;
                for (k = 0; k < nd; k++) {
                    nav_snap_t s2;
                    navdb_t *db2 = navdb_at(k);
                    if (!db2 || db2 == db) continue;
                    if (db2->unofficial) continue;      /* unofficial maps are not routed to */
                    if (navdb_nearest_c(g_rc, db2, dx, dy, 2000.0, -1, 2, &s2) == 0 && s2.dist_m < bestd) {
                        bestd = s2.dist_m; ds = s2; have_d = 1;
                    }
                }
            }
        }
        if (!have_d) { route_reset(); return -2; }
    }
    vS = edge_speed_ms(ss.cls, ss.maxspeed, ss.flags);
    vD = edge_speed_ms(ds.cls, ds.maxspeed, ds.flags);
    cS = cost_speed(ss.cls, ss.maxspeed, ss.flags);
    cD = cost_speed(ds.cls, ds.maxspeed, ds.flags);
    sa = ss.along_m;
    da = ds.along_m;
    crow = dist_m(sx, sy, dx, dy, mpm);
    longr = crow > ROUTE_LONG_M;
    if (heading >= 0) fwd_pref = fabs(wrap180(heading - ss.dir_deg)) <= 90.0;

    /* the same edge, going the right way */
    if (ss.a == ds.a && ss.b == ds.b && fabs(ss.len_m - ds.len_m) < 0.5 &&
        ((da >= sa && dir_ok(ss.flags, 0) && fwd_pref) || (da < sa && dir_ok(ss.flags, 1) && !fwd_pref))) {
        el = (elem_t *)calloc(1, sizeof(elem_t));
        elem_fill(H_MAP(ss.edge), &el[0], H_IX(ss.edge), H_IY(ss.edge), H_IDX(ss.edge), da >= sa ? 0 : 1);
        nel = 1;
        poly_add(&p, ss.px, ss.py, vS, mpm);
        if (da >= sa) { if (ss.piece + 1 <= ds.piece) poly_edge_range(&p, &el[0], ss.piece + 1, ds.piece, mpm); }
        else { if (ss.piece > ds.piece) poly_edge_range(&p, &el[0], ss.piece, ds.piece + 1, mpm); }
        poly_add(&p, ds.px, ds.py, vS, mpm);
        goto finish;
    }

retry:
    vis_reset();
    g_nhp = 0;
    best = 1e30;
    best_end = -1;
    visited = 0;
    /* start: leave the start edge at either end */
    {
        int isnew;
        vis_t *v;
        if (dir_ok(ss.flags, 0)) {
            float c = (float)((ss.len_m - sa) / cS + (fwd_pref ? 0 : 45.0));
            v = vis_get(ss.b, &isnew);
            v->g = c; v->kind = V_START; v->dir = 0; v->via = ss.edge; v->pred = NID_NONE;
            heap_push(c, ss.b);
        }
        if (dir_ok(ss.flags, 1)) {
            float c = (float)(sa / cS + (fwd_pref ? 45.0 : 0));
            v = vis_get(ss.a, &isnew);
            if (isnew || c < v->g) {
                v->g = c; v->kind = V_START; v->dir = 1; v->via = ss.edge; v->pred = NID_NONE;
                heap_push(c, ss.a);
            }
        }
    }
    endA = ds.a; endB = ds.b;
    if (dir_ok(ds.flags, 0)) extraA = da / cD;
    if (dir_ok(ds.flags, 1)) extraB = (ds.len_m - da) / cD;

    while (g_nhp) {
        hent_t h = heap_pop();
        nid_t u = h.k, in_from = NID_NONE;
        vis_t *vu;
        gtile_t *t;
        uint32_t ui, k, end, in_local = SM_NONE;
        int isnew, lev = H_LEVEL(u), near_s, near_d, outside;
        double gu, ux, uy;
        float in_len = -1;
        if (h.f >= best) break;
        vu = vis_get(u, &isnew);
        if (!vu || vu->closed) continue;
        vu->closed = 1;
        gu = vu->g;
        if (++visited > MAX_VISITED) { navlog("route: gave up after %lu nodes", (unsigned long)visited); break; }
        if (u == endA && extraA >= 0 && gu + extraA < best) { best = gu + extraA; best_end = 0; }
        if (u == endB && extraB >= 0 && gu + extraB < best) { best = gu + extraB; best_end = 1; }
        t = tile_of(u);
        if (!t) continue;
        ui = H_IDX(u);
        if (ui >= t->h.nnodes) { gtile_unpin(t); continue; }
        ux = t->nodes[ui].x; uy = t->nodes[ui].y;
        near_s = dist_m(ux, uy, sx, sy, mpm) < ROUTE_NEAR_M;
        near_d = dist_m(ux, uy, dx, dy, mpm) < ROUTE_NEAR_M;
        outside = longr && !near_s && !near_d;
        /* the edge we arrived on, in this square's numbering (turn restrictions, no U-turn) */
        if (lev == 0 && vu->kind == V_G0) {
            in_from = vu->pred;
            {
                gtile_t *pt = gtile_get(g_rc, H_MAP(vu->via), 0, H_IX(vu->via), H_IY(vu->via));
                if (pt) { if (H_IDX(vu->via) < pt->h.nedges) in_len = pt->edges[H_IDX(vu->via)].len_m; gtile_unpin(pt); }
            }
        }
        end = ui + 1 < t->h.nnodes ? t->nodes[ui + 1].adj0 : t->h.nadj;
        if (in_from != NID_NONE)
            for (k = t->nodes[ui].adj0; k < end; k++) {
                const sm_edge_t *s = &t->edges[t->adj[k] >> 1];
                if (ref_handle(t, (t->adj[k] & 1) ? s->a : s->b) == in_from && fabsf(s->len_m - in_len) < 0.5f) { in_local = t->adj[k] >> 1; break; }
            }

        /* switching level */
        if (lev == 0 && longr) {
            nid_t up = up_handle(t, ui);
            if (up != NID_NONE && (outside || near_s)) {
                vis_t *w = vis_get(up, &isnew);
                if (w && !w->closed && (isnew || gu < w->g)) {
                    w->g = (float)gu; w->kind = V_SWITCH; w->pred = u; w->via = 0; w->dir = 0;
                    heap_push(h.f, up);
                }
            }
        }
        if (lev == 1) {
            /* another map has the same border portal node: step over (no cost) */
            nid_t pl[8];
            int nl = navdb_portal_links(u, pl, 8), q;
            for (q = 0; q < nl; q++) {
                nid_t w = pl[q];
                double wx, wy;
                vis_t *wv;
                if (node_xy(w, &wx, &wy) != 0) continue;
                wv = vis_get(w, &isnew);
                if (!wv || wv->closed || (!isnew && gu >= wv->g)) continue;
                wv->g = (float)gu; wv->kind = V_SWITCH; wv->pred = u; wv->via = 0; wv->dir = 0;
                heap_push((float)(gu + dist_m(wx, wy, dx, dy, mpm) / heur_v), w);
            }
        }
        if (lev == 1 && near_d) {
            nid_t down = down_handle(t, ui);
            if (down != NID_NONE) {
                vis_t *w = vis_get(down, &isnew);
                if (w && !w->closed && (isnew || gu < w->g)) {
                    w->g = (float)gu; w->kind = V_SWITCH; w->pred = u; w->via = 0; w->dir = 0;
                    heap_push(h.f, down);
                }
            }
        }
        for (k = t->nodes[ui].adj0; k < end; k++) {
            uint32_t e = t->adj[k] >> 1;
            int isb = (int)(t->adj[k] & 1);
            const sm_edge_t *s = &t->edges[e];
            nid_t w = ref_handle(t, isb ? s->a : s->b);
            double c, wx, wy;
            vis_t *wv;
            if (!dir_ok(s->flags, isb)) continue;
            if (lev == 0) {
                int is_dest_edge = (w == endA || w == endB || u == endA || u == endB);
                if (outside) {
                    /* far from both ends: only along a main-road chain to its G1 node */
                    if (!(s->flags & SEF_MAIN) || t->nodes[ui].g1 != SM_NONE) continue;
                }
                if (s->cls == RC_PEDESTRIAN && !is_dest_edge) continue;
                if ((s->flags & SEF_ISOLATED) && !is_dest_edge) continue;
                if ((s->flags & SEF_DEST) && dist_m(ux, uy, sx, sy, mpm) > DEST_NEAR_M && dist_m(ux, uy, dx, dy, mpm) > DEST_NEAR_M) continue;
                if (in_local != SM_NONE) {
                    if (e == in_local) continue;                       /* no U-turn on the same edge */
                    if (t->h.nrestr && turn_forbidden(t, in_local, ui, e)) continue;
                }
                c = gu + s->len_m / cost_speed(s->cls, s->maxspeed, s->flags);
            } else {
                {
                    double base = g_route_shortest ? s->len_m : s->name / 10.0;
                    if (g_route_avoid_toll && (s->flags & SEF_TOLL)) base *= TOLL_AVOID_FACTOR;
                    c = gu + base;
                }
            }
            wv = vis_get(w, &isnew);
            if (!wv) { rc = -3; break; }
            if (wv->closed) continue;
            if (!isnew && c >= wv->g) continue;
            /* the heuristic needs the node's position (often in this square) */
            if (H_IX(w) == H_IX(u) && H_IY(w) == H_IY(u) && H_LEVEL(w) == lev && H_MAP(w) == H_MAP(u)) {
                wx = t->nodes[H_IDX(w)].x; wy = t->nodes[H_IDX(w)].y;
            } else if (node_xy(w, &wx, &wy) != 0) continue;
            wv = vis_get(w, &isnew);                                   /* node_xy may not rehash, but be exact */
            wv->g = (float)c; wv->pred = u; wv->via = H_MAKE(H_MAP(u), lev, H_IX(u), H_IY(u), e); wv->dir = (uint8_t)isb;
            wv->kind = lev ? V_G1 : V_G0;
            heap_push((float)(c + dist_m(wx, wy, dx, dy, mpm) / heur_v), w);
        }
        gtile_unpin(t);
        if (rc) break;
    }
    if (best_end < 0 && longr && !rc) {
        navlog("route: no way over the main roads (%lu nodes) - trying every road", (unsigned long)visited);
        longr = 0;
        goto retry;
    }
    if (best_end < 0) {
        if (ms_taken) *ms_taken = now_ms() - t0;
        navlog("route: no way found (%lu nodes visited)", (unsigned long)visited);
        route_reset();
        return rc ? rc : -3;
    }

    /* the steps back from the end node, then forward */
    {
        nid_t v = best_end == 0 ? endA : endB;
        int cap = 256, isnew;
        steps = (step_t *)malloc((size_t)cap * sizeof(step_t));
        if (!steps) goto oom;
        for (;;) {
            vis_t *vv = vis_get(v, &isnew);
            if (!vv || isnew) break;
            if (nsteps == cap) {
                step_t *ns;
                cap *= 2;
                ns = (step_t *)realloc(steps, (size_t)cap * sizeof(step_t));
                if (!ns) goto oom;
                steps = ns;
            }
            steps[nsteps].kind = vv->kind; steps[nsteps].dir = vv->dir; steps[nsteps].via = vv->via; steps[nsteps].to = v;
            nsteps++;
            if (vv->kind == V_START) break;
            v = vv->pred;
        }
    }
    /* elements: the start edge, the G0 edges (G1 chains opened), the destination edge */
    {
        int cap = nsteps * 4 + 16, s;
        el = (elem_t *)malloc((size_t)cap * sizeof(elem_t));
        if (!el) goto oom;
        for (s = nsteps - 1; s >= 0; s--) {
            step_t *st = &steps[s];
            if (st->kind == V_START) {
                elem_fill(H_MAP(st->via), &el[nel++], H_IX(st->via), H_IY(st->via), H_IDX(st->via), st->dir);
            } else if (st->kind == V_G0) {
                if (nel + 2 >= cap) {
                    elem_t *ne;
                    cap *= 2;
                    ne = (elem_t *)realloc(el, (size_t)cap * sizeof(elem_t));
                    if (!ne) goto oom;
                    el = ne;
                }
                elem_fill(H_MAP(st->via), &el[nel++], H_IX(st->via), H_IY(st->via), H_IDX(st->via), st->dir);
            } else if (st->kind == V_G1) {
                gtile_t *t1 = gtile_get(g_rc, H_MAP(st->via), 1, H_IX(st->via), H_IY(st->via));
                const sm_edge_t *ge;
                uint64_t *items = NULL;
                uint32_t q, nitems;
                if (!t1) continue;
                ge = &t1->edges[H_IDX(st->via)];
                nitems = ge->npts;
                items = (uint64_t *)malloc((size_t)(nitems ? nitems : 1) * sizeof(uint64_t));
                {
                    const uint8_t *gp = t1->geom + ge->geom, *ge_end = t1->geom + t1->h.geom_bytes;
                    for (q = 0; q < nitems; q++) {
                        uint64_t slot = 0, le = 0;
                        int sh = 0;
                        while (gp < ge_end) { uint8_t ch = *gp++; slot |= (uint64_t)(ch & 0x7F) << sh; sh += 7; if (!(ch & 0x80)) break; }
                        sh = 0;
                        while (gp < ge_end) { uint8_t ch = *gp++; le |= (uint64_t)(ch & 0x7F) << sh; sh += 7; if (!(ch & 0x80)) break; }
                        items[q] = (uint64_t)(slot << 40) | le;
                    }
                }
                if (nel + (int)nitems + 2 >= cap) {
                    elem_t *ne;
                    cap = nel + (int)nitems + 64;
                    ne = (elem_t *)realloc(el, (size_t)cap * sizeof(elem_t));
                    if (!ne) { free(items); gtile_unpin(t1); goto oom; }
                    el = ne;
                }
                for (q = 0; q < nitems; q++) {
                    uint64_t it = items[st->dir ? nitems - 1 - q : q];
                    uint32_t slot = (uint32_t)(it >> 40), le = (uint32_t)(it & 0xFFFFFFFFFFULL);
                    uint64_t k0;
                    int rev = (int)(le & 1);
                    if (slot >= t1->h.ng0) continue;
                    k0 = t1->g0[slot];
                    if (st->dir) rev = !rev;
                    if (elem_fill(t1->map, &el[nel], SM_KEY_IX(k0), SM_KEY_IY(k0), le >> 1, rev) == 0) nel++;
                }
                free(items);
                gtile_unpin(t1);
            }
        }
        /* the destination edge */
        if (nel + 1 >= cap) {
            elem_t *ne;
            cap += 4;
            ne = (elem_t *)realloc(el, (size_t)cap * sizeof(elem_t));
            if (!ne) goto oom;
            el = ne;
        }
        elem_fill(H_MAP(ds.edge), &el[nel++], H_IX(ds.edge), H_IY(ds.edge), H_IDX(ds.edge), best_end == 0 ? 0 : 1);
    }
    /* the polyline */
    {
        int ns = elem_npts(&el[0]), nd = elem_npts(&el[nel - 1]);
        poly_add(&p, ss.px, ss.py, vS, mpm);
        el[0].pt = 0;
        if (el[0].dir == 0) poly_edge_range(&p, &el[0], ss.piece + 1, ns - 1, mpm);
        else poly_edge_range(&p, &el[0], ss.piece, 0, mpm);
        for (i = 1; i < nel - 1; i++) {
            int n = elem_npts(&el[i]);
            el[i].pt = p.n - 1;
            if (el[i].dir == 0) poly_edge_range(&p, &el[i], 1, n - 1, mpm);
            else poly_edge_range(&p, &el[i], n - 2, 0, mpm);
        }
        el[nel - 1].pt = p.n - 1;
        if (el[nel - 1].dir == 0) { if (ds.piece >= 1) poly_edge_range(&p, &el[nel - 1], 1, ds.piece, mpm); }
        else { if (ds.piece + 1 <= nd - 2) poly_edge_range(&p, &el[nel - 1], nd - 2, ds.piece + 1, mpm); }
        poly_add(&p, ds.px, ds.py, vD, mpm);
    }
    free(steps);
    navlog("route: %lu nodes visited, %d edges, %.0f km straight, %s (%.0f ms, graph cache %.1f MB)",
           (unsigned long)visited, nel, crow / 1000.0, longr ? "two levels" : "all roads",
           now_ms() - t0, gcache_bytes(g_rc) / 1048576.0);
    goto finish;

oom:
    free(steps); free(el);
    free(p.pts); free(p.cum_m); free(p.cum_s);
    route_reset();
    if (ms_taken) *ms_taken = now_ms() - t0;
    return -3;
finish:
    if (!p.pts || p.n < 2) {
        free(p.pts); free(p.cum_m); free(p.cum_s); free(el);
        if (ms_taken) *ms_taken = now_ms() - t0;
        route_reset();        /* free A* heap, visited table, and graph cache (idempotent) */
        return -3;
    }
    out->pts = p.pts;
    out->cum_m = p.cum_m;
    out->cum_s = p.cum_s;
    out->npts = p.n;
    out->length_m = p.cum_m[p.n - 1];
    out->time_s = p.cum_s[p.n - 1];
    out->dest_x = dx;
    out->dest_y = dy;
    build_maneuvers(out, &p, el, nel);
    free(el);
    route_reset();        /* free A* heap, visited table, and graph cache (idempotent) */
    if (ms_taken) *ms_taken = now_ms() - t0;
    return 0;
}

/* b goes on where a ends: points, distances, times and instructions of b
 * are shifted by a's. b is freed. */
static int route_append(route_t *a, route_t *b)
{
    int n = a->npts + b->npts, i;
    double *p = (double *)realloc(a->pts, (size_t)n * 2 * sizeof(double));
    double *cm, *cs;
    maneuver_t *mv;
    if (!p) return -1;
    a->pts = p;
    cm = (double *)realloc(a->cum_m, (size_t)n * sizeof(double));
    if (!cm) return -1;
    a->cum_m = cm;
    cs = (double *)realloc(a->cum_s, (size_t)n * sizeof(double));
    if (!cs) return -1;
    a->cum_s = cs;
    mv = (maneuver_t *)realloc(a->mv, (size_t)(a->nmv + b->nmv + 1) * sizeof(maneuver_t));
    if (!mv) return -1;
    a->mv = mv;
    for (i = 0; i < b->npts; i++) {
        a->pts[2 * (a->npts + i)] = b->pts[2 * i];
        a->pts[2 * (a->npts + i) + 1] = b->pts[2 * i + 1];
        a->cum_m[a->npts + i] = b->cum_m[i] + a->length_m;
        a->cum_s[a->npts + i] = b->cum_s[i] + a->time_s;
    }
    for (i = 0; i < b->nmv; i++) {
        maneuver_t m = b->mv[i];
        m.pt += a->npts;
        m.at_m += a->length_m;
        a->mv[a->nmv + i] = m;
    }
    a->nmv += b->nmv;
    a->npts = n;
    a->length_m += b->length_m;
    a->time_s += b->time_s;
    route_free(b);
    return 0;
}

int route_compute_via(const navdb_t *db, double sx, double sy, double heading,
                      const route_via_t *via, int nvia,
                      double dx, double dy, route_t *out, double *ms_taken)
{
    double px = sx, py = sy, ph = heading, total = 0;
    int i;
    if (nvia > ROUTE_MAX_VIA) nvia = ROUTE_MAX_VIA;
    if (nvia < 0) nvia = 0;
    memset(out, 0, sizeof(*out));
    for (i = 0; i <= nvia; i++) {
        double tx = i < nvia ? via[i].x : dx, ty = i < nvia ? via[i].y : dy, ms = 0;
        route_t r;
        int rc = route_compute(db, px, py, ph, tx, ty, &r, &ms);
        total += ms;
        if (rc != 0) {
            route_free(out);
            if (ms_taken) *ms_taken = total;
            if (rc == -1 && i > 0) return -4;          /* the leg starts at a waypoint */
            if (rc == -2 && i < nvia) return -4;       /* the leg ends at one */
            return rc;
        }
        if (i < nvia && r.nmv > 0 && r.mv[r.nmv - 1].type == MV_ARRIVE) {
            maneuver_t *m = &r.mv[r.nmv - 1];
            m->type = MV_VIA;
            snprintf(m->street, sizeof(m->street), "%s", via[i].name);
        }
        if (i == 0) *out = r;
        else if (route_append(out, &r) != 0) {
            route_free(&r);
            route_free(out);
            if (ms_taken) *ms_taken = total;
            return -3;
        }
        if (i < nvia) {
            out->via[i] = via[i];
            out->via[i].at_m = out->length_m;
        }
        px = tx; py = ty;
        ph = -1;                                       /* any direction out of a stop */
    }
    out->nvia = nvia;
    out->dest_x = dx;
    out->dest_y = dy;
    if (ms_taken) *ms_taken = total;
    return 0;
}

void route_free(route_t *r)
{
    free(r->pts);
    free(r->cum_m);
    free(r->cum_s);
    free(r->mv);
    memset(r, 0, sizeof(*r));
}

/* ------------------------------------------------------------ progress */

void route_locate(const route_t *r, double x, double y, int hint, route_pos_t *out)
{
    int k, k0 = 0, k1 = r->npts - 2, best = -1;
    double bd = 1e30, bt = 0, mpm = nav_m_per_mg(y);
    memset(out, 0, sizeof(*out));
    if (r->npts < 2) return;
    if (hint >= 0) {
        k0 = hint - 3;
        if (k0 < 0) k0 = 0;
        /* look ahead about 1.5 km */
        for (k1 = hint; k1 < r->npts - 2 && r->cum_m[k1] - r->cum_m[hint] < 1500.0; k1++) { }
    }
    for (k = k0; k <= k1; k++) {
        double ax = r->pts[2 * k], ay = r->pts[2 * k + 1], bx = r->pts[2 * k + 2], by = r->pts[2 * k + 3];
        double vx = bx - ax, vy = by - ay, l2 = vx * vx + vy * vy, t = 0, px, py, d;
        if (l2 > 0) {
            t = ((x - ax) * vx + (y - ay) * vy) / l2;
            if (t < 0) t = 0;
            if (t > 1) t = 1;
        }
        px = ax + t * vx;
        py = ay + t * vy;
        d = (x - px) * (x - px) + (y - py) * (y - py);
        if (d < bd) { bd = d; best = k; bt = t; }
    }
    if (best < 0) return;
    out->valid = 1;
    out->piece = best;
    out->px = r->pts[2 * best] + bt * (r->pts[2 * best + 2] - r->pts[2 * best]);
    out->py = r->pts[2 * best + 1] + bt * (r->pts[2 * best + 3] - r->pts[2 * best + 1]);
    out->along_m = r->cum_m[best] + bt * (r->cum_m[best + 1] - r->cum_m[best]);
    out->off_m = sqrt(bd) * mpm;
    out->dir_deg = fmod(atan2(r->pts[2 * best + 2] - r->pts[2 * best], r->pts[2 * best + 3] - r->pts[2 * best + 1])
                        * 180 / M_PI + 360, 360);
}

int route_next_maneuver(const route_t *r, double along_m)
{
    int i;
    for (i = 0; i < r->nmv; i++) if (r->mv[i].at_m > along_m + 2.0) return i;
    return r->nmv ? r->nmv - 1 : -1;
}

double route_time_left(const route_t *r, double along_m)
{
    int lo = 0, hi = r->npts - 1;
    double t;
    if (r->npts < 2) return 0;
    if (along_m <= 0) return r->time_s;
    if (along_m >= r->length_m) return 0;
    while (hi - lo > 1) {
        int m = (lo + hi) / 2;
        if (r->cum_m[m] <= along_m) lo = m; else hi = m;
    }
    t = r->cum_s[lo];
    if (r->cum_m[hi] > r->cum_m[lo])
        t += (r->cum_s[hi] - r->cum_s[lo]) * (along_m - r->cum_m[lo]) / (r->cum_m[hi] - r->cum_m[lo]);
    return r->time_s - t;
}
