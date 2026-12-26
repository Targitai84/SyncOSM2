/*
 * track.c -- dead reckoning of the car marker between NAV fixes.
 *
 * Model: constant speed v and constant turn rate w since the last fix
 * (heading measured clockwise from north, x east, y north):
 *   h(t) = h0 + w t
 *   x(t) = x0 + v/w (cos h0 - cos h(t))      (w != 0)
 *   y(t) = y0 + v/w (sin h(t) - sin h0)
 * Turn rate comes from the heading change between the last two fixes, so in
 * a bend the arrow follows the bend instead of running off along the tangent.
 *
 * Correction: at a new fix the shown pose differs from the new prediction by
 * e. The shown pose is prediction + e * exp(-age / blend), i.e. the jump is
 * spread over a few frames. A big difference (> 60 m, e.g. after a tunnel or
 * a long gap) is applied at once.
 */

#include "track.h"

#include <math.h>
#include <string.h>

#define DEG2RAD (M_PI / 180.0)

static track_cfg_t g_cfg = { 250, 1500, 400 };

static struct {
    int       have;
    double    x0, y0, h0;       /* last fix, mg / degrees */
    double    v;                /* mg units per ms */
    double    w;                /* degrees per ms */
    long long t0;
    double    ex, ey, eh;       /* correction still to fade out */
    long long tprev;            /* previous fix, for the turn rate */
    double    hprev;
} g;

void track_config(const track_cfg_t *c)
{
    g_cfg = *c;
    if (g_cfg.blend_ms < 1) g_cfg.blend_ms = 1;
    if (g_cfg.max_predict_ms < 0) g_cfg.max_predict_ms = 0;
}

void track_reset(void)
{
    memset(&g, 0, sizeof(g));
}

static double wrap180(double a)
{
    while (a > 180.0) a -= 360.0;
    while (a < -180.0) a += 360.0;
    return a;
}

/* prediction from the current fix, without correction */
static void predict(long long now, track_pose_t *p)
{
    double dt = (double)(now - g.t0) + g_cfg.lead_ms;
    if (dt < 0) dt = 0;
    if (dt > g_cfg.max_predict_ms + g_cfg.lead_ms) dt = g_cfg.max_predict_ms + g_cfg.lead_ms;
    if (g.v <= 0.0) {
        p->x = g.x0;
        p->y = g.y0;
        p->heading = g.h0;
        return;
    }
    if (fabs(g.w) < 1e-5) {                 /* < 0.01 deg/s: straight */
        double h = g.h0 * DEG2RAD;
        p->x = g.x0 + g.v * dt * sin(h);
        p->y = g.y0 + g.v * dt * cos(h);
        p->heading = g.h0;
    } else {
        double h0 = g.h0 * DEG2RAD, h1 = (g.h0 + g.w * dt) * DEG2RAD;
        double r = g.v / (g.w * DEG2RAD);   /* mg units, signed */
        p->x = g.x0 + r * (cos(h0) - cos(h1));
        p->y = g.y0 + r * (sin(h1) - sin(h0));
        p->heading = g.h0 + g.w * dt;
    }
    p->heading = fmod(p->heading + 360.0, 360.0);
}

static double fade(long long now)
{
    double age = (double)(now - g.t0);
    if (age < 0) age = 0;
    return exp(-age / g_cfg.blend_ms);
}

void track_fix(double x, double y, double heading, double speed_kmh,
               double mg_per_m, long long t)
{
    track_pose_t shown, pred;
    int had = g.have;
    double v_ms = speed_kmh > 0 ? speed_kmh / 3.6 : 0.0;   /* m/s */
    double f = 0.0;

    if (had) {
        track_pose(t, &shown);              /* what is on screen right now */
        f = 1.0;
    }

    /* turn rate from the last two fixes; nothing when (nearly) standing */
    if (had && v_ms > 1.5 && t > g.tprev && t - g.tprev < 3000) {
        double w = wrap180(heading - g.hprev) / (double)(t - g.tprev);   /* deg/ms */
        const double wmax = 50.0 / 1000.0;                                /* 50 deg/s */
        if (w > wmax) w = wmax;
        if (w < -wmax) w = -wmax;
        g.w = 0.5 * g.w + 0.5 * w;
    } else {
        g.w = 0.0;
    }
    g.tprev = t;
    g.hprev = heading;

    g.x0 = x;
    g.y0 = y;
    g.h0 = heading;
    g.v = v_ms > 0.5 ? v_ms * mg_per_m / 1000.0 : 0.0;     /* below ~2 km/h: standing */
    g.t0 = t;
    g.have = 1;

    g.ex = g.ey = g.eh = 0.0;
    if (had && f > 0.0) {
        predict(t, &pred);
        g.ex = shown.x - pred.x;
        g.ey = shown.y - pred.y;
        g.eh = wrap180(shown.heading - pred.heading);
        if (hypot(g.ex, g.ey) > 60.0 * mg_per_m) {     /* jumped: no smoothing */
            g.ex = g.ey = 0.0;
            g.eh = 0.0;
        }
    }
}

int track_pose(long long now, track_pose_t *out)
{
    double f;
    int busy;
    if (!g.have) return 0;
    predict(now, out);
    f = fade(now);
    out->x += g.ex * f;
    out->y += g.ey * f;
    out->heading = fmod(out->heading + g.eh * f + 360.0, 360.0);
    busy = (g.v > 0.0 && now - g.t0 < g_cfg.max_predict_ms) ||
           (f > 0.01 && (fabs(g.ex) + fabs(g.ey) > 0.05 || fabs(g.eh) > 0.2));
    return busy;
}
