#ifndef SMFORMAT_H
#define SMFORMAT_H
/*
 * SyncOSM 2.0 map format. Shared by mapmaker (writes) and
 * syncosm (reads). Little-endian, every struct here is written as is.
 *
 * A map is a folder: index.smi (overview cells, main-road graph, towns,
 * the region list) and one .smr file per region. Every file is a header, a
 * directory of blocks and the blocks, each compressed on its own (raw
 * deflate), so a reader needs the header + directory and then reads single
 * blocks by offset.
 *
 * Coordinates: "mg" units, the spherical Mercator navit used:
 *   x = R * lon (radians), y = R * ln(tan(pi/4 + lat/2)), R = 6371000.
 * Quadtree: the square [-2^25, 2^25) on both axes; a square of depth d has
 * the side 2^(26-d) and indexes ix, iy from the low corner (iy grows north).
 */

#include <stdint.h>

#define SM_MAGIC      0x4D534F53u      /* "SOSM" */
#define SM_VERSION    1
#define SM_WORLD_LOG  26               /* the world square is 2^26 wide */
#define SM_WORLD_MIN  (-(1 << 25))

/* ------------------------------------------------------------ keys */

/* a quadtree square: depth 0..28, ix/iy below 2^depth; band for cells */
#define SM_KEY(band, depth, ix, iy) \
    (((uint64_t)(band) << 61) | ((uint64_t)(depth) << 56) | ((uint64_t)(iy) << 28) | (uint64_t)(ix))
#define SM_KEY_BAND(k)  ((int)((k) >> 61))
#define SM_KEY_DEPTH(k) ((int)(((k) >> 56) & 31))
#define SM_KEY_IY(k)    ((uint32_t)(((k) >> 28) & 0x0FFFFFFFu))
#define SM_KEY_IX(k)    ((uint32_t)((k) & 0x0FFFFFFFu))

static inline int64_t sm_side(int depth) { return (int64_t)1 << (SM_WORLD_LOG - depth); }
static inline int64_t sm_x0(int depth, uint32_t ix) { return (int64_t)SM_WORLD_MIN + (int64_t)ix * sm_side(depth); }
static inline uint32_t sm_index(int depth, int64_t v)      /* square index of a coordinate */
{
    int64_t i = (v - SM_WORLD_MIN) >> (SM_WORLD_LOG - depth);
    if (i < 0) i = 0;
    if (i >= ((int64_t)1 << depth)) i = ((int64_t)1 << depth) - 1;
    return (uint32_t)i;
}

/* ------------------------------------------------------------ files */

enum { SMF_INDEX = 1, SMF_REGION = 2 };

typedef struct {
    uint32_t magic, version, ftype, nblocks;
    uint64_t key;                    /* region: its square (band 0); index: 0 */
    int32_t  bbox[4];                /* data extent x0,y0,x1,y1 */
    uint32_t dir_off;                /* the directory: nblocks sm_dirent_t, not compressed */
    uint32_t flags;
    uint32_t created;                /* unix time */
    uint32_t reserved[5];
} sm_header_t;                       /* 72 bytes */

typedef struct {
    uint32_t kind;                   /* SMB_* */
    uint32_t method;                 /* 0 stored, 8 raw deflate */
    uint64_t key;
    uint32_t off, csize, usize, crc; /* crc32 of the uncompressed block */
} sm_dirent_t;                       /* 32 bytes, sorted by (kind, key) */

enum {
    SMB_INFO = 1,     /* index: sm_info_t + the region list (sm_region_t[]) */
    SMB_CELL,         /* key = cell (band, depth, ix, iy): objects to draw */
    SMB_G0,           /* region, key = G0 square: the full road graph */
    SMB_G1,           /* index, key = G1 square: main roads */
    SMB_TOWNS,        /* index, key 0: every town of the map */
    SMB_STREETS,      /* region, key = town number: its streets and houses */
    SMB_POI,          /* region, key 0: points of interest */
    SMB_CAMS,         /* region, key 0: speed cameras */
    SMB_PORTALS,      /* index, key 0: border portal nodes (G1) for cross-map routing */
    SMB_SIDX,         /* index, key = 3-character token bucket: name words -> entity ids */
    SMB_SENT          /* index, key = page: names, coordinates and town of search entities */
};

#define SM_MAX_LANGS 4

typedef struct {
    char     name[48];               /* map name ("moldova-romania") */
    char     langs[SM_MAX_LANGS][4]; /* extra name languages, in the order names carry them */
    uint32_t nregions, ntowns;
    int32_t  bbox[4];
    uint32_t created;
    uint32_t g0_depth, g1_depth;     /* graph square depths */
    uint32_t reserved[8];
} sm_info_t;

