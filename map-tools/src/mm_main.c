/*
 * mapmaker -- OpenStreetMap extracts (.osm.pbf) -> SyncOSM 2.0 map folder.
 *
 *   mapmaker -o maps/moldova moldova-latest.osm.pbf
 *   mapmaker -o maps/md-ro -lang ru ro moldova-latest.osm.pbf romania-latest.osm.pbf
 *   mapmaker --check maps/moldova          read a map back, check every block
 */
#include "mm.h"
#include <sys/stat.h>
#include <time.h>

static MM_TLS smfile_t *g_cur;
static MM_TLS int g_cur_kind;
static void put_block(uint64_t key, const buf_t *b) { smf_put(g_cur, g_cur_kind, key, b); }
static void put_block_kind(int kind, uint64_t key, const buf_t *b) { smf_put(g_cur, kind, key, b); }

static int is_official_pbf(const char *path)
{
    const char *b = strrchr(path, '/'), *b2 = strrchr(path, '\\');
    size_t l;
    if (b2 && (!b || b2 > b)) b = b2;
    b = b ? b + 1 : path;
    l = strlen(b);
    return l > 15 && !strcmp(b + l - 15, "-latest.osm.pbf");
}

/* version.txt next to index.smi: when the map was built and what it is made of */
static void write_version_txt(const char *out, char **files, int nfiles, const char *water)
{
    char path[700], created[40], name[240], src[240], origin[16];
    time_t t = time(NULL);
    struct tm *tmv = localtime(&t);
    struct tm ztm;
    int i, all_off = 1, all_uno = 1;
    FILE *f;
    memset(&ztm, 0, sizeof(ztm));
    strftime(created, sizeof(created), "%Y-%m-%d %H:%M:%S", tmv ? tmv : &ztm);
    name[0] = src[0] = 0;
    for (i = 0; i < nfiles; i++) {
        const char *b = strrchr(files[i], '/'), *b2 = strrchr(files[i], '\\'), *part;
        char pn[120];
        size_t l;
        if (b2 && (!b || b2 > b)) b = b2;
        b = b ? b + 1 : files[i];
        if (strlen(src) + strlen(b) + 4 < sizeof(src)) {
            if (src[0]) strcat(src, ", ");
            strcat(src, b);
        }
        if (is_official_pbf(files[i])) {
            all_uno = 0;
            l = strlen(b) - 15;
            if (l >= sizeof(pn)) l = sizeof(pn) - 1;
            memcpy(pn, b, l); pn[l] = 0;
            if (pn[0] >= 'a' && pn[0] <= 'z') pn[0] = (char)(pn[0] - 'a' + 'A');
            part = " Geofabrik";
        } else {
            all_off = 0;
            l = strlen(b);
            if (l > 8 && !strcmp(b + l - 8, ".osm.pbf")) l -= 8;
            if (l >= sizeof(pn)) l = sizeof(pn) - 1;
            memcpy(pn, b, l); pn[l] = 0;
            part = " unofficial";
        }
        if (strlen(name) + strlen(pn) + strlen(part) + 4 < sizeof(name)) {
            if (name[0]) strcat(name, ", ");
            strcat(name, pn);
            strcat(name, part);
        }
    }
    if (all_off) snprintf(origin, sizeof(origin), "official");
    else if (all_uno) snprintf(origin, sizeof(origin), "unofficial");
    else snprintf(origin, sizeof(origin), "mixed");
    snprintf(path, sizeof(path), "%s/version.txt", out);
    if (!(f = fopen(path, "w"))) {
        printf("      warning: cannot write %s\n", path);
        mm_logf("warning: cannot write %s", path);
        return;
    }
    fprintf(f, "map=%s\ncreated=%s\nsource=%s\n", g_opt.name, created, src);
    if (water && water[0]) {
        const char *wb = strrchr(water, '/'), *wb2 = strrchr(water, '\\');
        if (wb2 && (!wb || wb2 > wb)) wb = wb2;
        fprintf(f, "water=%s\n", wb ? wb + 1 : water);
    }
    fprintf(f, "origin=%s\nname=%s\n", origin, name);
    fclose(f);
    printf("      version.txt: %s (%s), %s\n", name, origin, created);
    mm_logf("version.txt: %s (%s), %s, source %s", name, origin, created, src);
}

static void log_temp(const char *what)
{
    mm_logf("%s: temp live %.0f MB, peak %.0f MB", what,
            tmp_files_current() / 1048576.0, tmp_files_peak() / 1048576.0);
}

/* ------------------------------------------------------------ regions */

typedef struct { uint64_t key; double bytes; } sq_t;
static sq_t   *g_sq;
static size_t  g_nsq, g_sqcap;
static uint32_t *g_sqh;
static size_t  g_sqhcap;

