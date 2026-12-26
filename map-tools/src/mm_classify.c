/*
 * mapmaker: OSM tags -> what the map keeps (map-tools/README.md lists it).
 * Everything else is dropped right here.
 */
#include "mm.h"

obj_t    *g_obj;      size_t g_nobj;   static size_t g_objcap;
uint64_t g_npts;
uint32_t *g_ringlen;  size_t g_nringlen; static size_t g_ringcap;
road_t   *g_roads;    size_t g_nroads; static size_t g_roadcap;
int64_t  *g_rrefs;    uint64_t g_nrrefs; static uint64_t g_rrefcap;
place_t  *g_places;   size_t g_nplaces; static size_t g_placecap;
house_t  *g_houses;   size_t g_nhouses; static size_t g_housecap;
poi_t    *g_pois;     size_t g_npois;  static size_t g_poicap;
cam_t    *g_cams;     size_t g_ncams;  static size_t g_camcap;
restr_t  *g_restr;    size_t g_nrestr;
int64_t  *g_barriers; size_t g_nbarriers; static size_t g_barcap;
static long g_cnt_lanes;

typedef struct {
    obj_t **obj; size_t *nobj, *objcap;
    uint64_t *npts;
    uint32_t **ringlen; size_t *nringlen, *ringcap;
    road_t **roads; size_t *nroads, *roadcap;
    int64_t **rrefs; uint64_t *nrrefs, *rrefcap;
    place_t **places; size_t *nplaces, *placecap;
    house_t **houses; size_t *nhouses, *housecap;
    poi_t **pois; size_t *npois, *poicap;
    cam_t **cams; size_t *ncams, *camcap;
    restr_t **restr; size_t *nrestr;
    int64_t **barriers; size_t *nbarriers, *barcap;
    long *cnt_lanes;
} class_ptrs_t;

static class_ptrs_t g_main_ptrs = {
    &g_obj, &g_nobj, &g_objcap, &g_npts,
    &g_ringlen, &g_nringlen, &g_ringcap,
    &g_roads, &g_nroads, &g_roadcap,
    &g_rrefs, &g_nrrefs, &g_rrefcap,
    &g_places, &g_nplaces, &g_placecap,
    &g_houses, &g_nhouses, &g_housecap,
    &g_pois, &g_npois, &g_poicap,
    &g_cams, &g_ncams, &g_camcap,
    &g_restr, &g_nrestr,
    &g_barriers, &g_nbarriers, &g_barcap,
    &g_cnt_lanes
};

typedef struct {
    obj_t *obj; size_t nobj, objcap;
    uint64_t npts;
    uint32_t *ringlen; size_t nringlen, ringcap;
    road_t *roads; size_t nroads, roadcap;
    int64_t *rrefs; uint64_t nrrefs, rrefcap;
    place_t *places; size_t nplaces, placecap;
    house_t *houses; size_t nhouses, housecap;
    poi_t *pois; size_t npois, poicap;
    cam_t *cams; size_t ncams, camcap;
    restr_t *restr; size_t nrestr;
    int64_t *barriers; size_t nbarriers, barcap;
    long cnt_lanes;
    int32_t *lpts; size_t nlpts, lptscap;
    class_ptrs_t p;
} class_ws_t;
static MM_TLS class_ws_t *t_ws;
static MM_TLS class_ws_t t_ws_store;

#define O (t_ws ? &t_ws->p : &g_main_ptrs)

void roads_refs_free(void)
{
    xfree((*O->rrefs)); (*O->rrefs) = NULL; (*O->nrrefs) = (*O->rrefcap) = 0;
    xfree((*O->barriers)); (*O->barriers) = NULL; (*O->nbarriers) = (*O->barcap) = 0;
}

void graph_restrictions_free(void)
{
    xfree((*O->restr)); (*O->restr) = NULL; (*O->nrestr) = 0;
}

#define GEOM_BUCKET_DEPTH 7
#define GEOM_BUCKET_SIDE  (1u << GEOM_BUCKET_DEPTH)
#define GEOM_BUCKET_COUNT (GEOM_BUCKET_SIDE * GEOM_BUCKET_SIDE)
#define GEOM_WRITERS 64
#define GEOM_READERS 16
#define GEOM_READ_CHUNK (128u * 1024u)
#define GEOM_PTS_BUCKET_SHIFT 48
#define GEOM_PTS_OFFSET_MASK ((1ULL << GEOM_PTS_BUCKET_SHIFT) - 1)

typedef struct { int bucket; FILE *f; uint64_t use; } geom_file_t;
static geom_file_t g_geom_writers[GEOM_WRITERS];
static int g_gw_last = -1;
static uint64_t g_geom_write_clock;
static uint64_t g_geom_bucket_off[GEOM_BUCKET_COUNT]; /* int32 coordinate offsets */
static uint8_t g_geom_created[GEOM_BUCKET_COUNT];
static uint16_t g_geom_attempt[GEOM_BUCKET_COUNT];
static int64_t g_geom_time;
static unsigned g_geom_token;
static int g_obj_store_cleanup_registered, g_obj_store_finished;
static MM_TLS geom_file_t g_geom_readers[GEOM_READERS];
static MM_TLS uint64_t g_geom_read_clock;
/* per-reader chunk cache: whole-object reads hit it without a seek/read call */
static MM_TLS uint8_t *t_gr_chunk[GEOM_READERS];
static MM_TLS size_t t_gr_chunkcap[GEOM_READERS], t_gr_chunklen[GEOM_READERS];
static MM_TLS uint64_t t_gr_chunkbase[GEOM_READERS];

static void geom_path(unsigned bucket, char *path, size_t cap)
{
    snprintf(path, cap, "%s/mm_geometry_%lld_%u_%u_%u.tmp", g_opt.out,
             (long long)g_geom_time, g_geom_token, bucket, (unsigned)g_geom_attempt[bucket]);
}

void obj_store_cleanup(void)
{
    unsigned i;
    int j;
    for (j = 0; j < GEOM_WRITERS; j++) if (g_geom_writers[j].f) {
        fclose(g_geom_writers[j].f); g_geom_writers[j].f = NULL;
    }
    g_gw_last = -1;
    obj_points_tls_free();
    for (i = 0; i < GEOM_BUCKET_COUNT; i++) if (g_geom_created[i]) {
        char path[700]; geom_path(i, path, sizeof(path));
        if (remove(path) == 0) g_geom_created[i] = 0;
        else fprintf(stderr, "mapmaker: warning: could not remove geometry bucket %s\n", path);
    }
}