typedef struct {
    uint64_t key;                    /* region square */
    int32_t  bbox[4];                /* its data extent */
    uint32_t file_size;
    char     file[20];               /* "r0123.smr" */
} sm_region_t;                       /* 48 bytes */

/* Names: the main name, then one per extra language, separated by 0x1F
 * ("Chișinău\x1FКишинёв\x1F"); an empty part means "same as the main". */
#define SM_NAME_SEP '\x1F'

/* ------------------------------------------------------------ drawing */

/* bands of detail: a cell of band b is drawn at zoom [zmin, zmax) */
enum { SMB_OV8, SMB_OV10, SMB_OV12, SMB_DETAIL, SMB_HIGH, SM_NBANDS };
static const struct { int depth; float zmin, zmax; int in_index; } k_sm_bands[SM_NBANDS] = {
    {  8,  0.0f,  9.0f, 1 },
    { 10,  9.0f, 11.0f, 1 },
    { 12, 11.0f, 13.0f, 0 },
    { 14, 13.0f, 99.0f, 0 },
    { 14, 15.0f, 99.0f, 0 },         /* buildings, house numbers, POIs */
};
#define SM_REGION_MAX_DEPTH 12       /* a region holds whole cells of every region band */

/* classes: what an object is for drawing (the style names them) */
enum {
    SC_NONE,
    /* areas */
    SC_WATER, SC_GREEN, SC_URBAN, SC_INDUSTRIAL, SC_CEMETERY, SC_AIRPORT, SC_PEDAREA, SC_PARKING, SC_BUILDING,
    /* lines */
    SC_MOTORWAY, SC_TRUNK, SC_PRIMARY, SC_SECONDARY, SC_TERTIARY, SC_UNCLASSIFIED, SC_RESIDENTIAL, SC_LIVING,
    SC_SERVICE, SC_TRACK, SC_PEDESTRIAN, SC_FERRY, SC_RAIL, SC_RIVER, SC_STREAM, SC_COASTLINE, SC_RUNWAY,
    SC_BORDER,
    /* points */
    SC_CITY, SC_TOWN, SC_VILLAGE, SC_HAMLET, SC_SUBURB, SC_HOUSENUM,
    SC_POI_FUEL, SC_POI_CHARGING, SC_POI_PARKING, SC_POI_HOSPITAL, SC_POI_PHARMACY, SC_POI_POLICE,
    SC_POI_HOTEL, SC_POI_SHOP, SC_POI_FOOD, SC_POI_CARREPAIR, SC_POI_CARWASH,
    SC_COUNT
};
#define SC_FIRST_LINE  SC_MOTORWAY
#define SC_FIRST_POINT SC_CITY
#define SC_FIRST_POI   SC_POI_FUEL
static inline int sc_is_area(int c)  { return c > SC_NONE && c < SC_FIRST_LINE; }
static inline int sc_is_line(int c)  { return c >= SC_FIRST_LINE && c < SC_FIRST_POINT; }
static inline int sc_is_point(int c) { return c >= SC_FIRST_POINT && c < SC_COUNT; }

/* names for the style file, and the zoom a class is drawn from at the
 * earliest (mapmaker puts a class only into the bands it can show in) */
static const struct { const char *name; float zmin; } k_sm_classes[SC_COUNT] = {
    { "none", 99 },
    { "water", 7 }, { "green", 10 }, { "urban", 10 }, { "industrial", 12 }, { "cemetery", 14 },
    { "airport", 11 }, { "pedestrian_area", 15 }, { "parking", 16 }, { "building", 16 },
    { "motorway", 7 }, { "trunk", 7 }, { "primary", 7 }, { "secondary", 9 }, { "tertiary", 11 },
    { "unclassified", 13 }, { "residential", 13 }, { "living_street", 14 }, { "service", 15 },
    { "track", 15 }, { "pedestrian", 15 }, { "ferry", 9 }, { "rail", 12 }, { "river", 9 },
    { "stream", 14 }, { "coastline", 7 }, { "runway", 12 }, { "border", 7 },
    { "city", 7 }, { "town", 9 }, { "village", 11 }, { "hamlet", 13 }, { "suburb", 13 }, { "house_number", 16 },
    { "poi_fuel", 15 }, { "poi_charging", 15 }, { "poi_parking", 16 }, { "poi_hospital", 15 },
    { "poi_pharmacy", 16 }, { "poi_police", 16 }, { "poi_hotel", 16 }, { "poi_shop", 16 },
    { "poi_food", 16 }, { "poi_car_repair", 16 }, { "poi_car_wash", 16 },
};

