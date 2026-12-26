/* mapmaker: simplification and small geometry helpers */
#include "mm.h"

double mpp_at(double z) { return 156367.0 / pow(2.0, z); }   /* mg per screen pixel at a zoom */

/* Douglas-Peucker in place, keeps both ends; returns the new count */
int simplify_line(int32_t *xy, int n, double tol)
{
    static MM_TLS int *stk;
    static MM_TLS unsigned char *keep;
    static MM_TLS int cap;
    int sp = 0, i, m = 0;
    if (n < 3 || tol <= 0) return n;
    if (n > cap) {
        cap = n * 2;
        stk = (int *)xrealloc(stk, (size_t)cap * 2 * sizeof(int));
        keep = (unsigned char *)xrealloc(keep, (size_t)cap);
    }
    memset(keep, 0, (size_t)n);
    keep[0] = keep[n - 1] = 1;
    stk[sp++] = 0; stk[sp++] = n - 1;
    while (sp) {
        int b = stk[--sp], a = stk[--sp], k, best = -1;
        double ax = xy[2 * a], ay = xy[2 * a + 1], dx = xy[2 * b] - ax, dy = xy[2 * b + 1] - ay;
        double len2 = dx * dx + dy * dy, dmax = tol * tol;
        for (k = a + 1; k < b; k++) {
            double px = xy[2 * k] - ax, py = xy[2 * k + 1] - ay, d2;
            if (len2 > 0) {
                double t = (px * dx + py * dy) / len2;
                if (t < 0) t = 0; else if (t > 1) t = 1;
                px -= t * dx; py -= t * dy;
            }
            d2 = px * px + py * py;
            if (d2 > dmax) { dmax = d2; best = k; }
        }
        if (best >= 0) {
            keep[best] = 1;
            stk[sp++] = a; stk[sp++] = best;
            stk[sp++] = best; stk[sp++] = b;
        }
    }
    for (i = 0; i < n; i++) if (keep[i]) { xy[2 * m] = xy[2 * i]; xy[2 * m + 1] = xy[2 * i + 1]; m++; }
    /* drop repeated points (same integer position) */
    for (i = 1, n = 1; i < m; i++)
        if (xy[2 * i] != xy[2 * (n - 1)] || xy[2 * i + 1] != xy[2 * (n - 1) + 1]) { xy[2 * n] = xy[2 * i]; xy[2 * n + 1] = xy[2 * i + 1]; n++; }
    return n;
}

/* a closed ring (no repeated last point): split at the point farthest from
 * the first one, simplify both halves; returns the new count (< 3: gone) */
int simplify_ring(int32_t *xy, int n, double tol)
{
    static MM_TLS int32_t *tmp;
    static MM_TLS int cap;
    int far = 0, i, a, b;
    double best = -1;
    if (n < 4 || tol <= 0) return n;
    for (i = 1; i < n; i++) {
        double dx = xy[2 * i] - xy[0], dy = xy[2 * i + 1] - xy[1], d = dx * dx + dy * dy;
        if (d > best) { best = d; far = i; }
    }
    if (n + 2 > cap) { cap = (n + 2) * 2; tmp = (int32_t *)xrealloc(tmp, (size_t)cap * 8); }
    /* first half 0..far, second half far..n (n = the start again) */
    memcpy(tmp, xy, (size_t)(far + 1) * 8);
    a = simplify_line(tmp, far + 1, tol);
    memcpy(tmp + 2 * a, xy + 2 * far, (size_t)(n - far) * 8);
    tmp[2 * (a + n - far)] = xy[0];
    tmp[2 * (a + n - far) + 1] = xy[1];
    b = simplify_line(tmp + 2 * (a - 1), n - far + 2, tol);   /* starts at the far point (kept twice) */
    /* tmp[0..a) + tmp[a..a-1+b) without the closing point */
    n = a - 1 + b - 1;
    memcpy(xy, tmp, (size_t)n * 8);
    return n;
}

double ring_area2(const int32_t *xy, int n)
{
    double a = 0;
    int i;
    for (i = 0; i < n; i++) {
        int j = i + 1 == n ? 0 : i + 1;
        a += (double)xy[2 * i] * xy[2 * j + 1] - (double)xy[2 * j] * xy[2 * i + 1];
    }
    return a;
}
