#ifndef NAVDB_H
#define NAVDB_H

/*
 * Roads, search and speed cameras of a SyncOSM 2.0 map (smap.h).
 *
 * The road graph is read in squares (G0: every road, G1: main roads) into
 * caches with a memory budget; the least recently used square goes first.
 * The route worker has its own cache (g_rc in route.c), everything else
 * (snapping the car to the road, describing a tapped point) shares another
 * one behind a lock, so a long route computation never stalls the map.
 *
 * Nodes and edges are addressed by handles: level (0/1), the square and the
 * index inside it (an edge: in the square it is stored in, either end's).
 */

#include <stdint.h>
#include <stddef.h>
#include "smformat.h"

/* ---- handles */
typedef uint64_t nid_t;                  /* node */
typedef uint64_t eid_t;                  /* edge */
#define NID_NONE ((uint64_t)-1)
#define H_MAKE(map, level, ix, iy, idx) (((uint64_t)(level) << 63) | ((uint64_t)((map) & 0xFF) << 55) | ((uint64_t)(iy) << 42) | ((uint64_t)(ix) << 29) | (uint64_t)(idx))
#define H_LEVEL(h) ((int)((h) >> 63))
#define H_MAP(h)   ((int)(((h) >> 55) & 0xFF))
#define H_IY(h)    ((uint32_t)(((h) >> 42) & 0x1FFFu))
#define H_IX(h)    ((uint32_t)(((h) >> 29) & 0x1FFFu))
#define H_IDX(h)   ((uint32_t)((h) & 0xFFFFFFu))

/* ---- a square of the graph in memory */
typedef struct gtile gtile_t;
struct gtile {
    int               map, level;
    uint64_t          key;               /* SMB_G0 / SMB_G1 key */
    uint8_t          *raw;
    sm_graph_hdr_t    h;
    const uint64_t   *nb, *g0;
    const sm_node_t  *nodes;
    const uint32_t   *adj;
    const sm_edge_t  *edges;
    const sm_restr_t *restr;
    const sm_lanes_t *lanes;
    const uint8_t    *geom;
    const char       *str;
    int32_t          *pts;               /* G0: decoded points of every edge (lazy), x,y */
    uint32_t         *pts0;              /* first point of each edge in pts */
    size_t            bytes;
    unsigned          last_use;
    int               pins;
    gtile_t          *next;              /* hash chain */
};

typedef struct gcache gcache_t;
gcache_t *gcache_new(size_t budget_bytes);
void      gcache_free(gcache_t *c);
/* a square (pinned until gtile_unpin), NULL if the map has nothing there */
gtile_t  *gtile_get(gcache_t *c, int map, int level, uint32_t ix, uint32_t iy);
void      gtile_unpin(gtile_t *t);
size_t    gcache_bytes(const gcache_t *c);
const int32_t *gtile_edge_points(gtile_t *t, uint32_t e, int *n);   /* decoded, a..b */
const char *gtile_str(const gtile_t *t, uint32_t off);

/* the square a node handle lives in / of a position */
void      g_square_of(int level, int32_t x, int32_t y, uint32_t *ix, uint32_t *iy);
int       g_depth(int level);

/* ---- one map */
typedef struct {
    int32_t  x, y;                       /* mg */
    uint16_t maxspeed;                   /* km/h, 0 = unknown */
    int16_t  dir;                        /* direction it watches, degrees from north; -1 any */
    uint32_t pad;
} nav_cam_t;

typedef struct { uint32_t ncams; } navdb_counts_t;

typedef struct { uint32_t cell; uint32_t town; } nav_tcell_t;
typedef struct { uint32_t off;  uint32_t town; } nav_ttok_t;

typedef struct {
    int             map;                 /* smap index */
    navdb_counts_t  h;
    nav_cam_t      *cams;                /* every speed camera of the map */
    const sm_town_t *towns;              /* SMB_TOWNS of the map */
    uint32_t        ntowns;
    const char     *tstr;                /* its strings */
    uint8_t        *townblock;
    nav_tcell_t    *tgrid;               /* towns sorted by depth-10 spatial cell */
    nav_ttok_t     *ttok;                /* town name words sorted for binary search */
    uint32_t        nttok;
    sm_portal_t    *portals;             /* SMB_PORTALS: border portal nodes (G1) */
    uint32_t        nportals;
    int             unofficial;          /* 1: an unofficial map (version.txt) */
} navdb_t;

int  navdb_open(navdb_t *db, int map);   /* towns + cameras + portals; 0 ok */
void navdb_close(navdb_t *db);
void navdb_shutdown(void);               /* free the global caches (search cache, graph, portals) */

/* ---- cross-map routing: every opened map and the portal links */
void navdb_set_list(navdb_t *dbs, int n);
int  navdb_count(void);
navdb_t *navdb_at(int i);
int  navdb_link_portals(void);           /* match portals of different maps by (x,y); returns link count */
/* the same node (same coordinates) in the other maps: handles of their G1 nodes */
int  navdb_portal_links(nid_t h, nid_t *out, int max);

double nav_m_per_mg(double y);

/* ---- the road near a point */
typedef struct {
    eid_t  edge;                         /* the edge (in the square of its node a) */
    nid_t  a, b;                         /* its ends */
    int    piece;                        /* polyline piece k: points[k]..points[k+1] */
    double t;                            /* 0..1 along that piece */
    double px, py;                       /* projected point, mg */
    double dist_m;
    double along_m;                      /* metres from a to the point */
    double dir_deg;                      /* direction of the piece a->b */
    double len_m;
    int    cls, flags, maxspeed, npts;
    char   name[96];
} nav_snap_t;

/* need_name: 1 only named roads; 2 only roads of the main network (routing).
 * c: the cache to use (must be non-NULL; navdb_nearest uses the shared one) */
int navdb_nearest_c(gcache_t *c, const navdb_t *db, double x, double y, double max_m, double heading,
                    int need_name, nav_snap_t *out);
int navdb_nearest(const navdb_t *db, double x, double y, double max_m, double heading,
                  int need_name, nav_snap_t *out);

/* ---- search: results sorted by relevance; returns the count */
typedef struct {
    int    kind;                         /* 0 town, 1 street, 2 house, 3 POI */
    int    cls;                          /* POI: SC_POI_* */
    char   title[96];
    char   sub[64];
    double x, y;
    double dist_m;
} nav_hit_t;

/* the same in every opened map, merged by relevance (town/street/house/POI) */
int  navdb_search_all(const char *query, double refx, double refy, nav_hit_t *out, int max);
/* POIs: of one class (cls >= 0) or any, whose name has the words (words
 * NULL: any name), nearest first, up to max_m away; returns the count */
int  navdb_poi_search(const navdb_t *db, int cls, const char *words, double refx, double refy,
                      double max_m, nav_hit_t *out, int max);
void navdb_describe(const navdb_t *db, double x, double y, char *title, size_t tcap, char *sub, size_t scap);

/* UI language for 0x1F-separated names (with fallback to the main name) */
void navdb_set_language(const char *lang);
const char *navdb_name(int map, const char *s, char *buf, size_t cap);

#endif