/* object flags */
#define SOF_LABEL    0x01            /* has a label */
#define SOF_RINGS    0x02            /* area with several rings (even-odd: holes, islands) */
#define SOF_BRIDGE   0x04
#define SOF_TUNNEL   0x08
#define SOF_ONEWAY   0x10            /* drawn arrows: along the points */
#define SOF_RAMP     0x20            /* motorway_link and the like */

/*
 * SMB_CELL block:
 *   varint nstrings, then nstrings x (varint len, bytes)      labels
 *   varint nobjects, then per object:
 *     u8 class, u8 flags
 *     [SOF_LABEL] varint string index
 *     [SOF_RINGS] varint nrings      (else 1 ring / 1 line / 1 point)
 *     per ring: varint npts, then the points: the first as zigzag varints
 *               relative to the cell's low corner, the others as zigzag
 *               deltas from the previous point
 * Objects come in drawing order (areas, lines by class, points).
 */

/* ------------------------------------------------------------ graph */

/* road classes for routing (speeds are in syncosm.cfg) */
enum {
    RC_MOTORWAY, RC_TRUNK, RC_PRIMARY, RC_SECONDARY, RC_TERTIARY, RC_RESIDENTIAL,
    RC_UNCLASSIFIED, RC_SERVICE, RC_RAMP, RC_TRACK_GOOD, RC_TRACK_BAD, RC_PEDESTRIAN,
    RC_FERRY, RC_LIVING,
    RC_COUNT
};
#define RC_IS_MAIN(c) ((c) <= RC_SECONDARY)

/* default speeds, km/h (syncosm.cfg can change them); G1 travel times are
 * made with these */
static const float k_sm_speed[RC_COUNT] = {
    110, 90, 70, 60, 50, 40, 40, 20, 40, 25, 12, 10, 15, 15
};
#define SM_BADSURF_FACTOR 0.6f        /* speed on unpaved surface */

static inline float sm_edge_speed(int cls, int maxspeed, int flags)   /* km/h */
{
    float v = cls < RC_COUNT ? k_sm_speed[cls] : 30.0f;
    if (maxspeed > 0 && maxspeed * 0.9f < v) v = maxspeed * 0.9f;
    if (flags & 0x0020) v *= SM_BADSURF_FACTOR;      /* SEF_BADSURF */
    return v < 3.0f ? 3.0f : v;
}

/* edge flags */
#define SEF_ONEWAY    0x0001         /* only a -> b */
#define SEF_ONEWAYREV 0x0002         /* only b -> a */
#define SEF_ROUNDABOUT 0x0004
#define SEF_RAMP      0x0008
#define SEF_TOLL      0x0010
#define SEF_BADSURF   0x0020
#define SEF_ISOLATED  0x0040         /* not connected to the main road network: no route starts here */
#define SEF_DEST      0x0080         /* access=destination/private: only at the ends of a route */
#define SEF_MAIN      0x0100         /* part of a main-road (G1) chain */

/* node reference: neighbour slot << 24 | node index in that square */
#define SM_REF(slot, idx) (((uint32_t)(slot) << 24) | (uint32_t)(idx))
#define SM_REF_SLOT(r)    ((r) >> 24)
#define SM_REF_IDX(r)     ((r) & 0xFFFFFFu)
#define SM_NONE           0xFFFFFFFFu

typedef struct {
    int32_t  x, y;
    uint32_t adj0;                   /* first entry in adj[]; the node's entries end at the next node's adj0 */
    uint32_t g1;                     /* G0: its G1 node index (SM_NONE: none); G1: its G0 node, SM_REF(slot in g0 list, idx) */
} sm_node_t;                         /* 16 bytes */

typedef struct {
    uint32_t a, b;                   /* SM_REF */
    uint32_t geom;                   /* G0: byte offset of the points; G1: byte offset of the G0 chain */
    uint16_t npts;                   /* G0: points a..b; G1: G0 edges in the chain */
    uint8_t  cls, maxspeed;          /* RC_*, km/h (0 unknown) */
    uint16_t flags, lanes;           /* SEF_*, lane record + 1 (0 none) */
    float    len_m;
    uint32_t name;                   /* G0: string offset (0: none); G1: travel time, seconds * 10 */
} sm_edge_t;                         /* 28 bytes */

typedef struct { uint32_t fwd, bwd; } sm_lanes_t;   /* string offsets of OSM turn:lanes, 0 none */

typedef struct {
    uint32_t from, via, to;          /* local edge, local node, local edge */
    uint32_t only;                   /* 1: only_*, 0: no_* */
} sm_restr_t;

