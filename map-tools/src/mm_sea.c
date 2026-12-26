/*
 * mapmaker: the sea from natural=coastline (OSM: land on the left, water on
 * the right of the way).
 *
 * Coastline pieces are joined into chains by their end points. A chain that
 * does not close ran out of the extract: both its ends are extended
 * straight to the box around the map. Then the water is traced clockwise:
 * along a chain (water on the right) to its end on the box, along the box
 * clockwise to the next chain start, and so on until the ring closes.
 * Closed chains are islands (counter-clockwise) or enclosed water
 * (clockwise); islands inside the sea become holes. Everything goes into
 * one SC_WATER object with several rings (the renderer fills it even-odd
 * per ring nesting), which is cut into cells like any other area.
 */
#include "mm.h"

typedef struct { int32_t *p; int n, cap; int used; } chain_t;
static chain_t *g_ch;
static int g_nch, g_chcap;

static void ch_push(chain_t *c, int32_t x, int32_t y)
{
    if (c->n == c->cap) { c->cap = c->cap ? c->cap * 2 : 64; c->p = (int32_t *)xrealloc(c->p, (size_t)c->cap * 8); }
    c->p[2 * c->n] = x; c->p[2 * c->n + 1] = y;
    c->n++;
}

/* end point -> chain index, for joining */
typedef struct { int64_t key; int chain, at_end; } endp_t;
static int cmp_endp(const void *a, const void *b)
{
    const endp_t *x = (const endp_t *)a, *y = (const endp_t *)b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    if (x->chain != y->chain) return x->chain < y->chain ? -1 : 1;
    return x->at_end < y->at_end ? -1 : x->at_end > y->at_end;   /* stable across C libraries */
}
static int64_t pkey(int32_t x, int32_t y) { return ((int64_t)x << 32) ^ (uint32_t)y; }

static int find_start(const endp_t *ep, int n, int64_t key, int skip)
{
    int lo = 0, hi = n;
    while (lo < hi) { int m = (lo + hi) / 2; if (ep[m].key < key) lo = m + 1; else hi = m; }
    for (; lo < n && ep[lo].key == key; lo++) if (!ep[lo].at_end && ep[lo].chain != skip && !g_ch[ep[lo].chain].used) return ep[lo].chain;
    return -1;
}

/* position on the box border, clockwise from the top-left corner */
static double border_pos(const double *B, double x, double y)
{
    double w = B[2] - B[0], h = B[3] - B[1];
    double dt = fabs(y - B[3]), dr = fabs(x - B[2]), db = fabs(y - B[1]), dl = fabs(x - B[0]);
    double m = dt;
    int side = 0;
    if (dr < m) { m = dr; side = 1; }
    if (db < m) { m = db; side = 2; }
    if (dl < m) { side = 3; }
    switch (side) {
    case 0: return x - B[0];                    /* top: left -> right */
    case 1: return w + (B[3] - y);              /* right: top -> bottom */
    case 2: return w + h + (B[2] - x);          /* bottom: right -> left */
    default: return 2 * w + h + (y - B[1]);     /* left: bottom -> top */
    }
}

/* from (x,y) straight to the nearest side of the box (if water_only, only sides
 * with outward normal on the water side wx*nx + wy*ny > 0) */
static void to_border(const double *B, double x, double y, double wx, double wy, int water_only, double *ox, double *oy)
{
    double d[4] = { x - B[0], B[2] - x, y - B[1], B[3] - y };
    static const double nx[4] = { -1, 1, 0, 0 }, ny[4] = { 0, 0, -1, 1 };
    double cx[4], cy[4], m = 1e30;
    int k, best = -1;
    cx[0] = B[0]; cy[0] = y;
    cx[1] = B[2]; cy[1] = y;
    cx[2] = x;    cy[2] = B[1];
    cx[3] = x;    cy[3] = B[3];
    for (k = 0; k < 4; k++) {
        if (water_only && wx * nx[k] + wy * ny[k] <= 0) continue;
        if (d[k] < m) { m = d[k]; best = k; }
    }
    if (best < 0) {
        for (k = 0; k < 4; k++) if (d[k] < m) { m = d[k]; best = k; }
    }
    *ox = cx[best]; *oy = cy[best];
}