static void obj_store_open(void)
{
    if (g_geom_time) return;
    g_geom_time = (int64_t)time(NULL);
    g_geom_token = (unsigned)(uintptr_t)&g_geom_bucket_off ^ (unsigned)clock();
    if (!g_obj_store_cleanup_registered) {
        atexit(obj_store_cleanup);
        g_obj_store_cleanup_registered = 1;
    }
}

static unsigned geom_bucket(const int32_t *bb)
{
    int32_t cx = (int32_t)(((int64_t)bb[0] + bb[2]) / 2);
    int32_t cy = (int32_t)(((int64_t)bb[1] + bb[3]) / 2);
    return sm_index(GEOM_BUCKET_DEPTH, cy) * GEOM_BUCKET_SIDE + sm_index(GEOM_BUCKET_DEPTH, cx);
}

static FILE *geom_writer(unsigned bucket)
{
    int i, slot = -1;
    uint64_t oldest = UINT64_MAX;
    char path[700];
    if (g_gw_last >= 0 && g_gw_last < GEOM_WRITERS && g_geom_writers[g_gw_last].f &&
        g_geom_writers[g_gw_last].bucket == (int)bucket) {
        g_geom_writers[g_gw_last].use = ++g_geom_write_clock;
        return g_geom_writers[g_gw_last].f;
    }
    for (i = 0; i < GEOM_WRITERS; i++) {
        if (g_geom_writers[i].f && g_geom_writers[i].bucket == (int)bucket) {
            g_geom_writers[i].use = ++g_geom_write_clock;
            return g_geom_writers[i].f;
        }
        if (!g_geom_writers[i].f) { slot = i; break; }
        if (g_geom_writers[i].use < oldest) { oldest = g_geom_writers[i].use; slot = i; }
    }
    if (slot < 0) die("geometry spool: no writer slot");
    if (g_geom_writers[slot].f) fclose(g_geom_writers[slot].f);
    if (g_geom_created[bucket]) {
        geom_path(bucket, path, sizeof(path));
        g_geom_writers[slot].f = fopen(path, "ab");
    } else {
        unsigned tries;
        g_geom_writers[slot].f = NULL;
        for (tries = 0; tries < 100; tries++) {
            g_geom_attempt[bucket] = (uint16_t)tries;
            geom_path(bucket, path, sizeof(path));
            g_geom_writers[slot].f = fopen(path, "wbx");
            if (g_geom_writers[slot].f) break;
        }
        if (g_geom_writers[slot].f) g_geom_created[bucket] = 1;
    }
    if (!g_geom_writers[slot].f) die("cannot open geometry bucket %u in %s", bucket, g_opt.out);
    setvbuf(g_geom_writers[slot].f, NULL, _IOFBF, 65536);
    g_geom_writers[slot].bucket = (int)bucket;
    g_geom_writers[slot].use = ++g_geom_write_clock;
    g_gw_last = slot;
    return g_geom_writers[slot].f;
}

void obj_store_sync(void)
{
    int i;
    for (i = 0; i < GEOM_WRITERS; i++) if (g_geom_writers[i].f && fflush(g_geom_writers[i].f) != 0)
        die("cannot flush geometry bucket %d", g_geom_writers[i].bucket);
}

void obj_store_finish(void)
{
    int i;
    uint64_t bytes = 0;
    if (!g_geom_time || g_obj_store_finished) return;
    obj_store_sync();
    for (i = 0; i < GEOM_WRITERS; i++) if (g_geom_writers[i].f) {
        if (fclose(g_geom_writers[i].f) != 0) die("cannot close geometry bucket %d", g_geom_writers[i].bucket);
        g_geom_writers[i].f = NULL;
    }
    g_gw_last = -1;
    {
        unsigned bucket;
        for (bucket = 0; bucket < GEOM_BUCKET_COUNT; bucket++) bytes += g_geom_bucket_off[bucket] * sizeof(int32_t);
    }
    g_obj_store_finished = 1;
    printf("      geometry spool: %.1f MB in spatial buckets\n", (double)bytes / 1048576.0);
}

static MM_TLS int t_gr_last = -1;
static FILE *geom_reader(unsigned bucket)
{
    int i, slot = -1;
    uint64_t oldest = UINT64_MAX;
    char path[700];
    if (t_gr_last >= 0 && t_gr_last < GEOM_READERS && g_geom_readers[t_gr_last].f &&
        g_geom_readers[t_gr_last].bucket == (int)bucket) {
        g_geom_readers[t_gr_last].use = ++g_geom_read_clock;
        return g_geom_readers[t_gr_last].f;
    }
    for (i = 0; i < GEOM_READERS; i++) {
        if (g_geom_readers[i].f && g_geom_readers[i].bucket == (int)bucket) {
            g_geom_readers[i].use = ++g_geom_read_clock;
            t_gr_last = i;
            return g_geom_readers[i].f;
        }
        if (!g_geom_readers[i].f) { slot = i; break; }
        if (g_geom_readers[i].use < oldest) { oldest = g_geom_readers[i].use; slot = i; }
    }
    if (slot < 0) die("geometry spool: no reader slot");
    if (g_geom_readers[slot].f) { fclose(g_geom_readers[slot].f); t_gr_chunklen[slot] = 0; }
    geom_path(bucket, path, sizeof(path));
    g_geom_readers[slot].f = fopen(path, "rb");
    if (!g_geom_readers[slot].f) die("cannot read geometry bucket %u", bucket);
    g_geom_readers[slot].bucket = (int)bucket;
    g_geom_readers[slot].use = ++g_geom_read_clock;
    t_gr_last = slot;
    return g_geom_readers[slot].f;
}

