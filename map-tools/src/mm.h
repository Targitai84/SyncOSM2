#ifndef MM_H
#define MM_H
/*
 * mapmaker: .osm.pbf -> SyncOSM 2.0 map folder. Shared declarations.
 *
 *   mm_pbf.c       reading .osm.pbf (relations, nodes, ways), node store
 *   mm_classify.c  OSM tags -> what we keep (drawing class, road, POI ...)
 *   mm_geom.c      simplification, clipping
 *   mm_graph.c     the road graph: nodes, edges, G0 squares, G1 main roads
 *   mm_search.c    towns, streets, houses
 *   mm_cells.c     drawing cells per band of detail
 *   mm_write.c     .smi / .smr files
 *   mm_check.c     reads a map back and checks every block
 *   mm_main.c      command line, the steps
 */

#include "compat.h"
#include "../../src/smformat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#define R_EARTH 6371000.0

/* ------------------------------------------------------------ util */

#if defined(__GNUC__)
__attribute__((noreturn))
#endif
void  die(const char *fmt, ...);
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t s);
void *xrealloc(void *p, size_t n);
void  xfree(void *p);                /* for every x*alloc block */
void  tmp_files_on(const char *dir); /* big arrays in temp files */
size_t tmp_files_peak(void);
size_t tmp_files_current(void);      /* big-array bytes mapped right now */
/* diagnostic log file (timestamped lines, flushed every line; off until opened) */
void mm_log_open(const char *path);
void mm_logf(const char *fmt, ...);
void mm_log_close(void);
char *xstrdup(const char *s);
double now_s(void);

/* diagnostics: call counters and console progress (to find the slow parts) */
typedef struct {
    uint64_t node_xy_calls, node_xy_hits;
    uint64_t gid_of_calls, gid_of_hits;
    uint64_t pir_calls, pir_verts;
    uint64_t sea_pir_calls, sea_pir_verts;
} mm_count_t;
extern mm_count_t g_mc;
void mm_count_snap(void);                       /* remember the counters for the next report */
void mm_count_log(const char *what, double t0, const char *detail);
void mm_progress(const char *what, uint64_t done, uint64_t total, const char *extra, int *last_pct);
void mm_progress_end(void);

#define GROW(ptr, n, cap, init) do { \
    if ((size_t)(n) >= (size_t)(cap)) { \
        size_t nc_ = (cap) ? (size_t)(cap) * 2 : (size_t)(init); \
        while (nc_ <= (size_t)(n)) nc_ *= 2; \
        (ptr) = xrealloc((ptr), nc_ * sizeof(*(ptr))); (cap) = nc_; } } while (0)

/* growing byte buffer */
typedef struct { uint8_t *p; size_t n, cap; } buf_t;
void buf_put(buf_t *b, const void *d, size_t n);
void buf_u8(buf_t *b, unsigned v);
void buf_varint(buf_t *b, uint64_t v);
void buf_zz(buf_t *b, int64_t v);
void buf_free(buf_t *b);

/* string pool: deduplicated, id 0 = "" */
uint32_t str_add(const char *s);
const char *str_get(uint32_t id);
const char *str_get_main(uint32_t id);
void str_worker_begin(void);
void *str_worker_take(void);
void str_worker_merge(void *tab);
uint32_t str_worker_map(void *tab, uint32_t id);
void str_worker_free(void *tab);

/* mg <-> geo, metres per mg unit at y */
void   geo_to_mg(double lat, double lon, int32_t *x, int32_t *y);
void   mg_to_geo(int32_t x, int32_t y, double *lat, double *lon);
double m_per_mg(double y);

/* ------------------------------------------------------------ options */

typedef struct {
    char   out[512];                /* the map folder */
    char   name[48];
    char   langs[SM_MAX_LANGS][4];
    int    nlangs;
    double region_mb;               /* split regions above this much raw data */
    int    verbose;
    double bbox_opt[4];             /* -bbox lat0,lon0,lat1,lon1 */
    int    has_bbox;
    double margin_km;               /* buffer around the bbox (default 20 km) */
    int    no_sea;                  /* -nosea: skip generated sea and automatic shapefile water */
} opts_t;
extern opts_t g_opt;

/* ------------------------------------------------------------ what is kept */