static int point_in_ring(const int32_t *c, int n, double x, double y)
{
    int i, j, in = 0;
    g_mc.sea_pir_calls++;
    g_mc.sea_pir_verts += (uint64_t)n;
    for (i = 0, j = n - 1; i < n; j = i++) {
        double yi = c[2 * i + 1], yj = c[2 * j + 1];
        if ((yi > y) != (yj > y)) {
            double xi = c[2 * i], xj = c[2 * j];
            if (x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
        }
    }
    return in;
}

void sea_build(void)
{
    size_t i;
    int c, nopen = 0, nclosed = 0;
    double B[4] = { 1e18, 1e18, -1e18, -1e18 };
    endp_t *ep;
    int nep = 0;
    int32_t *all = NULL;
    int *rlen = NULL, nr = 0;
    size_t nall = 0, allcap = 0, rcap = 0;
    typedef struct { double s; int chain; double len; } entry_t;
    entry_t *ent;
    int nent = 0;
    double t0 = now_s(), last_log = t0;
    int lastp = -1;
    char extra[128];

    /* the pieces, and the box around the map */
    obj_store_sync();
    printf("[1/6] sea: scanning coastlines\n");
    mm_progress("sea scan", 0, (uint64_t)g_nobj, "start", &lastp);
    for (i = 0; i < g_nobj; i++) {
        const obj_t *o = &g_obj[i];
        if ((i & 0xFFFF) == 0) {
            double nt = now_s();
            snprintf(extra, sizeof extra, "objects %zu/%zu, coastline chains %d", i, g_nobj, g_nch);
            mm_progress("sea scan", i, g_nobj, extra, &lastp);
            if (nt - last_log > 30) { mm_logf("[1/6] sea scan %d%% - %s (%.0f s)", lastp, extra, nt - t0); last_log = nt; }
        }
        /* the box: the land we have data for (ferry lines and sea borders reach far out) */
        if (o->cls != SC_FERRY && o->cls != SC_BORDER) {
            if (o->bb[0] < B[0]) B[0] = o->bb[0];
            if (o->bb[1] < B[1]) B[1] = o->bb[1];
            if (o->bb[2] > B[2]) B[2] = o->bb[2];
            if (o->bb[3] > B[3]) B[3] = o->bb[3];
        }
        if (o->cls != SC_COASTLINE || o->npts < 2) continue;
        GROW(g_ch, g_nch, g_chcap, 256);
        memset(&g_ch[g_nch], 0, sizeof(chain_t));
        {
            const int32_t *pts = obj_points_load(o);
            uint32_t k;
            for (k = 0; k < o->npts; k++) ch_push(&g_ch[g_nch], pts[2 * k], pts[2 * k + 1]);
        }
        g_nch++;
    }
    obj_points_tls_free();
    snprintf(extra, sizeof extra, "objects %zu, coastline chains %d", g_nobj, g_nch);
    mm_progress("sea scan", (uint64_t)g_nobj, (uint64_t)g_nobj, extra, &lastp);
    mm_progress_end();
    mm_logf("[1/6] sea scan done: %s in %.1f s", extra, now_s() - t0);
    if (!g_nch) return;
    mm_logf("[1/6] sea: joining %d coastline chain(s)", g_nch);
    B[0] -= 2000; B[1] -= 2000; B[2] += 2000; B[3] += 2000;

    /* join: append the piece that starts where a chain ends, until nothing fits */
    ep = (endp_t *)xmalloc((size_t)g_nch * 2 * sizeof(endp_t));
    for (c = 0; c < g_nch; c++) {
        ep[nep].key = pkey(g_ch[c].p[0], g_ch[c].p[1]); ep[nep].chain = c; ep[nep].at_end = 0; nep++;
        ep[nep].key = pkey(g_ch[c].p[2 * g_ch[c].n - 2], g_ch[c].p[2 * g_ch[c].n - 1]); ep[nep].chain = c; ep[nep].at_end = 1; nep++;
    }
    qsort(ep, (size_t)nep, sizeof(endp_t), cmp_endp);
    for (c = 0; c < g_nch; c++) {
        chain_t *a = &g_ch[c];
        if (a->used) continue;
        for (;;) {
            int nx;
            if (a->p[0] == a->p[2 * a->n - 2] && a->p[1] == a->p[2 * a->n - 1] && a->n > 2) break;   /* closed */
            nx = find_start(ep, nep, pkey(a->p[2 * a->n - 2], a->p[2 * a->n - 1]), c);
            if (nx < 0) break;
            {
                chain_t *b = &g_ch[nx];
                int k;
                for (k = 1; k < b->n; k++) ch_push(a, b->p[2 * k], b->p[2 * k + 1]);
                b->used = 1;
            }
        }
    }
    xfree(ep);
    /* pieces the extract cut apart: join an end to a start less than ~3 km away */
    {
        int changed = 1;
        while (changed) {
            changed = 0;
            for (c = 0; c < g_nch; c++) {
                chain_t *a = &g_ch[c];
                int d, bestd = -1;
                double bd = 3000.0 / m_per_mg(a->p[2 * a->n - 1]);
                if (a->used || (a->n > 2 && a->p[0] == a->p[2 * a->n - 2] && a->p[1] == a->p[2 * a->n - 1])) continue;
                for (d = 0; d < g_nch; d++) {
                    chain_t *b = &g_ch[d];
                    double dd;
                    if (d == c || b->used || (b->n > 2 && b->p[0] == b->p[2 * b->n - 2] && b->p[1] == b->p[2 * b->n - 1])) continue;
                    dd = hypot((double)b->p[0] - a->p[2 * a->n - 2], (double)b->p[1] - a->p[2 * a->n - 1]);
                    if (dd < bd) { bd = dd; bestd = d; }
                }
                if (bestd >= 0) {
                    chain_t *b = &g_ch[bestd];
                    int k;
                    for (k = 0; k < b->n; k++) ch_push(a, b->p[2 * k], b->p[2 * k + 1]);
                    b->used = 1;
                    changed = 1;
                }
            }
        }
    }

    /* open chains: extend to the box; record where they meet it */
    ent = (entry_t *)xmalloc((size_t)g_nch * sizeof(entry_t));
    for (c = 0; c < g_nch; c++) {
        chain_t *a = &g_ch[c];
        if (a->used) continue;
        if (a->n > 2 && a->p[0] == a->p[2 * a->n - 2] && a->p[1] == a->p[2 * a->n - 1]) { nclosed++; continue; }
        if (getenv("MAPMAKER_SEA")) {
            double la0, lo0, la1, lo1, len = 0;
            int k;
            for (k = 1; k < a->n; k++) len += hypot((double)a->p[2 * k] - a->p[2 * k - 2], (double)a->p[2 * k + 1] - a->p[2 * k - 1]) * m_per_mg(a->p[2 * k + 1]);
            mg_to_geo(a->p[0], a->p[1], &la0, &lo0);
            mg_to_geo(a->p[2 * a->n - 2], a->p[2 * a->n - 1], &la1, &lo1);
            printf("      open coastline: %.4f,%.4f -> %.4f,%.4f, %.1f km\n", la0, lo0, la1, lo1, len / 1000);
        }
        {
            double sx, sy, ex2, ey2;
            double vx = (double)a->p[2 * a->n - 2] - a->p[0], vy = (double)a->p[2 * a->n - 1] - a->p[1];
            double wx = vy, wy = -vx;   /* water is on the right of OSM coastline */
            double per = 2 * (B[2] - B[0]) + 2 * (B[3] - B[1]);
            to_border(B, a->p[0], a->p[1], wx, wy, 0, &sx, &sy);
            to_border(B, a->p[2 * a->n - 2], a->p[2 * a->n - 1], wx, wy, 0, &ex2, &ey2);
            /* if both ends hit the box so that clockwise B wraps around the whole map,
             * extend onto the water-facing side of the coastline instead */
            {
                double ps = border_pos(B, sx, sy), pe = border_pos(B, ex2, ey2);
                double cw = ps - pe;
                if (cw <= 0) cw += per;
                if (cw > 0.75 * per && hypot(vx, vy) < 0.25 * per) {
                    to_border(B, a->p[0], a->p[1], wx, wy, 1, &sx, &sy);
                    to_border(B, a->p[2 * a->n - 2], a->p[2 * a->n - 1], wx, wy, 1, &ex2, &ey2);
                }
            }
            {
                int k;
                ch_push(a, 0, 0);
                for (k = a->n - 1; k > 0; k--) { a->p[2 * k] = a->p[2 * k - 2]; a->p[2 * k + 1] = a->p[2 * k - 1]; }
                a->p[0] = (int32_t)floor(sx + 0.5); a->p[1] = (int32_t)floor(sy + 0.5);
            }
            ch_push(a, (int32_t)floor(ex2 + 0.5), (int32_t)floor(ey2 + 0.5));
        }
        ent[nent].s = border_pos(B, a->p[0], a->p[1]);
        ent[nent].chain = c;
        {
            int k;
            ent[nent].len = 0;
            for (k = 1; k < a->n; k++) ent[nent].len += hypot((double)a->p[2 * k] - a->p[2 * k - 2], (double)a->p[2 * k + 1] - a->p[2 * k - 1]);
        }
        nent++;
        nopen++;
    }

    mm_logf("[1/6] sea: joining done, tracing water rings (%d open, %d closed chains, %.1f s)", nopen, nclosed, now_s() - t0);
    /* water rings: chain to its end, clockwise along the box to the next chain start */
    {
        double per = 2 * (B[2] - B[0]) + 2 * (B[3] - B[1]);
        double corner_s[4];
        double corner_xy[4][2];
        int *done = (int *)xcalloc((size_t)(nent ? nent : 1), sizeof(int));
        int e;
        corner_s[0] = B[2] - B[0];                          corner_xy[0][0] = B[2]; corner_xy[0][1] = B[3];  /* top-right */
        corner_s[1] = (B[2] - B[0]) + (B[3] - B[1]);        corner_xy[1][0] = B[2]; corner_xy[1][1] = B[1];  /* bottom-right */
        corner_s[2] = 2 * (B[2] - B[0]) + (B[3] - B[1]);    corner_xy[2][0] = B[0]; corner_xy[2][1] = B[1];  /* bottom-left */
        corner_s[3] = per;                                  corner_xy[3][0] = B[0]; corner_xy[3][1] = B[3];  /* top-left (= 0) */
        int *ord = (int *)xmalloc((size_t)(nent ? nent : 1) * sizeof(int)), oi;
        for (e = 0; e < nent; e++) ord[e] = e;
        for (e = 0; e < nent; e++) for (oi = e + 1; oi < nent; oi++)          /* the longest coast first */
            if (ent[ord[oi]].len > ent[ord[e]].len) { int t = ord[e]; ord[e] = ord[oi]; ord[oi] = t; }
        for (oi = 0; oi < nent; oi++) {
            int cur, guard = 0, closed_ok = 0;
            size_t r0 = nall;
            int *mine = (int *)xcalloc((size_t)nent, sizeof(int));
            e = ord[oi];
            cur = e;
            if (done[e]) { xfree(mine); continue; }
            while (!done[cur] && guard++ < 100000) {
                chain_t *a = &g_ch[ent[cur].chain];
                double s_end, best = 1e30;
                int k, nxt = -1, q;
                done[cur] = 1;
                mine[cur] = 1;
                GROW(all, nall + (size_t)a->n * 2 + 16, allcap, 1u << 16);
                for (k = 0; k < a->n; k++) { all[nall++] = a->p[2 * k]; all[nall++] = a->p[2 * k + 1]; }
                s_end = border_pos(B, a->p[2 * a->n - 2], a->p[2 * a->n - 1]);
                /* the next chain start clockwise from s_end */
                for (q = 0; q < nent; q++) {
                    double d = ent[q].s - s_end;
                    if (d < 0) d += per;
                    if (d < best) { best = d; nxt = q; }
                }
                if (nxt < 0) break;
                /* the box corners passed on the way, in order */
                {
                    double ds[4];
                    int order[4], n4 = 0, a1, b1;
                    for (k = 0; k < 4; k++) {
                        double d = fmod(corner_s[k], per) - s_end;
                        if (d <= 0) d += per;
                        if (d < best) { ds[n4] = d; order[n4] = k; n4++; }
                    }
                    for (a1 = 0; a1 < n4; a1++) for (b1 = a1 + 1; b1 < n4; b1++)
                        if (ds[b1] < ds[a1]) { double t = ds[a1]; int o = order[a1]; ds[a1] = ds[b1]; order[a1] = order[b1]; ds[b1] = t; order[b1] = o; }
                    for (a1 = 0; a1 < n4; a1++) {
                        all[nall++] = (int32_t)corner_xy[order[a1]][0];
                        all[nall++] = (int32_t)corner_xy[order[a1]][1];
                    }
                }
                if (nxt == e) { closed_ok = 1; break; }
                if (done[nxt]) break;                /* runs into a coast already used: this piece does not fit */
                cur = nxt;
            }
            if (closed_ok && nall - r0 >= 6) { GROW(rlen, nr, rcap, 64); rlen[nr++] = (int)((nall - r0) / 2); }
            else {
                int q;
                nall = r0;
                for (q = 0; q < nent; q++) if (mine[q] && q != e) done[q] = 0;   /* the others may still close on their own */
                if (getenv("MAPMAKER_SEA")) printf("      a coastline piece that does not close was left out\n");
            }
            xfree(mine);
        }
        xfree(ord);
        xfree(done);
    }
    if (!nopen && nclosed) {                       /* islands only: the box is the sea */
        GROW(all, nall + 8, allcap, 1u << 16);
        all[nall++] = (int32_t)B[0]; all[nall++] = (int32_t)B[3];
        all[nall++] = (int32_t)B[2]; all[nall++] = (int32_t)B[3];
        all[nall++] = (int32_t)B[2]; all[nall++] = (int32_t)B[1];
        all[nall++] = (int32_t)B[0]; all[nall++] = (int32_t)B[1];
        GROW(rlen, nr, rcap, 64); rlen[nr++] = 4;
    }
    /* closed chains: islands inside the sea (holes), enclosed water */
    {
        int nwater = nr, nisl = 0, nlag = 0;
        for (c = 0; c < g_nch; c++) {
            chain_t *a = &g_ch[c];
            double area2;
            int k, inside = 0, w;
            size_t off = 0;
            if (a->used || !(a->n > 3 && a->p[0] == a->p[2 * a->n - 2] && a->p[1] == a->p[2 * a->n - 1])) continue;
            area2 = ring_area2(a->p, a->n - 1);
            for (w = 0; w < nwater; w++) {
                if (point_in_ring(all + off, rlen[w], a->p[0] + 0.25, a->p[1] + 0.25)) inside = !inside;
                off += (size_t)rlen[w] * 2;
            }
            if (area2 > 0 && !inside) continue;         /* an island not in the sea we know: leave it */
            if (area2 < 0 && inside) continue;          /* water inside water */
            GROW(all, nall + (size_t)a->n * 2, allcap, 1u << 16);
            for (k = 0; k < a->n - 1; k++) { all[nall++] = a->p[2 * k]; all[nall++] = a->p[2 * k + 1]; }
            GROW(rlen, nr, rcap, 64); rlen[nr++] = a->n - 1;
            if (area2 > 0) nisl++; else nlag++;
        }
        if (nr) obj_add_rings(SC_WATER, nr > 1 ? SOF_RINGS : 0, 0, all, rlen, nr);
        printf("      sea: %d coastline chain(s) (%d open, %d closed) -> %d sea ring(s), %d island(s), %d enclosed water\n",
               g_nch, nopen, nclosed, nwater, nisl, nlag);
        mm_logf("[1/6] sea: finished in %.1f s (%d chains -> %d sea rings, %d islands, %d enclosed water)",
                now_s() - t0, g_nch, nwater, nisl, nlag);
    }
    for (c = 0; c < g_nch; c++) xfree(g_ch[c].p);
    xfree(g_ch); g_ch = NULL; g_nch = g_chcap = 0;
    xfree(all); xfree(rlen); xfree(ent);
}

/* ------------------------------------------------------------ Shapefile water polygons (EPSG:3857) */

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static double rd_le64(const uint8_t *p)
{
    double v;
    memcpy(&v, p, 8);
    return v;
}

/* Clip one shapefile ring to the map rectangle (Sutherland-Hodgman).  The
 * result is in map mg units.  Called only for features whose bbox already
 * touches the map, so the global shapefile can be used as a build-time
 * source for a single country without making that map world-sized. */
typedef struct { double *p; int n, cap; } shp_dring_t;

static void shp_dpush(shp_dring_t *r, double x, double y)
{
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 64;
        r->p = (double *)xrealloc(r->p, (size_t)r->cap * 2 * sizeof(double));
    }
    r->p[2 * r->n] = x;
    r->p[2 * r->n + 1] = y;
    r->n++;
}