const int32_t *obj_points_load(const obj_t *o)
{
    unsigned bucket = (unsigned)(o->pts >> GEOM_PTS_BUCKET_SHIFT);
    uint64_t offset = o->pts & GEOM_PTS_OFFSET_MASK;
    size_t n = (size_t)o->npts * 2;
    size_t bytes = n * sizeof(int32_t);
    uint64_t offb = offset * sizeof(int32_t);
    FILE *f;
    int slot;
    if (bucket >= GEOM_BUCKET_COUNT || offset > (uint64_t)INT64_MAX / sizeof(int32_t))
        die("invalid geometry spool reference");
    if (t_gr_last >= 0 && t_gr_last < GEOM_READERS && g_geom_readers[t_gr_last].f &&
        g_geom_readers[t_gr_last].bucket == (int)bucket &&
        t_gr_chunklen[t_gr_last] && offb >= t_gr_chunkbase[t_gr_last] &&
        offb + bytes <= t_gr_chunkbase[t_gr_last] + t_gr_chunklen[t_gr_last]) {
        return (const int32_t *)(t_gr_chunk[t_gr_last] + (offb - t_gr_chunkbase[t_gr_last]));
    }
    f = geom_reader(bucket);
    slot = t_gr_last;
    if (t_gr_chunklen[slot] && offb >= t_gr_chunkbase[slot] &&
        offb + bytes <= t_gr_chunkbase[slot] + t_gr_chunklen[slot])
        return (const int32_t *)(t_gr_chunk[slot] + (offb - t_gr_chunkbase[slot]));
    {
        uint64_t base = offb & ~(uint64_t)(GEOM_READ_CHUNK - 1);
        size_t want = (size_t)(offb - base) + bytes;
        size_t got;
        if (want < GEOM_READ_CHUNK) want = GEOM_READ_CHUNK;
        if (want > t_gr_chunkcap[slot]) {
            size_t nc = t_gr_chunkcap[slot] ? t_gr_chunkcap[slot] : GEOM_READ_CHUNK;
            while (nc < want) nc *= 2;
            t_gr_chunk[slot] = (uint8_t *)xrealloc(t_gr_chunk[slot], nc);
            t_gr_chunkcap[slot] = nc;
        }
        if (xfseek64(f, (int64_t)base, SEEK_SET) != 0 ||
            (got = fread(t_gr_chunk[slot], 1, want, f)) < (size_t)(offb - base) + bytes)
            die("cannot read geometry bucket %u at offset %llu", bucket, (unsigned long long)offset);
        t_gr_chunkbase[slot] = base;
        t_gr_chunklen[slot] = got;
        return (const int32_t *)(t_gr_chunk[slot] + (offb - base));
    }
}

void obj_points_tls_free(void)
{
    int i;
    for (i = 0; i < GEOM_READERS; i++) if (g_geom_readers[i].f) {
        fclose(g_geom_readers[i].f); g_geom_readers[i].f = NULL;
    }
    t_gr_last = -1;
    {
        int i;
        for (i = 0; i < GEOM_READERS; i++) { xfree(t_gr_chunk[i]); t_gr_chunk[i] = NULL; t_gr_chunkcap[i] = t_gr_chunklen[i] = 0; t_gr_chunkbase[i] = 0; }
    }
    g_geom_read_clock = 0;
}

/* ------------------------------------------------------------ tags */

static MM_TLS const tag_t *g_tg;
static MM_TLS int g_ntg;

/* small hash over the current tag list: keys are looked up many times per way */
#define TG_HSIZE 1024
#define TG_HMASK (TG_HSIZE - 1)
static MM_TLS uint32_t g_th[TG_HSIZE];      /* stamp << 9 | (index + 1) */
static MM_TLS uint32_t g_th_stamp = 1;

static unsigned tag_hash(const char *k, int kl)
{
    unsigned h = (unsigned)(uint8_t)k[0] * 0x9E3779B1u;
    if (kl > 1) h ^= (unsigned)(uint8_t)k[kl - 1] * 0x85EBCA77u;
    h ^= (unsigned)kl * 0xC2B2AE3Du;
    return (h ^ (h >> 15)) & TG_HMASK;
}

void classify_set_tags(const tag_t *t, int n)
{
    int i;
    g_tg = t; g_ntg = n;
    if (++g_th_stamp >= (1u << 23)) { memset(g_th, 0, sizeof g_th); g_th_stamp = 1; }
    for (i = 0; i < n && i < 255; i++) {
        unsigned h = tag_hash(t[i].k, t[i].kl);
        while ((g_th[h] >> 9) == g_th_stamp) h = (h + 1) & TG_HMASK;
        g_th[h] = (g_th_stamp << 9) | (uint32_t)(i + 1);
    }
}

static const char *tagl(const char *k, int *len)
{
    int kl = (int)strlen(k);
    unsigned h = tag_hash(k, kl);
    while ((g_th[h] >> 9) == g_th_stamp) {
        int i = (int)(g_th[h] & 0x1FF) - 1;
        if (g_tg[i].kl == kl && !memcmp(g_tg[i].k, k, (size_t)kl)) { if (len) *len = g_tg[i].vl; return g_tg[i].v; }
        h = (h + 1) & TG_HMASK;
    }
    return NULL;
}

static MM_TLS char tz_buf[8][512];
static MM_TLS int tz_r;
const char *tagz(const char *k)
{
    int l;
    const char *t;
    char *b;
    t = tagl(k, &l);
    if (!t) return NULL;
    b = tz_buf[tz_r++ & 7];
    if (l > 511) l = 511;
    memcpy(b, t, (size_t)l);
    b[l] = 0;
    return b;
}

int tag_is(const char *k, const char *v)
{
    int l;
    const char *t = tagl(k, &l);
    return t && l == (int)strlen(v) && !memcmp(t, v, (size_t)l);
}

static int is_one_of(const char *v, const char *const *list)
{
    if (!v) return 0;
    for (; *list; list++) if (!strcmp(v, *list)) return 1;
    return 0;
}

static int yes(const char *v) { return v && (!strcmp(v, "yes") || !strcmp(v, "true") || !strcmp(v, "1")); }

/* main name, then name:<lang> for each -lang (README: two languages -> two names) */
uint32_t name_label(void)
{
    char out[1024], key[16];
    const char *main = tagz("name");
    const char *alt[SM_MAX_LANGS];
    int i, any = 0;
    size_t n;
    for (i = 0; i < g_opt.nlangs; i++) {
        snprintf(key, sizeof(key), "name:%s", g_opt.langs[i]);
        alt[i] = tagz(key);
        if (alt[i] && !*alt[i]) alt[i] = NULL;
    }
    if (!main || !*main) {
        main = NULL;
        for (i = 0; i < g_opt.nlangs && !main; i++) main = alt[i];
        if (!main) return 0;
    }
    for (i = 0; i < g_opt.nlangs; i++) if (alt[i] && strcmp(alt[i], main)) any = 1;
    if (!any) return str_add(main);
    n = (size_t)snprintf(out, sizeof(out), "%s", main);
    for (i = 0; i < g_opt.nlangs && n < sizeof(out) - 1; i++)
        n += (size_t)snprintf(out + n, sizeof(out) - n, "%c%s", SM_NAME_SEP, alt[i] && strcmp(alt[i], main) ? alt[i] : "");
    return str_add(out);
}

/* ------------------------------------------------------------ objects */

static void bbox_of(const int32_t *xy, int n, int32_t *bb)
{
    int i;
    bb[0] = bb[2] = xy[0]; bb[1] = bb[3] = xy[1];
    for (i = 1; i < n; i++) {
        if (xy[2 * i] < bb[0]) bb[0] = xy[2 * i];
        if (xy[2 * i] > bb[2]) bb[2] = xy[2 * i];
        if (xy[2 * i + 1] < bb[1]) bb[1] = xy[2 * i + 1];
        if (xy[2 * i + 1] > bb[3]) bb[3] = xy[2 * i + 1];
    }
}