/* drawable objects (areas, lines, points); roads are also in g_roads */
typedef struct {
    uint8_t  cls, flags;            /* SC_*, SOF_* */
    uint16_t nrings;                /* rings of an area (lines, points: 1) */
    uint32_t label;                 /* string id, 0 none */
    uint64_t pts;                   /* first x/y coordinate in the geometry spool */
    uint32_t npts;                  /* all rings together */
    uint32_t rings;                 /* nrings > 1: first entry in g_ringlen */
    int32_t  bb[4];
} obj_t;

extern obj_t   *g_obj;
extern size_t   g_nobj;
extern uint64_t g_npts;             /* total point coordinates written to the geometry spool */
extern uint32_t *g_ringlen;
extern size_t   g_nringlen;

uint32_t obj_add(int cls, int flags, uint32_t label, const int32_t *xy, int n);   /* returns the index */
uint32_t obj_add_rings(int cls, int flags, uint32_t label, const int32_t *xy, const int *rlen, int nrings);
const int32_t *obj_points_load(const obj_t *o); /* thread-local buffer, valid until next call in this thread */
void obj_points_tls_free(void);
void obj_store_sync(void);
void obj_store_finish(void);
void obj_store_cleanup(void);

/* roads: ways the graph is made from */
typedef struct {
    int64_t  id;
    uint64_t ref0;                  /* first node id in g_rrefs */
    uint32_t nref;
    uint8_t  rc, maxspeed;
    uint16_t flags;                 /* SEF_* */
    uint8_t  main;                  /* motorway .. secondary and their links */
    uint8_t  pad[3];
    uint32_t name;                  /* string id */
    uint32_t is_in, is_in_city, addr_city; /* optional street-to-place hints */
    uint32_t lanes_f, lanes_b;      /* string ids */
} road_t;
extern road_t  *g_roads;
extern size_t   g_nroads;
extern int64_t *g_rrefs;
extern uint64_t g_nrrefs;

typedef struct { int32_t x, y; int64_t id; uint32_t name; uint8_t size; uint8_t district; } place_t;   /* size 0..3 */
extern place_t *g_places;
extern size_t   g_nplaces;

typedef struct { int32_t x, y; uint32_t num, street, place, is_in, is_in_city, city; } house_t;
extern house_t *g_houses;
extern size_t   g_nhouses;

typedef struct { int32_t x, y; uint8_t cls; uint32_t name; } poi_t;
extern poi_t   *g_pois;
extern size_t   g_npois;

typedef struct { int32_t x, y; int maxspeed, dir; } cam_t;
extern cam_t   *g_cams;
extern size_t   g_ncams;

typedef struct { int64_t from_way, via_node, to_way; int only; } restr_t;
extern restr_t *g_restr;
extern size_t   g_nrestr;

extern int64_t *g_barriers;         /* node ids that close a road (sorted after reading) */
extern size_t   g_nbarriers;

/* ------------------------------------------------------------ steps */

/* mm_pbf.c */
void pbf_read_all(char **files, int nfiles);
int  pbf_header_bbox(char **files, int nfiles, double bb[4]); /* lat0,lon0,lat1,lon1; 1 if any */
void pbf_set_crop(const double bb[4], double margin_km);
void pbf_core_bbox(int32_t bb[4]);
int  pbf_crop_bbox(int32_t bb[4]);            /* 1 if pbf_set_crop() set a crop rectangle */
int  pbf_data_bbox(int32_t bb[4]);           /* 1 if any node was read */
uint64_t pbf_crop_dropped(void);
int  node_xy(int64_t id, int32_t *xy);       /* 1 if known */
int  node_xy_q(int64_t id, int32_t *xy);     /* same, no counter (for threads) */
void nodes_free(void);