static int shp_inside(double x, double y, const double *b, int side)
{
    switch (side) {
    case 0: return x >= b[0];
    case 1: return x <= b[2];
    case 2: return y >= b[1];
    default: return y <= b[3];
    }
}

static void shp_isect(double ax, double ay, double bx, double by,
                      const double *b, int side, double *ox, double *oy)
{
    switch (side) {
    case 0: *ox = b[0]; *oy = ay + (by - ay) * (b[0] - ax) / (bx - ax); break;
    case 1: *ox = b[2]; *oy = ay + (by - ay) * (b[2] - ax) / (bx - ax); break;
    case 2: *oy = b[1]; *ox = ax + (bx - ax) * (b[1] - ay) / (by - ay); break;
    default: *oy = b[3]; *ox = ax + (bx - ax) * (b[3] - ay) / (by - ay); break;
    }
}

static int shp_clip_ring(const int32_t *xy, int n, const double *b, shp_dring_t *out)
{
    shp_dring_t a = { 0, 0, 0 }, t = { 0, 0, 0 };
    int i, k;
    for (i = 0; i < n; i++) shp_dpush(&a, xy[2 * i], xy[2 * i + 1]);
    for (k = 0; k < 4; k++) {
        if (a.n < 3) break;
        t.n = 0;
        for (i = 0; i < a.n; i++) {
            int j = (i + 1 == a.n) ? 0 : i + 1;
            double x0 = a.p[2 * i], y0 = a.p[2 * i + 1];
            double x1 = a.p[2 * j], y1 = a.p[2 * j + 1];
            int in0 = shp_inside(x0, y0, b, k), in1 = shp_inside(x1, y1, b, k);
            if (in0) shp_dpush(&t, x0, y0);
            if (in0 != in1) {
                double ix, iy;
                shp_isect(x0, y0, x1, y1, b, k, &ix, &iy);
                shp_dpush(&t, ix, iy);
            }
        }
        { shp_dring_t tmp = a; a = t; t = tmp; }
    }
    xfree(t.p);
    if (a.n < 3) { xfree(a.p); a.p = NULL; a.n = a.cap = 0; }
    *out = a;
    return out->n >= 3;
}