uint32_t obj_add(int cls, int flags, uint32_t label, const int32_t *xy, int n)
{
    obj_t *o;
    unsigned bucket;
    FILE *f;
    uint64_t count;
    if (n < 0) die("negative geometry point count");
    GROW((*O->obj), (*O->nobj), (*O->objcap), 1u << 16);
    o = &(*O->obj)[(*O->nobj)];
    memset(o, 0, sizeof(*o));
    o->cls = (uint8_t)cls;
    o->flags = (uint8_t)((flags & ~SOF_RINGS) | (label ? SOF_LABEL : 0));
    o->label = label;
    o->nrings = 1;
    o->npts = (uint32_t)n;
    bbox_of(xy, n, o->bb);
    count = (uint64_t)n * 2;
    if (t_ws) {
        if (t_ws->nlpts + (size_t)count > t_ws->lptscap) {
            size_t nc = t_ws->lptscap ? t_ws->lptscap : (1u << 16);
            while (nc < t_ws->nlpts + (size_t)count) nc *= 2;
            t_ws->lpts = (int32_t *)xrealloc(t_ws->lpts, nc * sizeof(int32_t));
            t_ws->lptscap = nc;
        }
        memcpy(t_ws->lpts + t_ws->nlpts, xy, (size_t)count * sizeof(int32_t));
        o->pts = t_ws->nlpts;
        t_ws->nlpts += (size_t)count;
        (*O->npts) += count;
        return (uint32_t)((*O->nobj)++);
    }
    obj_store_open();
    bucket = geom_bucket(o->bb);
    if (g_geom_bucket_off[bucket] > GEOM_PTS_OFFSET_MASK - count)
        die("geometry bucket %u exceeds its offset range", bucket);
    o->pts = ((uint64_t)bucket << GEOM_PTS_BUCKET_SHIFT) | g_geom_bucket_off[bucket];
    f = geom_writer(bucket);
    if (fwrite(xy, sizeof(int32_t), (size_t)count, f) != (size_t)count)
        die("cannot write geometry bucket %u", bucket);
    g_geom_bucket_off[bucket] += count;
    (*O->npts) += count;
    return (uint32_t)((*O->nobj)++);
}
uint32_t obj_add_rings(int cls, int flags, uint32_t label, const int32_t *xy, const int *rlen, int nrings)
{
    int i, n = 0;
    uint32_t k;
    for (i = 0; i < nrings; i++) n += rlen[i];
    k = obj_add(cls, flags, label, xy, n);
    if (nrings > 1) {
        (*O->obj)[k].flags |= SOF_RINGS;
        (*O->obj)[k].nrings = (uint16_t)(nrings > 65535 ? 65535 : nrings);
        (*O->obj)[k].rings = (uint32_t)(*O->nringlen);
        GROW((*O->ringlen), (*O->nringlen) + (size_t)nrings, (*O->ringcap), 4096);
        for (i = 0; i < (*O->obj)[k].nrings; i++) (*O->ringlen)[(*O->nringlen)++] = (uint32_t)rlen[i];
    }
    return k;
}

static void centroid(const int32_t *xy, int n, int32_t *c)
{
    double sx = 0, sy = 0;
    int i;
    for (i = 0; i < n; i++) { sx += xy[2 * i]; sy += xy[2 * i + 1]; }
    c[0] = (int32_t)(sx / n); c[1] = (int32_t)(sy / n);
}

/* ------------------------------------------------------------ helpers */

static int parse_maxspeed(void)
{
    const char *m = tagz("maxspeed");
    int v;
    if (!m) return 0;
    if (strstr(m, ":urban")) return 50;
    if (strstr(m, ":rural")) return 90;
    if (strstr(m, ":motorway")) return 110;
    if (strstr(m, ":living_street")) return 20;
    v = atoi(m);
    if (strstr(m, "mph")) v = (int)(v * 1.609 + 0.5);
    return v > 0 && v < 250 ? v : 0;
}

static int parse_dir(void)
{
    static const char *card[] = { "N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE",
                                  "S", "SSW", "SW", "WSW", "W", "WNW", "NW", "NNW" };
    const char *d = tagz("direction");
    int i;
    if (!d) d = tagz("camera:direction");
    if (!d || !*d) return -1;
    if (*d >= '0' && *d <= '9') { int v = atoi(d); return v >= 0 && v <= 360 ? v % 360 : -1; }
    for (i = 0; i < 16; i++) if (!strcmp(d, card[i])) return (int)(i * 22.5 + 0.5);
    return -1;
}

/* car access: 0 no, 1 yes, 2 only to/from a place there (private, destination ...) */
static int car_access(int dflt)
{
    static const char *keys[] = { "motorcar", "motor_vehicle", "vehicle", "access", NULL };
    static const char *ok[] = { "yes", "permissive", "designated", "official", NULL };
    static const char *dest[] = { "destination", "delivery", "customers", "private", "agricultural",
                                  "forestry", "permit", "residents", NULL };
    int i;
    for (i = 0; keys[i]; i++) {
        const char *v = tagz(keys[i]);
        if (!v) continue;
        if (is_one_of(v, ok)) return 1;
        if (is_one_of(v, dest)) return 2;
        if (!strcmp(v, "no")) return 0;
    }
    return dflt;
}

static int poi_class(void)
{
    const char *a = tagz("amenity"), *t = tagz("tourism"), *s = tagz("shop");
    static const char *food[] = { "restaurant", "fast_food", "cafe", "food_court", NULL };
    static const char *hotel[] = { "hotel", "motel", "hostel", "guest_house", NULL };
    static const char *shop[] = { "supermarket", "convenience", "mall", "department_store", NULL };
    if (a) {
        if (!strcmp(a, "fuel")) return SC_POI_FUEL;
        if (!strcmp(a, "charging_station")) return SC_POI_CHARGING;
        if (!strcmp(a, "parking")) return SC_POI_PARKING;
        if (!strcmp(a, "hospital")) return SC_POI_HOSPITAL;
        if (!strcmp(a, "pharmacy")) return SC_POI_PHARMACY;
        if (!strcmp(a, "police")) return SC_POI_POLICE;
        if (!strcmp(a, "car_wash")) return SC_POI_CARWASH;
        if (is_one_of(a, food)) return SC_POI_FOOD;
    }
    if (t && is_one_of(t, hotel)) return SC_POI_HOTEL;
    if (s) {
        if (is_one_of(s, shop)) return SC_POI_SHOP;
        if (!strcmp(s, "car_repair") || !strcmp(s, "tyres")) return SC_POI_CARREPAIR;
    }
    return 0;
}