static int sq_index(int32_t x, int32_t y)
{
    uint64_t key = SM_KEY(0, SM_REGION_MAX_DEPTH, sm_index(SM_REGION_MAX_DEPTH, x), sm_index(SM_REGION_MAX_DEPTH, y));
    size_t k;
    if ((g_nsq + 1) * 2 > g_sqhcap) {
        size_t nc = g_sqhcap ? g_sqhcap * 2 : 4096, i;
        xfree(g_sqh);
        g_sqh = (uint32_t *)xcalloc(nc, 4);
        g_sqhcap = nc;
        for (i = 0; i < g_nsq; i++) {
            k = (size_t)((g_sq[i].key * 0x9E3779B97F4A7C15ULL) >> 30) & (nc - 1);
            while (g_sqh[k]) k = (k + 1) & (nc - 1);
            g_sqh[k] = (uint32_t)i + 1;
        }
    }
    k = (size_t)((key * 0x9E3779B97F4A7C15ULL) >> 30) & (g_sqhcap - 1);
    while (g_sqh[k]) {
        if (g_sq[g_sqh[k] - 1].key == key) return (int)g_sqh[k] - 1;
        k = (k + 1) & (g_sqhcap - 1);
    }
    GROW(g_sq, g_nsq, g_sqcap, 1024);
    g_sq[g_nsq].key = key;
    g_sq[g_nsq].bytes = 0;
    g_sqh[k] = (uint32_t)g_nsq + 1;
    return (int)g_nsq++;
}

static sm_region_t *g_reg;
static size_t g_nreg, g_regcap;
static double *g_reg_est;
static size_t g_reg_estcap;
static size_t *g_reg_order;
static int cmp_reg_est(const void *a, const void *b)
{
    size_t x = *(const size_t *)a, y = *(const size_t *)b;
    if (g_reg_est[x] != g_reg_est[y]) return g_reg_est[x] < g_reg_est[y] ? 1 : -1;
    return x < y ? -1 : x > y;
}

static void region_name(uint64_t key, char *out)
{
    int d = SM_KEY_DEPTH(key), i;
    uint32_t ix = SM_KEY_IX(key), iy = SM_KEY_IY(key);
    char *p = out;
    *p++ = 'r';
    if (!d) *p++ = '_';
    for (i = d - 1; i >= 0; i--) *p++ = (char)('0' + (((ix >> i) & 1) | (((iy >> i) & 1) << 1)));
    strcpy(p, ".smr");
}

static void split(int d, uint32_t ix, uint32_t iy, sq_t *list, size_t n, double budget)
{
    double tot = 0;
    size_t i;
    for (i = 0; i < n; i++) tot += list[i].bytes;
    if (!n || tot <= 0) return;
    if (tot <= budget || d == SM_REGION_MAX_DEPTH) {
        sm_region_t *r;
        GROW(g_reg, g_nreg, g_regcap, 64);
        if (g_nreg + 1 > g_reg_estcap) {
            size_t nc = g_reg_estcap ? g_reg_estcap * 2 : 64;
            while (nc < g_nreg + 1) nc *= 2;
            g_reg_est = (double *)xrealloc(g_reg_est, nc * sizeof(double));
            g_reg_estcap = nc;
        }
        g_reg_est[g_nreg] = tot;
        r = &g_reg[g_nreg++];
        memset(r, 0, sizeof(*r));
        r->key = SM_KEY(0, d, ix, iy);
        region_name(r->key, r->file);
        return;
    }
    {
        int q, sh = SM_REGION_MAX_DEPTH - (d + 1);
        size_t a = 0;
        for (q = 0; q < 4; q++) {
            uint32_t cx = ix * 2 + (uint32_t)(q & 1), cy = iy * 2 + (uint32_t)(q >> 1);
            size_t b = a;
            for (i = a; i < n; i++) {
                if ((SM_KEY_IX(list[i].key) >> sh) == cx && (SM_KEY_IY(list[i].key) >> sh) == cy) {
                    sq_t t = list[b]; list[b] = list[i]; list[i] = t;
                    b++;
                }
            }
            split(d + 1, cx, cy, list + a, b - a, budget);
            a = b;
        }
    }
}

static void sq_add(int32_t x, int32_t y, double bytes) { int k = sq_index(x, y); g_sq[k].bytes += bytes; }

/* Region of a point: regions are disjoint quadtree squares, so a depth-12
 * cell map (4096x4096 entries, 0xFFFF = no region) answers in O(1).
 * Falls back to a linear scan before the map is built. */
static uint16_t *g_reg_cell;

static uint16_t region_of(int32_t x, int32_t y)
{
    size_t i;
    if (g_reg_cell)
        return g_reg_cell[(size_t)sm_index(SM_REGION_MAX_DEPTH, y) * (1u << SM_REGION_MAX_DEPTH) +
                          sm_index(SM_REGION_MAX_DEPTH, x)];
    for (i = 0; i < g_nreg; i++) if (in_square(x, y, g_reg[i].key)) return (uint16_t)i;
    return 0xFFFF;
}

