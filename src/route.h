#ifndef ROUTE_H
#define ROUTE_H

/*
 * Routing on the navdb graph (A*, fastest by road class speeds), turn
 * instructions and progress along the route.
 */

#include "navdb.h"

enum {
    MV_NONE, MV_STRAIGHT, MV_SLIGHT_LEFT, MV_LEFT, MV_SHARP_LEFT, MV_SLIGHT_RIGHT,
    MV_RIGHT, MV_SHARP_RIGHT, MV_UTURN, MV_ROUNDABOUT, MV_KEEP_LEFT, MV_KEEP_RIGHT,
    MV_ARRIVE,
    MV_VIA                   /* a waypoint on the way (the route goes on) */
};

#define ROUTE_MAX_VIA 5      /* waypoints per route */

typedef struct {
    double x, y;             /* mg */
    double at_m;             /* where the route reaches it (distance from the start) */
    char   name[96];
} route_via_t;

typedef struct {
    int    type;             /* MV_* */
    int    exit_no;          /* roundabout exit, 1.. */
    int    pt;               /* index in pts where it happens */
    double at_m;             /* distance from route start */
    double angle;            /* turn angle, degrees, + = right */
    char   street[96];       /* name of the road after it */
    char   lanes[64];        /* OSM turn:lanes of the road before it ("left|through;right"), "" none */
    unsigned lanes_mask;     /* bit i: lane i (from the left) fits this maneuver */
} maneuver_t;

typedef struct {
    double     *pts;         /* x,y mg, npts points */
    double     *cum_m;       /* distance from start per point */
    double     *cum_s;       /* travel time from start per point */
    int         npts;
    double      length_m, time_s;
    maneuver_t *mv;
    int         nmv;
    double      dest_x, dest_y;
    char        dest_name[128];
    route_via_t via[ROUTE_MAX_VIA];   /* waypoints still ahead when the route was made, in order */
    int         nvia;
} route_t;

/* memory budget of the route worker's graph squares, MB (syncosm.cfg graph_mb) */
extern size_t g_route_cache_mb;

/* speeds per road class, km/h (syncosm.cfg can change them) */
extern double g_route_speed[RC_COUNT];
extern int    g_route_shortest;        /* 1: the shortest way instead of the fastest */
extern int    g_route_avoid_toll;      /* 1: avoid toll roads */

/* 0 ok, -1 no road near start, -2 no road near destination, -3 no way */
int  route_compute(const navdb_t *db, double sx, double sy, double heading,
                   double dx, double dy, route_t *out, double *ms_taken);
void route_free(route_t *r);
void route_reset(void);

/* the same through waypoints, in the given order (one leg per stop, joined
 * into one route; a waypoint becomes an MV_VIA instruction).
 * Extra error: -4 no road near a waypoint. */
int  route_compute_via(const navdb_t *db, double sx, double sy, double heading,
                       const route_via_t *via, int nvia,
                       double dx, double dy, route_t *out, double *ms_taken);

/* progress: where the car is on the route */
typedef struct {
    int    valid;
    int    piece;            /* car is between pts[piece] and pts[piece+1] */
    double px, py;           /* car projected onto the route */
    double along_m;          /* distance from route start */
    double off_m;            /* distance car - route */
    double dir_deg;          /* route direction there */
} route_pos_t;

/* search near the last position (hint = last piece, -1 = everywhere) */
void route_locate(const route_t *r, double x, double y, int hint, route_pos_t *out);

/* first maneuver after along_m (index into mv, -1 none) */
int  route_next_maneuver(const route_t *r, double along_m);

/* time left from along_m to the end, seconds */
double route_time_left(const route_t *r, double along_m);

#endif