static void add_poi(int cls, int32_t x, int32_t y)
{
    uint32_t nm = name_label();
    int32_t xy[2];
    GROW((*O->pois), (*O->npois), (*O->poicap), 4096);
    (*O->pois)[(*O->npois)].x = x; (*O->pois)[(*O->npois)].y = y;
    (*O->pois)[(*O->npois)].cls = (uint8_t)cls;
    (*O->pois)[(*O->npois)].name = nm;
    (*O->npois)++;
    xy[0] = x; xy[1] = y;
    obj_add(cls, 0, nm, xy, 1);
}

static void add_house(int32_t x, int32_t y)
{
    const char *hn = tagz("addr:housenumber");
    if (!hn || !*hn) return;
    GROW((*O->houses), (*O->nhouses), (*O->housecap), 1u << 16);
    (*O->houses)[(*O->nhouses)].x = x; (*O->houses)[(*O->nhouses)].y = y;
    (*O->houses)[(*O->nhouses)].num = str_add(hn);
    (*O->houses)[(*O->nhouses)].street = str_add(tagz("addr:street"));
    (*O->houses)[(*O->nhouses)].place = str_add(tagz("addr:place"));
    (*O->houses)[(*O->nhouses)].is_in = str_add(tagz("is_in"));
    (*O->houses)[(*O->nhouses)].is_in_city = str_add(tagz("is_in:city"));
    (*O->houses)[(*O->nhouses)].city = str_add(tagz("addr:city"));
    (*O->nhouses)++;
}

/* ------------------------------------------------------------ nodes */

void classify_node(int64_t id, int32_t x, int32_t y)
{
    const char *v;
    int cls;
    int32_t xy[2];
    xy[0] = x; xy[1] = y;

    if ((v = tagz("barrier")) != NULL) {
        static const char *closed[] = { "bollard", "block", "jersey_barrier", "log", "chain", "kerb", "fence",
                                        "wall", "planter", "rope", "cycle_barrier", "turnstile", NULL };
        int a = car_access(-1);
        int shut = is_one_of(v, closed) ||
                   (!strcmp(v, "gate") && (tag_is("access", "no") || yes(tagz("locked"))));
        if (shut && a != 1 && a != 2) {
            GROW((*O->barriers), (*O->nbarriers), (*O->barcap), 4096);
            (*O->barriers)[(*O->nbarriers)++] = id;
        }
    }
    if (tag_is("highway", "speed_camera")) {
        GROW((*O->cams), (*O->ncams), (*O->camcap), 256);
        (*O->cams)[(*O->ncams)].x = x; (*O->cams)[(*O->ncams)].y = y;
        (*O->cams)[(*O->ncams)].maxspeed = parse_maxspeed();
        (*O->cams)[(*O->ncams)].dir = parse_dir();
        (*O->ncams)++;
    }
    if ((v = tagz("place")) != NULL) {
        int size = -1, district = 0;
        if (!strcmp(v, "city")) size = 3;
        else if (!strcmp(v, "town")) size = 2;
        else if (!strcmp(v, "village")) size = 1;
        else if (!strcmp(v, "hamlet") || !strcmp(v, "isolated_dwelling")) size = 0;
        else if (!strcmp(v, "suburb") || !strcmp(v, "quarter") || !strcmp(v, "neighbourhood")) { size = 0; district = 1; }
        if (size >= 0) {
            uint32_t nm = name_label();
            if (nm) {
                static const int k_cls[] = { SC_HAMLET, SC_VILLAGE, SC_TOWN, SC_CITY };
                GROW((*O->places), (*O->nplaces), (*O->placecap), 4096);
                (*O->places)[(*O->nplaces)].x = x; (*O->places)[(*O->nplaces)].y = y;
                (*O->places)[(*O->nplaces)].id = id;
                (*O->places)[(*O->nplaces)].name = nm;
                (*O->places)[(*O->nplaces)].size = (uint8_t)size;
                (*O->places)[(*O->nplaces)].district = (uint8_t)district;
                (*O->nplaces)++;
                obj_add(district ? SC_SUBURB : k_cls[size], 0, nm, xy, 1);
            }
        }
    }
    add_house(x, y);
    if ((cls = poi_class()) != 0) add_poi(cls, x, y);
}

/* ------------------------------------------------------------ ways */

int classify_area_class(void)
{
    const char *v;
    static const char *green_lu[] = { "forest", "grass", "meadow", "orchard", "vineyard", "village_green",
                                      "recreation_ground", "greenery", "flowerbed", NULL };
    static const char *green_nat[] = { "wood", "scrub", "heath", "grassland", NULL };
    static const char *urban[] = { "residential", "retail", "commercial", NULL };
    if ((v = tagz("building")) != NULL && strcmp(v, "no")) return SC_BUILDING;
    if (tag_is("natural", "water") || tag_is("waterway", "riverbank") || tag_is("landuse", "reservoir") ||
        tag_is("landuse", "basin") || tag_is("natural", "bay")) return SC_WATER;
    v = tagz("landuse");
    if (v && is_one_of(v, green_lu)) return SC_GREEN;
    if (is_one_of(tagz("natural"), green_nat)) return SC_GREEN;
    if (tag_is("leisure", "park") || tag_is("leisure", "garden")) return SC_GREEN;
    if (v && is_one_of(v, urban)) return SC_URBAN;
    if (v && (!strcmp(v, "industrial") || !strcmp(v, "railway"))) return SC_INDUSTRIAL;
    if ((v && !strcmp(v, "cemetery")) || tag_is("amenity", "grave_yard")) return SC_CEMETERY;
    if (tag_is("aeroway", "aerodrome") || tag_is("aeroway", "apron")) return SC_AIRPORT;
    if ((tag_is("highway", "pedestrian") && yes(tagz("area"))) || tag_is("place", "square")) return SC_PEDAREA;
    if (tag_is("amenity", "parking") && !tag_is("parking", "underground")) return SC_PARKING;
    return 0;
}

