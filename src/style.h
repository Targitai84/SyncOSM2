#ifndef STYLE_H
#define STYLE_H

/*
 * Map style, loaded from syncosm_style.xml (see the comment at its top).
 *
 * Groups are geometry buckets inside a cached cell (one vertex range per
 * group); they are fixed after style_load(). Layers are the draw passes of
 * the current theme in bottom-to-top order; several layers may draw the same
 * group (road casing + road fill). Themes switch at run time.
 *
 * "zoom" everywhere is the usual web zoom level:
 *     zoom = log2(156367 / units_per_pixel)    (navit mg units)
 */

#include <stdint.h>

enum { GEOM_POLY = 1, GEOM_LINE = 2 };
enum { PASS_FILL = 0, PASS_CASING = 1, PASS_LINE = 2 };

#define STYLE_MAX_GROUPS 48
#define STYLE_MAX_THEMES 8

typedef struct {
    char name[32];
    int  kind;              /* GEOM_POLY / GEOM_LINE */
    int  rank;              /* road-rank: 0 = no name labels */
    int  waterway;          /* river name labels */
} style_group_t;

typedef struct {
    int      group;
    int      pass;
    uint32_t rgb;           /* 0xRRGGBB */
    uint32_t rgb_low;       /* colour below zoom_hi_color (0 = same as rgb) */
    float    zoom_hi_color;
    float    zmin;          /* visible from this zoom */
    float    za, wa, zb, wb;/* width wa px at zoom za, wb at zb (geometric) */
    float    wmin;          /* lower clamp for the width */
    float    extra;         /* casing: px added on each side of the fill width */
    int      fill_layer;    /* casing: index of the matching line layer */
} style_layer_t;

extern const style_group_t *g_style_groups;
extern int                  g_style_ngroups;
extern const style_layer_t *g_style_layers;     /* current theme */
extern int                  g_style_nlayers;

/* tries each path, then the built-in copy; 0 on success */
int         style_load(const char *const *paths, int npaths);
/* switch theme by name; 0 if it exists */
int         style_set_theme(const char *name);
const char *style_theme(void);
int         style_theme_names(char *buf, int cap);  /* "day,night" */

int      style_group_of_type(uint32_t cls);        /* SC_* (SC_COUNT: ramp); -1: not drawn */
uint32_t style_class_by_name(const char *name);
uint32_t style_background(void);
float    style_line_width(const style_layer_t *l, float zoom);  /* px, full width */
uint32_t style_color(const style_layer_t *l, float zoom);
int      style_road_rank(int group);     /* 0: not a road that gets a name label */
int      style_is_waterway(int group);
void     style_car_colors(uint32_t *fill, uint32_t *outline, uint32_t *stale);

#endif /* STYLE_H */