static void region_index_build(void)
{
    size_t i, cells = (size_t)1 << (2 * SM_REGION_MAX_DEPTH);
    if (g_reg_cell || !g_nreg) return;
    if (g_nreg >= 0xFFFF) die("too many regions (%zu)", g_nreg);
    g_reg_cell = (uint16_t *)xmalloc(cells * 2);
    memset(g_reg_cell, 0xFF, cells * 2);
    for (i = 0; i < g_nreg; i++) {
        int d = SM_KEY_DEPTH(g_reg[i].key), sh = SM_REGION_MAX_DEPTH - d;
        uint32_t span = 1u << sh, x0 = SM_KEY_IX(g_reg[i].key) << sh, y0 = SM_KEY_IY(g_reg[i].key) << sh;
        uint32_t cx, cy;
        for (cy = 0; cy < span; cy++)
            for (cx = 0; cx < span; cx++)
                g_reg_cell[(size_t)(y0 + cy) * (1u << SM_REGION_MAX_DEPTH) + (x0 + cx)] = (uint16_t)i;
    }
    mm_logf("[4/6] region lookup built (%zu region(s))", g_nreg);
}

/* ------------------------------------------------------------ Geofabrik names (regions.txt) */

static int find_region(const char *exe, const char *q)
{
    char path[1024], line[1024], ql[256];
    const char *slash = strrchr(exe, '/');
    const char *bs = strrchr(exe, '\\');
    FILE *f;
    size_t i;
    int found = 0;
    if (bs && (!slash || bs > slash)) slash = bs;
    snprintf(path, sizeof(path), "%.*sregions.txt", slash ? (int)(slash - exe + 1) : 0, exe);
    f = fopen(path, "r");
    if (!f) { fprintf(stderr, "regions.txt not found next to mapmaker\n"); return 2; }
    for (i = 0; q[i] && i + 1 < sizeof(ql); i++) ql[i] = (char)((q[i] >= 'A' && q[i] <= 'Z') ? q[i] + 32 : q[i]);
    ql[i] = 0;
    /* lines: id|name|url ; match id, name or the path after the server */
    while (fgets(line, sizeof(line), f)) {
        char *id = line, *name, *url, low[1024];
        size_t k;
        name = strchr(id, '|'); if (!name) continue; *name++ = 0;
        url = strchr(name, '|'); if (!url) continue; *url++ = 0;
        url[strcspn(url, "\r\n")] = 0;
        for (k = 0; name[k] && k + 1 < sizeof(low); k++) low[k] = (char)((name[k] >= 'A' && name[k] <= 'Z') ? name[k] + 32 : name[k]);
        low[k] = 0;
        if (!strcmp(id, ql) || !strcmp(low, ql) || strstr(url, ql)) {
            if (strstr(url, ql) && strcmp(id, ql) && strcmp(low, ql)) {
                /* "europe/moldova": must end with /<q>-latest.osm.pbf */
                char tail[300];
                snprintf(tail, sizeof(tail), "/%s-latest.osm.pbf", ql);
                if (!strstr(url, tail)) continue;
            }
            printf("%s\n", url);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found ? 0 : 1;
}

static mm_mutex_t g_reg_mu;
static size_t     g_reg_next, g_reg_done;
static uint64_t   g_reg_total_bytes;
static const int32_t *g_reg_bbox;

static void *region_worker(void *arg)
{
    char path[700];
    (void)arg;
    for (;;) {
        size_t idx;
        sm_region_t *r;
        int d, b;
        buf_t tmp = { 0, 0, 0 };
        int64_t x0, y0, s;

        mm_mutex_lock(&g_reg_mu);
        idx = g_reg_order ? (g_reg_next < g_nreg ? g_reg_order[g_reg_next++] : g_nreg) :
                           (g_reg_next < g_nreg ? g_reg_next++ : g_nreg);
        mm_mutex_unlock(&g_reg_mu);
        if (idx >= g_nreg) break;

        r = &g_reg[idx];
        d = SM_KEY_DEPTH(r->key);
        x0 = sm_x0(d, SM_KEY_IX(r->key));
        y0 = sm_x0(d, SM_KEY_IY(r->key));
        s = sm_side(d);
        snprintf(path, sizeof(path), "%s/%s", g_opt.out, r->file);
        g_cur = smf_open(path, SMF_REGION, r->key);
        for (b = 0; b < SM_NBANDS; b++) {
            if (k_sm_bands[b].in_index) continue;
            g_cur_kind = SMB_CELL;
            cells_write_band(b, r->key, d, put_block);
        }
        g_cur_kind = SMB_G0;
        graph_write_g0_r(idx, put_block);
        g_cur_kind = SMB_STREETS;
        search_write_streets_r(idx, put_block);
        search_write_pois_r(idx, &tmp);
        smf_put(g_cur, SMB_POI, 0, &tmp);
        search_write_cams_r(idx, &tmp);
        smf_put(g_cur, SMB_CAMS, 0, &tmp);
        buf_free(&tmp);
        r->bbox[0] = (int32_t)(x0 > g_reg_bbox[0] ? x0 : g_reg_bbox[0]);
        r->bbox[1] = (int32_t)(y0 > g_reg_bbox[1] ? y0 : g_reg_bbox[1]);
        r->bbox[2] = (int32_t)(x0 + s - 1 < g_reg_bbox[2] ? x0 + s - 1 : g_reg_bbox[2]);
        r->bbox[3] = (int32_t)(y0 + s - 1 < g_reg_bbox[3] ? y0 + s - 1 : g_reg_bbox[3]);
        r->file_size = smf_close(g_cur, r->bbox);
        g_cur = NULL;

        mm_mutex_lock(&g_reg_mu);
        g_reg_total_bytes += r->file_size;
        g_reg_done++;
        printf("\r      regions %zu/%zu (%d%%) %s %.1f MB      ", g_reg_done, g_nreg,
               g_nreg ? (int)(g_reg_done * 100 / g_nreg) : 100, r->file, r->file_size / 1048576.0);
        if (g_reg_done % 10 == 0 || g_reg_done == g_nreg)
            mm_logf("[5/6] regions written %zu/%zu (%d%%, %.0f MB)", g_reg_done, g_nreg,
                    g_nreg ? (int)(g_reg_done * 100 / g_nreg) : 100, g_reg_total_bytes / 1048576.0);
        mm_mutex_unlock(&g_reg_mu);
    }
    cells_tls_free();
    return NULL;
}

/* ------------------------------------------------------------ water source */

static int shp_file_ok(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

/* Find the global OSMData water shapefile without any extra option.  It is
 * normally next to mapmaker (or in water-polygons-split-3857/ there); the
 * current directory is checked too for builds started from the map folder. */
static int find_shp_water(const char *argv0, char *out, size_t cap)
{
    static const char *const rel[] = {
        "water_polygons.shp",
        "water-polygons-split-3857/water_polygons.shp"
    };
    char dirs[2][700], cand[1024];
    const char *s1 = strrchr(argv0, '/'), *s2 = strrchr(argv0, '\\'), *s = s1;
    int nd = 0, d, r;
    if (s2 && (!s || s2 > s)) s = s2;
    if (s) {
        size_t n = (size_t)(s - argv0 + 1);
        if (n < sizeof(dirs[0])) {
            memcpy(dirs[nd], argv0, n);
            dirs[nd][n] = 0;
            nd++;
        }
    }
    dirs[nd][0] = 0;                                /* current directory */
    nd++;
    for (d = 0; d < nd; d++) {
        for (r = 0; r < (int)(sizeof(rel) / sizeof(rel[0])); r++) {
            if (snprintf(cand, sizeof(cand), "%s%s", dirs[d], rel[r]) >= (int)sizeof(cand)) continue;
            if (!shp_file_ok(cand)) continue;
            if (snprintf(out, cap, "%s", cand) >= (int)cap) return 0;
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ main */

static void usage(void)
{
    printf("SyncOSM mapmaker 2.0\n\n"
           "  mapmaker -o <map folder> [-lang ru ro] [-name <name>] a.osm.pbf [b.osm.pbf ...]\n"
           "  mapmaker -o <map folder> -bbox lat0,lon0,lat1,lon1 [-margin km] a.osm.pbf ...\n"
           "  mapmaker --check <map folder> [-log <file>]\n"
           "  mapmaker --find <country>            the Geofabrik download link (regions.txt)\n\n"
           "Several .osm.pbf files become one map with one road network.\n"
           "-lang: also keep the names in these languages (name:ru, name:ro), up to %d.\n"
           "-bbox: keep only this rectangle (default: the bbox from the .pbf headers);\n"
           "  -margin km: keep this much around it (default 20) and mark border portals\n"
           "  in index.smi for routing between neighbouring maps.\n"
           "-water <file.shp>: use water polygons (EPSG:3857) instead of generating the sea.\n"
           "  Water is clipped to the map bbox. Without -water, mapmaker looks for\n"
           "  water_polygons.shp next to itself and in the current folder.\n"
           "-nosea: skip generated sea and the automatic shapefile water.\n"
           "-tmp / -notmp: big arrays in temp files in the map folder (on by itself above 1 GB\n"
           "  of input): a big country builds with the memory there is, more slowly.\n"
           "-log <file>: timestamped diagnostic log (default: mapmaker.log here, or $MM_LOG).\n"
           "  Standalone --check defaults to mapmaker-check.log (or $MM_LOG).\n"
           "--no-check: skip the final full map check (a separate --check still works).\n", SM_MAX_LANGS);
}

int main(int argc, char **argv)
{
    char *files[64];
    int nfiles = 0, i;
    double t0 = now_s();
    char path[700];
    int32_t bbox[4] = { 0x7fffffff, 0x7fffffff, (int32_t)0x80000000, (int32_t)0x80000000 };
    uint64_t total_bytes = 0;
    int tmp = -1;                                   /* temp files: -1 by the input size */
    int no_check = 0;
    const char *logpath = NULL, *water_opt = NULL, *water_path = NULL;
    char water_auto[1024];
    double in_mb = 0;

    g_opt.region_mb = 48;
    g_opt.margin_km = 20;
    setvbuf(stdout, NULL, _IONBF, 0);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help")) { usage(); return 0; }
        if (!strcmp(argv[i], "--check") && i + 1 < argc) {
            const char *dir = argv[i + 1];
            int j, rc;
            for (j = i + 2; j + 1 < argc; j++)
                if (!strcmp(argv[j], "-log")) { logpath = argv[j + 1]; break; }
            if (!logpath) logpath = getenv("MM_LOG");
            if (!logpath) logpath = "mapmaker-check.log";
            mm_log_open(logpath);
            printf("      log: %s\n", logpath);
            mm_logf("check start: %s", dir);
            rc = map_check(dir);
            mm_logf("check done rc=%d", rc);
            mm_log_close();
            return rc == 0 ? 0 : 2;
        }
        if (!strcmp(argv[i], "--find") && i + 1 < argc) return find_region(argv[0], argv[i + 1]);
        if (!strcmp(argv[i], "-o") && i + 1 < argc) snprintf(g_opt.out, sizeof(g_opt.out), "%s", argv[++i]);
        else if (!strcmp(argv[i], "-name") && i + 1 < argc) snprintf(g_opt.name, sizeof(g_opt.name), "%s", argv[++i]);
        else if (!strcmp(argv[i], "-bbox") && i + 1 < argc) {
            double a, b, c, d;
            if (sscanf(argv[++i], "%lf,%lf,%lf,%lf", &a, &b, &c, &d) != 4) die("bad -bbox (need lat0,lon0,lat1,lon1)");
            g_opt.bbox_opt[0] = a; g_opt.bbox_opt[1] = b; g_opt.bbox_opt[2] = c; g_opt.bbox_opt[3] = d;
            g_opt.has_bbox = 1;
        }
        else if (!strcmp(argv[i], "-margin") && i + 1 < argc) g_opt.margin_km = atof(argv[++i]);
        else if (!strcmp(argv[i], "-region-mb") && i + 1 < argc) g_opt.region_mb = atof(argv[++i]);
        else if (!strcmp(argv[i], "-tmp")) tmp = 1;
        else if (!strcmp(argv[i], "-notmp")) tmp = 0;
        else if (!strcmp(argv[i], "-water") && i + 1 < argc) water_opt = argv[++i];
        else if (!strcmp(argv[i], "-nosea") || !strcmp(argv[i], "--no-sea")) g_opt.no_sea = 1;
        else if (!strcmp(argv[i], "--no-check")) no_check = 1;
        else if (!strcmp(argv[i], "-log") && i + 1 < argc) logpath = argv[++i];
        else if (!strcmp(argv[i], "-lang")) {
            while (i + 1 < argc && argv[i + 1][0] != '-' && strlen(argv[i + 1]) <= 3 && !strstr(argv[i + 1], ".")) {
                if (g_opt.nlangs < SM_MAX_LANGS) snprintf(g_opt.langs[g_opt.nlangs++], 4, "%s", argv[i + 1]);
                i++;
            }
        } else if (!strcmp(argv[i], "-v")) g_opt.verbose = 1;
        else if (argv[i][0] == '-') { usage(); return 1; }
        else if (nfiles < 64) files[nfiles++] = argv[i];
    }
    if (!nfiles || !g_opt.out[0]) { usage(); return 1; }
    if (!g_opt.name[0]) {
        const char *b = strrchr(g_opt.out, '/'), *b2 = strrchr(g_opt.out, '\\');
        if (b2 && (!b || b2 > b)) b = b2;
        snprintf(g_opt.name, sizeof(g_opt.name), "%.*s", (int)sizeof(g_opt.name) - 1, b ? b + 1 : g_opt.out);
    }
    if (water_opt) water_path = water_opt;
    else if (!g_opt.no_sea && find_shp_water(argv[0], water_auto, sizeof(water_auto))) water_path = water_auto;
    printf("SyncOSM mapmaker 2.0: %d file(s) -> %s", nfiles, g_opt.out);
    if (g_opt.nlangs) { printf(", names also in"); for (i = 0; i < g_opt.nlangs; i++) printf(" %s", g_opt.langs[i]); }
    printf("\n");

    for (i = 0; i < nfiles; i++) {
#if defined(_WIN32) && defined(MAPMAKER_MINGW)
        struct _stat64 stt;
        if (_stat64(files[i], &stt) == 0 && stt.st_size > 0)
            in_mb += (double)stt.st_size / 1048576.0;
#else
        struct stat stt;
        if (stat(files[i], &stt) == 0) in_mb += (double)stt.st_size / 1048576.0;
#endif
    }
    if (tmp < 0) tmp = in_mb > 1024.0;              /* ~5 GB of RAM per GB of .osm.pbf without */
    make_dir(g_opt.out);
    if (tmp) tmp_files_on(g_opt.out);
    if (!logpath) logpath = getenv("MM_LOG");
    if (!logpath) logpath = "mapmaker.log";
    mm_log_open(logpath);
    printf("      log: %s\n", logpath);
    mm_logf("start: %d file(s) -> %s, input %.0f MB, tmp %s, region %.0f MB, check %s, threads %s",
            nfiles, g_opt.out, in_mb, tmp ? "on" : "off", g_opt.region_mb,
            no_check ? "skipped" : "on", getenv("MM_THREADS") ? getenv("MM_THREADS") : "auto");
    for (i = 0; i < nfiles; i++) mm_logf("input: %s", files[i]);

    int32_t core_mg[4] = { 0, 0, 0, 0 };
    int have_core = 0;
    if (g_opt.margin_km < 0) g_opt.margin_km = 0;
    {
        int all_shp = 1;
        for (i = 0; i < nfiles; i++) {
            size_t fl = strlen(files[i]);
            if (fl < 4 || (strcmp(files[i] + fl - 4, ".shp") && strcmp(files[i] + fl - 4, ".SHP"))) { all_shp = 0; break; }
        }
        if (all_shp) {
            water_path = NULL;                  /* the input shapefiles are the water source */
            printf("[1/6] reading shapefile(s)\n");
            mm_logf("[1/6] reading shapefile(s) start");
            for (i = 0; i < nfiles; i++) shp_read_water(files[i], NULL);
        } else {
            double core[4] = { 0, 0, 0, 0 };
            if (g_opt.has_bbox) { memcpy(core, g_opt.bbox_opt, sizeof(core)); have_core = 1; }
            else have_core = pbf_header_bbox(files, nfiles, core);
            if (have_core) {
                pbf_set_crop(core, g_opt.margin_km);
                pbf_core_bbox(core_mg);
                printf("      bbox lat %.4f..%.4f lon %.4f..%.4f, margin %.0f km\n", core[0], core[2], core[1], core[3], g_opt.margin_km);
                mm_logf("crop: bbox lat %.6f..%.6f lon %.6f..%.6f, margin %.1f km (portals: G1 nodes inside the bbox)",
                        core[0], core[2], core[1], core[3], g_opt.margin_km);
            } else {
                printf("      warning: no bbox in the input headers and no -bbox: no crop, no portals\n");
                mm_logf("warning: no bbox in the input headers and no -bbox: reading all data, no crop, no portals");
            }

            printf("[1/6] reading\n");
            mm_logf("[1/6] reading start");
            {
                double t = now_s();
                pbf_read_all(files, nfiles);
                mm_logf("[1/6] pbf_read_all done in %.1f s", now_s() - t);
            }
            if (have_core) {
                int32_t db[4];
                static const char *snames[4] = { "west", "east", "south", "north" };
                mm_logf("crop: dropped %llu node(s) outside bbox+margin", (unsigned long long)pbf_crop_dropped());
                if (pbf_data_bbox(db)) {
                    double mpp = m_per_mg((core_mg[1] + core_mg[3]) / 2.0);
                    double ext[4];
                    int s;
                    ext[0] = (core_mg[0] - db[0]) * mpp;
                    ext[1] = (db[2] - core_mg[2]) * mpp;
                    ext[2] = (core_mg[1] - db[1]) * mpp;
                    ext[3] = (db[3] - core_mg[3]) * mpp;
                    for (s = 0; s < 4; s++) if (ext[s] < 1000.0) {
                        printf("      warning: no data beyond the %s edge of the bbox: no buffer there, portals may not match\n", snames[s]);
                        mm_logf("warning: no data beyond the %s edge of the bbox (only %.0f m): no buffer there, portals may not match",
                                snames[s], ext[s] > 0 ? ext[s] : 0.0);
                    }
                    mm_logf("crop: data extends beyond the bbox: west %.0f m, east %.0f m, south %.0f m, north %.0f m",
                            ext[0], ext[1], ext[2], ext[3]);
                } else {
                    printf("      warning: no nodes read\n");
                    mm_logf("warning: no nodes read");
                }
            }
            if (water_path) {
                int32_t wclip[4];
                const int32_t *clip_bb = NULL;
                if (pbf_crop_bbox(wclip) || pbf_data_bbox(wclip)) clip_bb = wclip;
                if (!clip_bb) {
                    printf("      water: skipped (no bbox to clip %s)\n", water_path);
                    mm_logf("[1/6] water: skipped (no bbox to clip %s)", water_path);
                } else {
                    double t = now_s();
                    printf("      water: %s (clipped to map bbox)\n", water_path);
                    mm_logf("[1/6] water: shapefile %s, clipped to map bbox", water_path);
                    mm_count_snap();
                    shp_read_water(water_path, clip_bb);
                    mm_count_log("water: shapefile", t, NULL);
                }
            } else if (!g_opt.no_sea) {
                double t = now_s();
                mm_count_snap();
                sea_build();
                mm_count_log("sea: build", t, NULL);
            } else {
                printf("      sea: skipped (-nosea)\n");
                mm_logf("[1/6] sea: skipped (-nosea)");
            }
        }
    }
    {
        double t = now_s();
        classify_stats();
        mm_logf("[1/6] classify stats in %.1f s", now_s() - t);
    }
    log_temp("[1/6] reading done");

    printf("[2/6] road network\n");
    mm_logf("[2/6] road network start");
    graph_build();
    log_temp("[2/6] road network done");

    printf("[3/6] search\n");
    mm_logf("[3/6] search start");
    {
        double t = now_s();
        mm_count_snap();
        search_build();
        mm_count_log("search: build", t, NULL);
    }
    {
        double t = now_s();
        obj_store_finish();
        mm_logf("[3/6] geometry spool finished in %.1f s", now_s() - t);
    }
    log_temp("[3/6] search done");

    printf("[4/6] regions\n");
    mm_logf("[4/6] regions: estimating and splitting");
    {
        int lp = -1;
        double tr = now_s(), last_log = tr;
        char extra[128];
        mm_progress("objects estimate", 0, (uint64_t)g_nobj, "start", &lp);
        for (i = 0; i < (int)g_nobj; i++) {
            const obj_t *o = &g_obj[i];
            int k = sq_index((int32_t)(((int64_t)o->bb[0] + o->bb[2]) / 2), (int32_t)(((int64_t)o->bb[1] + o->bb[3]) / 2));
            g_sq[k].bytes += 6.0 + 2.5 * o->npts;
            if (o->bb[0] < bbox[0]) bbox[0] = o->bb[0];
            if (o->bb[1] < bbox[1]) bbox[1] = o->bb[1];
            if (o->bb[2] > bbox[2]) bbox[2] = o->bb[2];
            if (o->bb[3] > bbox[3]) bbox[3] = o->bb[3];
            if ((i & 0x3FFFF) == 0) {
                double nt = now_s();
                snprintf(extra, sizeof extra, "objects %zu/%zu, squares %zu", (size_t)i, g_nobj, g_nsq);
                mm_progress("objects estimate", (uint64_t)i, (uint64_t)g_nobj, extra, &lp);
                if (nt - last_log > 30) { mm_logf("[4/6] objects estimate %d%% - %s (%.0f s)", lp, extra, nt - tr); last_log = nt; }
            }
        }
        snprintf(extra, sizeof extra, "objects %zu, squares %zu", g_nobj, g_nsq);
        mm_progress("objects estimate", (uint64_t)g_nobj, (uint64_t)g_nobj, extra, &lp);
        mm_progress_end();
        mm_logf("[4/6] objects estimated: %s in %.1f s", extra, now_s() - tr);
    }
    {
        double ts = now_s();
        graph_estimate(sq_add);
        mm_logf("[4/6] graph_estimate done in %.1f s", now_s() - ts);
    }
    {
        double ts = now_s();
        sq_t *list = (sq_t *)xmalloc(g_nsq * sizeof(sq_t) + 1);
        memcpy(list, g_sq, g_nsq * sizeof(sq_t));
        split(0, 0, 0, list, g_nsq, g_opt.region_mb * 1048576.0);
        xfree(list);
        mm_logf("[4/6] regions split: %zu square(s) -> %zu region(s) in %.1f s", g_nsq, g_nreg, now_s() - ts);
    }
    printf("      %zu region(s) (split above %.0f MB of raw data)\n", g_nreg, g_opt.region_mb);
    mm_logf("[4/6] %zu region(s)", g_nreg);
    {
        double ts = now_s();
        region_index_build();
        mm_logf("[4/6] region lookup built in %.1f s", now_s() - ts);
    }
    {
        double ts = now_s();
        search_index_regions(region_of, g_nreg);
        mm_logf("[4/6] search objects grouped by region in %.1f s", now_s() - ts);
    }
    {
        double ts = now_s();
        graph_index_tiles_by_region(region_of, g_nreg);
        mm_logf("[4/6] graph tiles grouped by region in %.1f s", now_s() - ts);
    }
    make_dir(g_opt.out);

    {
        double ts = now_s();
        mm_logf("[4/6] building cells grid");
        cells_build_grid();
        mm_logf("[4/6] cells grid built in %.1f s", now_s() - ts);
    }
    log_temp("[4/6] regions done");
    {
        int nthreads = mm_cpu_count();
        const char *env_t = getenv("MM_THREADS");
        mm_thread_t threads[20];
        int ti;
        if (env_t && atoi(env_t) > 0) nthreads = atoi(env_t);
        if (nthreads > 20) nthreads = 20;
        if ((size_t)nthreads > g_nreg) nthreads = (int)g_nreg;
        if (nthreads < 1) nthreads = 1;
        printf("[5/6] writing regions (%d thread(s))\n", nthreads);
        mm_logf("[5/6] writing regions, %d thread(s)", nthreads);
        mm_mutex_init(&g_reg_mu);
        g_reg_next = 0;
        g_reg_done = 0;
        g_reg_total_bytes = 0;
        g_reg_bbox = bbox;
        if (g_nreg) {
            size_t oi;
            g_reg_order = (size_t *)xmalloc(g_nreg * sizeof(size_t));
            for (oi = 0; oi < g_nreg; oi++) g_reg_order[oi] = oi;
            qsort(g_reg_order, g_nreg, sizeof(size_t), cmp_reg_est);
        }
        if (nthreads == 1) {
            region_worker(NULL);
        } else {
            for (ti = 0; ti < nthreads; ti++) {
                if (mm_thread_create(&threads[ti], region_worker, NULL) != 0)
                    die("cannot create thread");
            }
            for (ti = 0; ti < nthreads; ti++) mm_thread_join(threads[ti]);
        }
        xfree(g_reg_order); g_reg_order = NULL;
        mm_mutex_destroy(&g_reg_mu);
        total_bytes += g_reg_total_bytes;
    }
    cells_free_grid();
    printf("\n");
    log_temp("[5/6] writing regions done");

    printf("[6/6] writing index.smi\n");
    mm_logf("[6/6] writing index start");
    snprintf(path, sizeof(path), "%s/index.smi", g_opt.out);
    g_cur = smf_open(path, SMF_INDEX, 0);
    {
        double t = now_s();
        int b;
        for (b = 0; b < SM_NBANDS; b++) {
            double tb;
            if (!k_sm_bands[b].in_index) continue;
            tb = now_s();
            g_cur_kind = SMB_CELL;
            mm_logf("[6/6] index band %d start", b);
            cells_write_band(b, 0, 0, put_block);
            mm_logf("[6/6] index band %d done in %.1f s", b, now_s() - tb);
        }
        mm_logf("[6/6] index cells done in %.1f s", now_s() - t);
    }
    g_cur_kind = SMB_G1;
    {
        double t = now_s();
        graph_write_g1(put_block);
        mm_logf("[6/6] graph_write_g1 done in %.1f s", now_s() - t);
    }
    if (have_core) {
        buf_t pb = { 0, 0, 0 };
        uint32_t np;
        graph_write_portals(&pb, core_mg);
        memcpy(&np, pb.p, 4);
        smf_put(g_cur, SMB_PORTALS, 0, &pb);
        printf("      portals: %u\n", np);
        mm_logf("[6/6] portals: %u node(s) in index.smi", np);
        if (!np) {
            printf("      warning: no portals (no main-road nodes inside the bbox): no cross-map links\n");
            mm_logf("warning: portals: none (no G1 main-road nodes inside the bbox): no cross-map links");
        }
        buf_free(&pb);
    } else {
        mm_logf("[6/6] portals: skipped (no bbox)");
    }
    {
        buf_t b = { 0, 0, 0 };
        sm_info_t info;
        double t = now_s();
        search_write_towns(&b, region_of);
        mm_logf("[6/6] search_write_towns done in %.1f s", now_s() - t);
        smf_put(g_cur, SMB_TOWNS, 0, &b);
        {
            double ti = now_s();
            search_write_name_index(put_block_kind);
            mm_logf("[6/6] search_write_name_index done in %.1f s", now_s() - ti);
        }
        memset(&info, 0, sizeof(info));
        snprintf(info.name, sizeof(info.name), "%s", g_opt.name);
        for (i = 0; i < g_opt.nlangs; i++) memcpy(info.langs[i], g_opt.langs[i], 4);
        info.nregions = (uint32_t)g_nreg;
        info.ntowns = search_ntowns();
        memcpy(info.bbox, bbox, sizeof(bbox));
        info.created = (uint32_t)time(NULL);
        info.g0_depth = 13;
        info.g1_depth = 10;
        b.n = 0;
        buf_put(&b, &info, sizeof(info));
        buf_put(&b, g_reg, g_nreg * sizeof(sm_region_t));
        smf_put(g_cur, SMB_INFO, 0, &b);
        buf_free(&b);
    }
    total_bytes += smf_close(g_cur, bbox);
    write_version_txt(g_opt.out, files, nfiles, water_path);
    cells_stats();
    printf("done: %s, %.1f MB in %zu region(s) + index, %.0f s\n", g_opt.out, total_bytes / 1048576.0, g_nreg, now_s() - t0);
    if (tmp) printf("      temp files: %.0f MB at most\n", tmp_files_peak() / 1048576.0);
    mm_logf("done: %.1f MB in %zu region(s) + index, %.0f s total", total_bytes / 1048576.0, g_nreg, now_s() - t0);
    log_temp("index done");
    if (no_check) {
        mm_logf("final check skipped (--no-check)");
        obj_store_cleanup();
        mm_log_close();
        return 0;
    }
    printf("checking...\n");
    mm_logf("final check start");
    {
        int rc = map_check(g_opt.out);
        mm_logf("final check done rc=%d", rc);
        obj_store_cleanup();
        mm_log_close();
        return rc == 0 ? 0 : 2;
    }
}