/* a highway=* way: drawing line, and a road for the graph if cars may use it */
static void do_highway(int64_t id, const char *hw, const int64_t *refs, int nref, const int32_t *xy, int n)
{
    static const char *skip[] = { "footway", "path", "cycleway", "bridleway", "steps", "corridor", "construction",
                                  "proposed", "abandoned", "disused", "razed", "platform", "bus_stop", "elevator",
                                  "escalator", "via_ferrata", "raceway", "bus_guideway", "busway", "services",
                                  "rest_area", "emergency_bay", "traffic_island", NULL };
    int sc = 0, rc = -1, main = 0, ramp = 0, acc, flags = 0, oneway = 0, ms;
    uint32_t label, nm;
    const char *ow, *t;
    if (is_one_of(hw, skip)) return;
    if (!strcmp(hw, "motorway")) { sc = SC_MOTORWAY; rc = RC_MOTORWAY; main = 1; }
    else if (!strcmp(hw, "trunk")) { sc = SC_TRUNK; rc = RC_TRUNK; main = 1; }
    else if (!strcmp(hw, "primary")) { sc = SC_PRIMARY; rc = RC_PRIMARY; main = 1; }
    else if (!strcmp(hw, "secondary")) { sc = SC_SECONDARY; rc = RC_SECONDARY; main = 1; }
    else if (!strcmp(hw, "tertiary")) { sc = SC_TERTIARY; rc = RC_TERTIARY; }
    else if (!strcmp(hw, "motorway_link")) { sc = SC_MOTORWAY; rc = RC_RAMP; main = 1; ramp = 1; }
    else if (!strcmp(hw, "trunk_link")) { sc = SC_TRUNK; rc = RC_RAMP; main = 1; ramp = 1; }
    else if (!strcmp(hw, "primary_link")) { sc = SC_PRIMARY; rc = RC_RAMP; main = 1; ramp = 1; }
    else if (!strcmp(hw, "secondary_link")) { sc = SC_SECONDARY; rc = RC_RAMP; main = 1; ramp = 1; }
    else if (!strcmp(hw, "tertiary_link")) { sc = SC_TERTIARY; rc = RC_RAMP; ramp = 1; }
    else if (!strcmp(hw, "unclassified") || !strcmp(hw, "road")) { sc = SC_UNCLASSIFIED; rc = RC_UNCLASSIFIED; }
    else if (!strcmp(hw, "residential")) { sc = SC_RESIDENTIAL; rc = RC_RESIDENTIAL; }
    else if (!strcmp(hw, "living_street")) { sc = SC_LIVING; rc = RC_LIVING; }
    else if (!strcmp(hw, "service")) { sc = SC_SERVICE; rc = RC_SERVICE; }
    else if (!strcmp(hw, "track")) {
        const char *tt = tagz("tracktype"), *sf = tagz("surface");
        static const char *paved[] = { "asphalt", "paved", "concrete", "paving_stones", "sett", NULL };
        sc = SC_TRACK;
        rc = (tt && (!strcmp(tt, "grade1") || !strcmp(tt, "grade2"))) || is_one_of(sf, paved) ? RC_TRACK_GOOD : RC_TRACK_BAD;
    } else if (!strcmp(hw, "pedestrian")) {
        if (yes(tagz("area"))) return;                     /* drawn as an area (classify_area_class) */
        sc = SC_PEDESTRIAN;
        rc = car_access(0) ? RC_PEDESTRIAN : -1;
    } else return;

    acc = car_access(1);
    if (acc == 0) rc = -1;
    if (acc == 2) flags |= SEF_DEST;

    ow = tagz("oneway");
    t = tagz("junction");
    if (t && (!strcmp(t, "roundabout") || !strcmp(t, "circular"))) flags |= SEF_ROUNDABOUT;
    if (yes(ow)) oneway = 1;
    else if (ow && (!strcmp(ow, "-1") || !strcmp(ow, "reverse"))) oneway = -1;
    else if (!ow || strcmp(ow, "no")) {
        if ((flags & SEF_ROUNDABOUT) || !strcmp(hw, "motorway") || !strcmp(hw, "motorway_link")) oneway = 1;
    }
    if (oneway == 1) flags |= SEF_ONEWAY;
    if (oneway == -1) flags |= SEF_ONEWAYREV;
    if (ramp) flags |= SEF_RAMP;
    if (yes(tagz("toll"))) flags |= SEF_TOLL;
    {
        static const char *bad[] = { "unpaved", "dirt", "ground", "gravel", "fine_gravel", "sand", "grass", "mud",
                                     "earth", "pebblestone", "woodchips", "unhewn_cobblestone", NULL };
        if (rc != RC_TRACK_GOOD && rc != RC_TRACK_BAD && is_one_of(tagz("surface"), bad)) flags |= SEF_BADSURF;
    }
    ms = parse_maxspeed();

    /* drawing: the name, else the road number ("M2") */
    nm = name_label();
    label = nm;
    if (!label && main) label = str_add(tagz("ref"));
    {
        int of = (label ? SOF_LABEL : 0) | (ramp ? SOF_RAMP : 0);
        if (yes(tagz("bridge")) || tag_is("bridge", "viaduct")) of |= SOF_BRIDGE;
        if (yes(tagz("tunnel")) || tag_is("tunnel", "building_passage")) of |= SOF_TUNNEL;
        if (oneway) of |= SOF_ONEWAY;
        if (oneway == -1) {                                 /* arrows go along the points */
            int32_t *rv = (int32_t *)xmalloc((size_t)n * 8);
            int i;
            for (i = 0; i < n; i++) { rv[2 * i] = xy[2 * (n - 1 - i)]; rv[2 * i + 1] = xy[2 * (n - 1 - i) + 1]; }
            obj_add(sc, of, label, rv, n);
            xfree(rv);
        } else obj_add(sc, of, label, xy, n);
    }

    if (rc < 0) return;
    {
        road_t *r;
        const char *lf, *lb, *l;
        GROW((*O->roads), (*O->nroads), (*O->roadcap), 1u << 16);
        GROW((*O->rrefs), (*O->nrrefs) + (uint64_t)nref, (*O->rrefcap), 1u << 22);
        r = &(*O->roads)[(*O->nroads)++];
        memset(r, 0, sizeof(*r));
        r->id = id;
        r->ref0 = (*O->nrrefs);
        r->nref = (uint32_t)nref;
        memcpy((*O->rrefs) + (*O->nrrefs), refs, (size_t)nref * 8);
        (*O->nrrefs) += (uint64_t)nref;
        r->rc = (uint8_t)rc;
        r->maxspeed = (uint8_t)ms;
        r->flags = (uint16_t)flags;
        r->main = (uint8_t)main;
        r->name = nm;
        r->is_in = str_add(tagz("is_in"));
        r->is_in_city = str_add(tagz("is_in:city"));
        r->addr_city = str_add(tagz("addr:city"));
        /* lanes: plain turn:lanes is for the driving direction of a one-way road */
        lf = tagz("turn:lanes:forward"); lb = tagz("turn:lanes:backward"); l = tagz("turn:lanes");
        if (l && *l) {
            if (oneway == -1) { if (!lb) lb = l; }
            else if (!lf) lf = l;
        }
        r->lanes_f = str_add(lf);
        r->lanes_b = str_add(lb);
        if (r->lanes_f || r->lanes_b) (*O->cnt_lanes)++;
    }
}