/*
 * SMB_G0 / SMB_G1 block:
 *   sm_graph_hdr_t
 *   uint64_t nb[nnb]                neighbour squares, nb[0] = this one (G1: then g0[ng0] G0 squares)
 *   sm_node_t nodes[nnodes]
 *   uint32_t adj[nadj]              edge << 1 | (node is the edge's b)
 *   sm_edge_t edges[nedges]         every edge with an end in this square
 *   sm_restr_t restr[nrestr]        turns through a node of this square
 *   sm_lanes_t lanes[nlanes]
 *   geometry bytes                  G0: per edge npts points, the first as
 *                                   zigzag varints from the square's corner,
 *                                   then deltas. G1: per edge npts x
 *                                   (varint slot in g0[], varint edge << 1 | reversed)
 *   strings                         0-terminated, offset 0 = ""
 */
typedef struct {
    uint32_t nnb, ng0, nnodes, nadj, nedges, nrestr, nlanes, geom_bytes, str_bytes;
    uint32_t reserved[3];
} sm_graph_hdr_t;

/* ------------------------------------------------------------ search, POI, cameras */

typedef struct {
    int32_t  x, y;
    uint32_t name, norm;             /* string offsets; norm: the search keys of every name part, 0x1F separated */
    uint8_t  size;                   /* 0 hamlet/suburb .. 3 city */
    uint8_t  pad;
    uint16_t region;                 /* where its streets are (index in the region list) */
    uint32_t nstreets;
} sm_town_t;                         /* 24 bytes. SMB_TOWNS: u32 n, sm_town_t[n], strings */

typedef struct {
    int32_t  x, y;                   /* a point on the street */
    uint32_t name, norm;
    uint32_t house0, nhouse;
} sm_street_t;                       /* SMB_STREETS: u32 nstreets, nhouses, sm_street_t[], sm_house_t[], strings */

typedef struct {
    int32_t  x, y;
    uint32_t num;                    /* string offset ("12A") */
} sm_house_t;

typedef struct {
    int32_t  x, y;
    uint8_t  cls;                    /* SC_POI_* */
    uint8_t  pad[3];
    uint32_t name;
} sm_poi_t;                          /* SMB_POI: u32 n, sm_poi_t[n], strings */

typedef struct {
    int32_t  x, y;
    uint16_t maxspeed;               /* km/h, 0 unknown */
    int16_t  dir;                    /* degrees from north it watches, -1 any */
} sm_cam_t;                          /* SMB_CAMS: u32 n, sm_cam_t[n] */

/*
 * Global name index (optional: maps built before it simply have no SMB_SIDX).
 * It lives in index.smi next to the towns, so no extra file is needed.
 *
 * SMB_SENT, key = entity id / SM_SENT_PER_PAGE:
 *   sm_sent_hdr_t, sm_sent_t[n], strings (offsets are relative to the
 *   string pool, which starts right after the records)
 *
 * SMB_SIDX, key = token bucket (first 3 normalized characters):
 *   sm_sidx_hdr_t, sm_stok_t[ntok], uint32_t ids[nids], strings
 * Tokens and ids are sorted; one token appears once and lists each entity
 * once. The names themselves are in SMB_SENT. Tokens shorter than 3
 * characters and common road words are not indexed; the local search does
 * not use this index and keeps its own, more forgiving matching.
 */
#define SM_SENT_PER_PAGE 1024

typedef struct {
    int32_t  x, y;
    uint32_t name, norm;             /* string offsets: display name; 0x1F-separated search keys */
    uint32_t town;                   /* index in SMB_TOWNS, 0xFFFFFFFF for a POI */
    uint8_t  kind;                   /* 0 street, 1 POI */
    uint8_t  cls;                    /* SC_POI_* for a POI */
    uint8_t  pad[2];
} sm_sent_t;                         /* 24 bytes */

typedef struct {
    uint32_t n, str_bytes, reserved[2];
} sm_sent_hdr_t;

typedef struct {
    uint32_t token, id0, nids;       /* token: string offset; ids: range in the id array */
} sm_stok_t;

typedef struct {
    uint32_t ntok, nids, str_bytes, reserved;
} sm_sidx_hdr_t;

/* A border portal: a G1 node inside the map's bbox. Two maps built from
 * overlapping extracts (a buffer around the bbox) carry the same node with
 * the same coordinates; the navigator links them by (x, y) and routes from
 * one map into the other. osm_id is the OSM node id (-1: synthetic node). */
typedef struct {
    int32_t  x, y;                   /* mg coordinates */
    uint64_t key;                    /* G1 square key holding the node */
    uint32_t idx;                    /* node index inside that square */
    uint32_t pad;
    int64_t  osm_id;                 /* OSM node id, -1: none */
} sm_portal_t;                       /* SMB_PORTALS: u32 n, sm_portal_t[n] */

#endif
