#ifndef RENDER_H
#define RENDER_H

#include "tiles.h"

typedef struct {
    double cx, cy;      /* look-at point, mg units */
    double mpp;         /* mg units per pixel (at the look-at point) */
    int    w, h;        /* viewport in pixels */
    double bearing;     /* map rotation: this direction points up, degrees */
    double tilt;        /* 0 = flat map, 45 = pseudo 3D */
    double ofs_y;       /* look-at point this many pixels below the screen centre */
    double pp_x, pp_y;  /* the whole picture shifted by this (pixels, y down); 0 on screen */
    int    persp_h;     /* perspective as for a screen this high; 0: h */
} camera_t;

#define MPP_Z0 156367.0          /* units per pixel at zoom 0 */

double cam_zoom(const camera_t *c);              /* web zoom level */

/* world (mg) -> screen pixels (y down). 0 when the point is behind the eye */
int    cam_project(const camera_t *c, double x, double y, float *sx, float *sy);
/* screen pixels -> ground point (mg). Points above the horizon are clamped */
void   cam_unproject(const camera_t *c, double sx, double sy, double *x, double *y);
/* 3x3 column-major matrix (dx, dy, 1) -> clip (x, y, w), d = world - look-at */
void   cam_matrix(const camera_t *c, float m[9]);
/* bounding box of the ground the screen shows */
void   cam_view_bbox(const camera_t *c, double *x0, double *y0, double *x1, double *y1);
void   cam_set_zoom(camera_t *c, double z);

/* Map cache: the map layer is drawn into a texture larger than the screen
 * now and then, and every frame that texture is drawn through the current
 * camera (the ground is flat, so a move, a turn or a tilt is exact). */
int  render_cache_begin(const camera_t *screen, camera_t *fbo_cam); /* 0: drawing into it now */
void render_cache_end(void);                    /* back to the screen */
int  render_cache_valid(void);
int  render_cache_usable(void);                 /* 0 when FBOs do not work here */
const camera_t *render_cache_cam(void);
int  render_cache_covers(const camera_t *screen); /* the screen still lies inside it */
void render_cache_draw(const camera_t *screen);
void render_clear(const camera_t *cam);         /* screen to the map background */

int  render_init(int has_stencil);
void render_shutdown(void);

typedef struct {
    int draws;          /* draw calls */
    int tiles;
    double ms;          /* CPU time spent issuing the frame */
    long verts_drawn;   /* vertices actually drawn */
    long verts_loaded;  /* vertices of the cells in the frame (all groups) */
} render_stats_t;

void render_frame(const camera_t *cam, tile_t **tiles, int n, render_stats_t *st);

/* GPS arrow at (x, y) mg units, heading in degrees (0 = north, clockwise);
 * stale: drawn in the theme's grey */
void render_car(const camera_t *cam, double x, double y, double heading, int stale);

/* the route: polyline in mg, drawn from point `from` (with the car's
 * projected point as its first vertex) */
void render_route_set(const double *pts, int npts);
void render_route(const camera_t *cam, int from_piece, double fx, double fy, uint32_t fill, uint32_t casing);

/* pseudo 3D: fade the far part of the map */
void render_haze(const camera_t *cam);

/* a pin standing on the ground at (x, y): tap marker / destination */
void render_pin(const camera_t *cam, double x, double y, uint32_t color);
/* speed camera signs at screen points (pixels, y down), sxy = x0,y0,x1,y1,... */
void render_cameras(const camera_t *cam, const float *sxy, int count);
/* POI icons (SC_POI_* classes) at screen points, pixels, y down */
void render_pois(const camera_t *cam, const float *sxy, const unsigned char *cls, int count);

#endif