static MM_TLS int t_dump_init, t_dump_on;
static MM_TLS double t_dump_b[4];
void classify_way(int64_t id, const int64_t *refs, int nref, const int32_t *xy, int n)
{
    const char *v;
    int closed = refs[0] == refs[nref - 1], cls;
    int npoly = closed && n > 3 ? n - 1 : n;      /* polygons without the repeated point */

    /* Closed settlement outlines feed search assignment, not map rendering. */
    if (closed && n >= 4) {
        const char *pl = tagz("place");
        int level = atoi(tagz("admin_level") ? tagz("admin_level") : "0");
        int settlement = pl && (!strcmp(pl, "city") || !strcmp(pl, "town") || !strcmp(pl, "village") ||
                                !strcmp(pl, "hamlet") || !strcmp(pl, "isolated_dwelling"));
        if (tag_is("boundary", "place") || (tag_is("boundary", "administrative") && level >= 6 && level <= 10) ||
            settlement) {
            int rlen = npoly;
            uint8_t outer = 0;
            search_add_boundary(name_label(), str_add(pl), 0, xy, &rlen, &outer, 1);
        }
    }

    {   /* MAPMAKER_DUMP="x0,y0,x1,y1" (mg): print the ways there with their tags */
        if (!t_dump_init) { const char *e = getenv("MAPMAKER_DUMP"); t_dump_init = 1; t_dump_on = e && sscanf(e, "%lf,%lf,%lf,%lf", &t_dump_b[0], &t_dump_b[1], &t_dump_b[2], &t_dump_b[3]) == 4; }
        if (t_dump_on && xy[0] >= t_dump_b[0] && xy[0] <= t_dump_b[2] && xy[1] >= t_dump_b[1] && xy[1] <= t_dump_b[3]) {
            int k;
            double la, lo;
            mg_to_geo(xy[0], xy[1], &la, &lo);
            printf("WAY %lld %.5f,%.5f %s n=%d:", (long long)id, la, lo, closed ? "closed" : "open", n);
            for (k = 0; k < g_ntg; k++) printf(" %.*s=%.*s", g_tg[k].kl, g_tg[k].k, g_tg[k].vl, g_tg[k].v);
            printf("\n");
        }
    }

    if ((v = tagz("highway")) != NULL && !(closed && yes(tagz("area")) && strcmp(v, "pedestrian"))) {
        do_highway(id, v, refs, nref, xy, n);
        if (!closed || !yes(tagz("area"))) goto extras;
    }
    if (tag_is("route", "ferry")) {
        obj_add(SC_FERRY, 0, name_label(), xy, n);
        if (car_access(0) == 1) {               /* car ferries: part of the graph */
            road_t *r;
            GROW((*O->roads), (*O->nroads), (*O->roadcap), 1u << 16);
            GROW((*O->rrefs), (*O->nrrefs) + (uint64_t)nref, (*O->rrefcap), 1u << 22);
            r = &(*O->roads)[(*O->nroads)++];
            memset(r, 0, sizeof(*r));
            r->id = id; r->ref0 = (*O->nrrefs); r->nref = (uint32_t)nref; r->rc = RC_FERRY;
            memcpy((*O->rrefs) + (*O->nrrefs), refs, (size_t)nref * 8);
            (*O->nrrefs) += (uint64_t)nref;
        }
        return;
    }
    if ((v = tagz("railway")) != NULL) {
        if (!strcmp(v, "rail") && !tagz("service")) {
            int of = 0;
            if (yes(tagz("bridge"))) of |= SOF_BRIDGE;
            if (yes(tagz("tunnel"))) of |= SOF_TUNNEL;
            obj_add(SC_RAIL, of, 0, xy, n);
        }
    }
    if ((v = tagz("waterway")) != NULL && !closed) {
        if (!strcmp(v, "river") || !strcmp(v, "canal")) obj_add(SC_RIVER, 0, name_label(), xy, n);
        else if (!strcmp(v, "stream")) obj_add(SC_STREAM, 0, 0, xy, n);
    }
    if (tag_is("natural", "coastline")) obj_add(SC_COASTLINE, 0, 0, xy, n);
    if (tag_is("aeroway", "runway")) obj_add(SC_RUNWAY, 0, 0, xy, n);
    if (closed && n >= 4 && (cls = classify_area_class()) != 0)
        obj_add(cls, 0, cls == SC_WATER ? name_label() : 0, xy, npoly);
extras:
    if (closed && n >= 4) {
        int32_t c[2];
        int pc = poi_class();
        if (pc || tagz("addr:housenumber")) {
            centroid(xy, npoly, c);
            if (pc) add_poi(pc, c[0], c[1]);
            add_house(c[0], c[1]);
        }
    }
}

void classify_stats(void)
{
    printf("      %.2f M drawing objects, %.1f M points; %.2f M roads (%ld with lanes); %zu places, %.2f M house numbers, "
           "%zu POIs, %zu cameras, %zu turn restrictions, %zu barriers\n",
           (*O->nobj) / 1e6, (*O->npts) / 2e6, (*O->nroads) / 1e6, (*O->cnt_lanes), (*O->nplaces), (*O->nhouses) / 1e6, (*O->npois), (*O->ncams),
           (*O->nrestr), (*O->nbarriers));
}

static void ws_init_ptrs(class_ws_t *w)
{
    w->p.obj = &w->obj; w->p.nobj = &w->nobj; w->p.objcap = &w->objcap; w->p.npts = &w->npts;
    w->p.ringlen = &w->ringlen; w->p.nringlen = &w->nringlen; w->p.ringcap = &w->ringcap;
    w->p.roads = &w->roads; w->p.nroads = &w->nroads; w->p.roadcap = &w->roadcap;
    w->p.rrefs = &w->rrefs; w->p.nrrefs = &w->nrrefs; w->p.rrefcap = &w->rrefcap;
    w->p.places = &w->places; w->p.nplaces = &w->nplaces; w->p.placecap = &w->placecap;
    w->p.houses = &w->houses; w->p.nhouses = &w->nhouses; w->p.housecap = &w->housecap;
    w->p.pois = &w->pois; w->p.npois = &w->npois; w->p.poicap = &w->poicap;
    w->p.cams = &w->cams; w->p.ncams = &w->ncams; w->p.camcap = &w->camcap;
    w->p.restr = &w->restr; w->p.nrestr = &w->nrestr;
    w->p.barriers = &w->barriers; w->p.nbarriers = &w->nbarriers; w->p.barcap = &w->barcap;
    w->p.cnt_lanes = &w->cnt_lanes;
}

