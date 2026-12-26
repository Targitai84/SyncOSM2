#ifndef TILES_H
#define TILES_H

/*
 * Cell cache. The cells of a SyncOSM 2.0 map (smap.h) exist on demand: a
 * cell is created when the view needs it, a background thread reads and
 * inflates it and turns it into GPU-ready vertex arrays (triangle fans for
 * areas, extruded quads for lines), the render thread uploads it into one
 * VBO and draws it. Cells that left the view are freed (a few seconds
 * later, or at once when the memory budget is reached), so the memory used
 * does not depend on the size of the map.
 */

#include <stddef.h>
#include <stdint.h>
#include "smap.h"
#include "style.h"

enum { T_NONE = 0, T_QUEUED, T_LOADING, T_CPU, T_GPU, T_EMPTY, T_FAIL };

/* vertex formats */
typedef struct { float x, y; } vtx_poly_t;                         /*  8 bytes */
typedef struct { float x, y; signed char ex, ey, pad0, pad1; } vtx_line_t;  /* 12 bytes */
#define LINE_EXT_SCALE 64.0f    /* ex/ey hold the extrusion vector * 64 */

/* labels of a cell */
enum { LK_TOWN_S = 0, LK_TOWN_M, LK_TOWN_L, LK_HOUSE, LK_STREET, LK_RIVER, LK_POI };   /* LK_POI: rank = SC_POI_* */
enum { ONEWAY_NONE = 0, ONEWAY_FWD = 1, ONEWAY_REV = 2 };
#define LABEL_NO_TEXT 0xFFFFFFFFu

typedef struct {
    uint8_t  kind;          /* LK_* */
    uint8_t  rank;          /* streets: style_road_rank() */
    uint8_t  oneway;        /* ONEWAY_* (streets) */
    uint8_t  pad;
    uint32_t text;          /* offset into tile_t.ltext, or LABEL_NO_TEXT */
    uint32_t pts;           /* first point (pair index) in tile_t.lpts */
    uint32_t npts;          /* 1 for point labels */
} label_t;

typedef struct {
    int       map;              /* smap index */
    uint64_t  key;              /* cell (band, depth, ix, iy) */
    char      name[40];         /* for the log */
    int       slot;             /* index in the cache's list */
    int       state;
    uint8_t   water_only_full;  /* 1 if only a single full-cell water rect (no land/labels) */
    unsigned  last_wanted;      /* frame number of the last selection */
    long long last_wanted_ms;   /* time of the last selection */
    unsigned  last_used;
    double    ox, oy;           /* vertex origin, mg units */
    unsigned char *cpu;         /* vertex data before upload */
    size_t    bytes;
    unsigned  vbo;
    uint32_t  boff[STYLE_MAX_GROUPS];  /* byte offset of each group */
    uint32_t  cnt[STYLE_MAX_GROUPS];   /* vertex count of each group */
    float     gbox[STYLE_MAX_GROUPS][4]; /* area groups: x0,y0,x1,y1 relative to ox,oy */
    label_t  *labels;           /* kept in CPU memory until the cell is evicted */
    int       nlabels;
    float    *lpts;             /* x,y pairs relative to ox,oy */
    char     *ltext;
    size_t    lbytes;
} tile_t;

typedef struct {
    double x0, y0, x1, y1;      /* visible rect, mg */
    int    band;                /* SMB_OV8 .. SMB_DETAIL for the zoom */
    int    hi;                  /* also SMB_HIGH (buildings, house numbers): close up */
} tiles_view_t;

/* the band of detail for a zoom */
int  tiles_band_for_zoom(double z);

typedef struct {
    int    total, gpu, cpu, queued, loading;
    size_t gpu_bytes, cpu_bytes, label_bytes;
    unsigned long loads, load_ms_total, items_total;
} tiles_stats_t;

int  tiles_init(size_t budget_bytes, int log_each);
/* UI language for the 0x1F-separated names (with fallback to the main name) */
void tiles_set_language(const char *lang);
void tiles_shutdown(void);

/*
 * Render thread, GL context current. Selects the cells for the view, queues
 * missing ones, uploads finished ones. *list receives the drawable cells.
 * Returns the number of selected cells that are still loading.
 */
int  tiles_prepare(const tiles_view_t *v, tile_t ***list, int *n);

/* 1 when the loader finished a cell since the previous call */
int  tiles_take_ready(void);

void tiles_get_stats(tiles_stats_t *s);

/* drop everything from the GPU (context loss) */
void tiles_release_gpu(void);

#endif /* TILES_H */
