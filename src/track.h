#ifndef TRACK_H
#define TRACK_H

/*
 * Smooth car marker between NAV fixes (about one per second).
 *
 * Between fixes the pose is predicted from the last fix with constant speed
 * and constant turn rate, so the arrow (and the map in follow mode) moves
 * every frame instead of jumping once a second. When a new fix arrives, the
 * difference between the shown pose and the new prediction is not applied at
 * once but fades out over ~0.4 s, so there is no visible snap either.
 */

typedef struct {
    double x, y;        /* mg units */
    double heading;     /* degrees, 0 = north, clockwise */
} track_pose_t;

typedef struct {
    int    lead_ms;     /* show the car this much ahead of the last fix age (NAV latency) */
    int    max_predict_ms; /* stop extrapolating after this long without a fix */
    int    blend_ms;    /* correction fade time constant */
} track_cfg_t;

void track_config(const track_cfg_t *c);
void track_reset(void);

/* a new fix: position in mg units, mg units per metre at this latitude */
void track_fix(double x, double y, double heading, double speed_kmh,
               double mg_per_m, long long t_ms);

/* pose to draw at time now; returns 1 while the pose still changes
 * (moving or a correction still fading), 0 when it is at rest */
int  track_pose(long long now, track_pose_t *out);

#endif