/* mm_classify.c: called by the reader with the current tags */
typedef struct { const char *k, *v; int kl, vl; } tag_t;
void classify_set_tags(const tag_t *t, int n);
const char *tagz(const char *k);              /* value as C string or NULL */
int  tag_is(const char *k, const char *v);
uint32_t name_label(void);                    /* main name + languages, string id */
void classify_node(int64_t id, int32_t x, int32_t y);
void classify_way(int64_t id, const int64_t *refs, int nref, const int32_t *xy, int n);
void classify_stats(void);
typedef struct {
    void *bounds; size_t nbounds;
    void *strtab;
    obj_t *obj; size_t nobj;
    uint64_t npts;
    uint32_t *ringlen; size_t nringlen;
    road_t *roads; size_t nroads;
    int64_t *rrefs; uint64_t nrrefs;
    place_t *places; size_t nplaces;
    house_t *houses; size_t nhouses;
    poi_t *pois; size_t npois;
    long cnt_lanes;
    int32_t *lpts; size_t nlpts;
} classify_worker_out_t;
void classify_worker_begin(void);
void classify_worker_end(classify_worker_out_t *out);
void classify_worker_merge(classify_worker_out_t *in);
void roads_refs_free(void);
void graph_restrictions_free(void);
int  classify_area_class(void);               /* for multipolygons: SC_* area class or 0 */

/* mm_sea.c */
void sea_build(void);
void shp_read_water(const char *path, const int32_t *clip_bb); /* clip x0,y0,x1,y1 (mg) or NULL */

/* mm_geom.c */
int    simplify_line(int32_t *xy, int n, double tol);         /* returns the new count */
int    simplify_ring(int32_t *xy, int n, double tol);
double ring_area2(const int32_t *xy, int n);                   /* twice the signed area */
double mpp_at(double zoom);                                    /* mg per pixel at a zoom */

/* mm_graph.c */
void graph_build(void);
void graph_index_tiles_by_region(uint16_t (*region_of)(int32_t x, int32_t y), size_t nreg);
void graph_write_g0_r(size_t region_idx, void (*put)(uint64_t key, const buf_t *b));
void graph_write_g1(void (*put)(uint64_t key, const buf_t *b));
void graph_write_portals(buf_t *out, const int32_t *core_bb);
void graph_estimate(void (*add)(int32_t x, int32_t y, double bytes));

/* mm_search.c */
void search_prepare_roads(void); /* before graph drops the PBF node index */
void search_build(void);
void search_add_boundary(uint32_t name, uint32_t place, int64_t place_node,
                         const int32_t *xy, const int *rlen, const uint8_t *inner, int nrings);
void search_prepare_classify(void);
void search_bound_begin(void);
void search_bound_take(void *out);
void search_bound_merge(void *out);
void search_write_towns(buf_t *out, uint16_t (*region_of)(int32_t x, int32_t y));
void search_index_regions(uint16_t (*region_of)(int32_t x, int32_t y), size_t nreg);
void search_write_streets_r(size_t region_idx, void (*put)(uint64_t key, const buf_t *b));
void search_write_pois_r(size_t region_idx, buf_t *out);
void search_write_cams_r(size_t region_idx, buf_t *out);
void search_write_name_index(void (*put)(int kind, uint64_t key, const buf_t *b));
uint32_t search_ntowns(void);

/* mm_cells.c */
void cells_build_grid(void);
void cells_free_grid(void);
void cells_tls_free(void);
void cells_write_band(int band, uint64_t region_key, int region_depth, void (*put)(uint64_t key, const buf_t *b));
void cells_stats(void);

/* mm_write.c */
typedef struct smfile smfile_t;
smfile_t *smf_open(const char *path, int ftype, uint64_t key);
void smf_put(smfile_t *f, int kind, uint64_t key, const buf_t *b);
uint32_t smf_close(smfile_t *f, const int32_t *bbox);          /* returns the file size */
void make_dir(const char *path);
size_t mm_deflate(const unsigned char *in, size_t n, unsigned char *out, size_t cap);
uint32_t mm_crc32(const void *p, size_t n);
int  mm_inflate(const uint8_t *in, size_t n, uint8_t *out, size_t outn);

/* mm_check.c */
int map_check(const char *dir);

/* a point inside a square (key band 0) */
static inline int in_square(int32_t x, int32_t y, uint64_t key)
{
    int d = SM_KEY_DEPTH(key);
    int64_t x0 = sm_x0(d, SM_KEY_IX(key)), y0 = sm_x0(d, SM_KEY_IY(key)), s = sm_side(d);
    return x >= x0 && x < x0 + s && y >= y0 && y < y0 + s;
}

#endif