void classify_worker_begin(void)
{
    memset(&t_ws_store, 0, sizeof t_ws_store);
    ws_init_ptrs(&t_ws_store);
    t_ws = &t_ws_store;
    g_tg = NULL; g_ntg = 0; g_th_stamp = 1; memset(g_th, 0, sizeof g_th);
    tz_r = 0;
    t_dump_init = 0; t_dump_on = 0;
    str_worker_begin();
    search_bound_begin();
}

void classify_worker_end(classify_worker_out_t *o)
{
    class_ws_t *w = t_ws;
    memset(o, 0, sizeof *o);
    if (!w) return;
    o->obj = w->obj; o->nobj = w->nobj;
    o->npts = w->npts;
    o->ringlen = w->ringlen; o->nringlen = w->nringlen;
    o->roads = w->roads; o->nroads = w->nroads;
    o->rrefs = w->rrefs; o->nrrefs = w->nrrefs;
    o->places = w->places; o->nplaces = w->nplaces;
    o->houses = w->houses; o->nhouses = w->nhouses;
    o->pois = w->pois; o->npois = w->npois;
    o->cnt_lanes = w->cnt_lanes;
    o->lpts = w->lpts; o->nlpts = w->nlpts;
    search_bound_take(&o->bounds);
    o->strtab = str_worker_take();
    memset(w, 0, sizeof *w);
    t_ws = NULL;
}

void classify_worker_merge(classify_worker_out_t *in)
{
    size_t i;
    if (in->strtab) str_worker_merge(in->strtab);
    if (in->nobj) {
        obj_t *arr = *O->obj; size_t n = *O->nobj, cap = *O->objcap;
        uint32_t *rl = *O->ringlen; size_t rn = *O->nringlen, rcap = *O->ringcap;
        obj_store_open();
        for (i = 0; i < in->nobj; i++) {
            obj_t x = in->obj[i];
            x.label = str_worker_map(in->strtab, x.label);
            if (x.nrings > 1) {
                uint32_t rs = (uint32_t)rn; uint16_t k;
                GROW(rl, rn + x.nrings, rcap, 4096);
                for (k = 0; k < x.nrings; k++) rl[rn++] = in->ringlen[x.rings + k];
                x.rings = rs;
            }
            {
                unsigned b = geom_bucket(x.bb);
                uint64_t loff = x.pts, count = (uint64_t)x.npts * 2;
                FILE *f;
                if (g_geom_bucket_off[b] > GEOM_PTS_OFFSET_MASK - count)
                    die("geometry bucket %u exceeds its offset range", b);
                f = geom_writer(b);
                if (fwrite(in->lpts + loff, sizeof(int32_t), (size_t)count, f) != (size_t)count)
                    die("cannot write geometry bucket %u", b);
                x.pts = ((uint64_t)b << GEOM_PTS_BUCKET_SHIFT) | g_geom_bucket_off[b];
                g_geom_bucket_off[b] += count;
            }
            GROW(arr, n, cap, 1u << 16);
            arr[n++] = x;
        }
        *O->obj = arr; *O->nobj = n; *O->objcap = cap;
        *O->ringlen = rl; *O->nringlen = rn; *O->ringcap = rcap;
        *O->npts += in->npts;
    }
    if (in->nroads) {
        road_t *arr = *O->roads; size_t n = *O->nroads, cap = *O->roadcap;
        int64_t *refs = *O->rrefs; uint64_t rn = *O->nrrefs, rcap = *O->rrefcap;
        if (in->nrrefs) {
            GROW(refs, rn + in->nrrefs, rcap, 1u << 22);
            memcpy(refs + rn, in->rrefs, (size_t)in->nrrefs * sizeof(int64_t));
        }
        for (i = 0; i < in->nroads; i++) {
            road_t x = in->roads[i];
            x.ref0 += rn;
            x.name = str_worker_map(in->strtab, x.name);
            x.is_in = str_worker_map(in->strtab, x.is_in);
            x.is_in_city = str_worker_map(in->strtab, x.is_in_city);
            x.addr_city = str_worker_map(in->strtab, x.addr_city);
            x.lanes_f = str_worker_map(in->strtab, x.lanes_f);
            x.lanes_b = str_worker_map(in->strtab, x.lanes_b);
            GROW(arr, n, cap, 1u << 16);
            arr[n++] = x;
        }
        rn += in->nrrefs;
        *O->roads = arr; *O->nroads = n; *O->roadcap = cap;
        *O->rrefs = refs; *O->nrrefs = rn; *O->rrefcap = rcap;
    }
    if (in->nplaces) {
        place_t *arr = *O->places; size_t n = *O->nplaces, cap = *O->placecap;
        for (i = 0; i < in->nplaces; i++) {
            place_t x = in->places[i];
            x.name = str_worker_map(in->strtab, x.name);
            GROW(arr, n, cap, 4096);
            arr[n++] = x;
        }
        *O->places = arr; *O->nplaces = n; *O->placecap = cap;
    }
    if (in->nhouses) {
        house_t *arr = *O->houses; size_t n = *O->nhouses, cap = *O->housecap;
        for (i = 0; i < in->nhouses; i++) {
            house_t x = in->houses[i];
            x.num = str_worker_map(in->strtab, x.num);
            x.street = str_worker_map(in->strtab, x.street);
            x.place = str_worker_map(in->strtab, x.place);
            x.is_in = str_worker_map(in->strtab, x.is_in);
            x.is_in_city = str_worker_map(in->strtab, x.is_in_city);
            x.city = str_worker_map(in->strtab, x.city);
            GROW(arr, n, cap, 1u << 16);
            arr[n++] = x;
        }
        *O->houses = arr; *O->nhouses = n; *O->housecap = cap;
    }
    if (in->npois) {
        poi_t *arr = *O->pois; size_t n = *O->npois, cap = *O->poicap;
        for (i = 0; i < in->npois; i++) {
            poi_t x = in->pois[i];
            x.name = str_worker_map(in->strtab, x.name);
            GROW(arr, n, cap, 4096);
            arr[n++] = x;
        }
        *O->pois = arr; *O->npois = n; *O->poicap = cap;
    }
    *O->cnt_lanes += in->cnt_lanes;
    search_bound_merge(&in->bounds);
    xfree(in->obj); xfree(in->ringlen); xfree(in->roads); xfree(in->rrefs);
    xfree(in->places); xfree(in->houses); xfree(in->pois); xfree(in->lpts);
    str_worker_free(in->strtab);
    memset(in, 0, sizeof *in);
}