static int shp_emit_ring(const shp_dring_t *r, int32_t *out)
{
    int i, n = 0;
    for (i = 0; i < r->n; i++) {
        int32_t x = (int32_t)floor(r->p[2 * i] + 0.5);
        int32_t y = (int32_t)floor(r->p[2 * i + 1] + 0.5);
        if (n > 0 && out[2 * (n - 1)] == x && out[2 * (n - 1) + 1] == y) continue;
        out[2 * n] = x;
        out[2 * n + 1] = y;
        n++;
    }
    if (n > 1 && out[0] == out[2 * (n - 1)] && out[1] == out[2 * (n - 1) + 1]) n--;
    return n >= 3 ? n : 0;
}

void shp_read_water(const char *path, const int32_t *clip_bb)
{
    FILE *f = fopen(path, "rb");
    uint8_t hdr[100], rh[8];
    uint8_t *buf = NULL;
    size_t bufcap = 0;
    int32_t *all = NULL, *ring = NULL;
    int *rlen = NULL;
    size_t allcap = 0, rcap = 0, ringcap = 0;
    uint32_t nfeat = 0, npoly = 0;
    double scale = R_EARTH / 6378137.0, cb[4];
    double t0 = now_s();
    int clipped = clip_bb != NULL;

    if (clipped) { cb[0] = clip_bb[0]; cb[1] = clip_bb[1]; cb[2] = clip_bb[2]; cb[3] = clip_bb[3]; }

    if (!f) die("cannot open shapefile %s", path);
    if (fread(hdr, 1, 100, f) != 100 || rd_be32(hdr) != 9994u) die("%s: not a valid Shapefile", path);
    if (rd_le32(hdr + 32) != 5u) die("%s: expected Polygon shapefile (type 5), got %u", path, rd_le32(hdr + 32));

    while (fread(rh, 1, 8, f) == 8) {
        uint32_t clen = rd_be32(rh + 4);
        size_t nbytes = (size_t)clen * 2;
        uint32_t stype, nparts, npts, p, nr = 0;
        size_t nall = 0;
        if (nbytes < 4) break;
        if (nbytes > bufcap) { bufcap = nbytes; buf = (uint8_t *)xrealloc(buf, bufcap); }
        if (fread(buf, 1, nbytes, f) != nbytes) break;
        stype = rd_le32(buf);
        if (stype == 0) continue;
        if (stype != 5 || nbytes < 44) continue;
        nparts = rd_le32(buf + 36);
        npts = rd_le32(buf + 40);
        if (44 + (size_t)nparts * 4 + (size_t)npts * 16 > nbytes) continue;
        if (clipped) {
            int32_t bx0 = (int32_t)floor(rd_le64(buf + 4) * scale);
            int32_t by0 = (int32_t)floor(rd_le64(buf + 12) * scale);
            int32_t bx1 = (int32_t)ceil(rd_le64(buf + 20) * scale);
            int32_t by1 = (int32_t)ceil(rd_le64(buf + 28) * scale);
            if (bx1 < clip_bb[0] || bx0 > clip_bb[2] || by1 < clip_bb[1] || by0 > clip_bb[3]) { nfeat++; continue; }
        }
        if (nparts > rcap) { rcap = nparts + 16; rlen = (int *)xrealloc(rlen, rcap * sizeof(int)); }
        for (p = 0; p < nparts; p++) {
            uint32_t s0 = rd_le32(buf + 44 + (size_t)p * 4);
            uint32_t s1 = (p + 1 < nparts) ? rd_le32(buf + 44 + (size_t)(p + 1) * 4) : npts;
            uint32_t k, cnt;
            const uint8_t *pts = buf + 44 + (size_t)nparts * 4;
            if (s1 <= s0 || s1 > npts) continue;
            cnt = s1 - s0;
            if (cnt < 3) continue;
            if (clipped) {
                shp_dring_t cr;
                int outn;
                if (ringcap < (size_t)cnt * 2) {
                    ringcap = (size_t)cnt * 2;
                    ring = (int32_t *)xrealloc(ring, ringcap * sizeof(int32_t));
                }
                for (k = 0; k < cnt; k++) {
                    double x = rd_le64(pts + ((size_t)(s0 + k) * 2) * 8);
                    double y = rd_le64(pts + ((size_t)(s0 + k) * 2 + 1) * 8);
                    ring[2 * k]     = (int32_t)floor(x * scale + 0.5);
                    ring[2 * k + 1] = (int32_t)floor(y * scale + 0.5);
                }
                if (cnt > 3 && ring[0] == ring[2 * cnt - 2] && ring[1] == ring[2 * cnt - 1]) cnt--;
                if (cnt < 3) continue;
                if (!shp_clip_ring(ring, (int)cnt, cb, &cr)) continue;
                GROW(all, nall + (size_t)cr.n * 2, allcap, 4096);
                outn = shp_emit_ring(&cr, all + nall);
                xfree(cr.p);
                if (outn >= 3) {
                    nall += (size_t)outn * 2;
                    rlen[nr++] = outn;
                }
            } else {
                GROW(all, nall + (size_t)cnt * 2, allcap, 4096);
                for (k = 0; k < cnt; k++) {
                    double x = rd_le64(pts + ((size_t)(s0 + k) * 2) * 8);
                    double y = rd_le64(pts + ((size_t)(s0 + k) * 2 + 1) * 8);
                    all[nall + 2 * k]     = (int32_t)floor(x * scale + 0.5);
                    all[nall + 2 * k + 1] = (int32_t)floor(y * scale + 0.5);
                }
                if (cnt > 3 && all[nall] == all[nall + 2 * cnt - 2] && all[nall + 1] == all[nall + 2 * cnt - 1]) cnt--;
                if (cnt >= 3) {
                    nall += (size_t)cnt * 2;
                    rlen[nr++] = (int)cnt;
                }
            }
        }
        if (nr) {
            obj_add_rings(SC_WATER, nr > 1 ? SOF_RINGS : 0, 0, all, rlen, (int)nr);
            npoly++;
        }
        nfeat++;
    }
    fclose(f);
    xfree(buf);
    xfree(all);
    xfree(ring);
    xfree(rlen);
    if (clipped) {
        printf("      shapefile: %s -> %u water polygon(s), kept from %u features, clipped to map bbox in %.1f s\n",
               path, npoly, nfeat, now_s() - t0);
        mm_logf("[1/6] shapefile %s: %u water polygons kept from %u features, clipped to map bbox in %.1f s",
                path, npoly, nfeat, now_s() - t0);
    } else {
        printf("      shapefile: %s -> %u water polygon(s) (%u features) in %.1f s\n", path, npoly, nfeat, now_s() - t0);
        mm_logf("[1/6] shapefile %s: %u water polygons (%u features) in %.1f s", path, npoly, nfeat, now_s() - t0);
    }
}
