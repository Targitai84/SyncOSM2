/* smap.c -- SyncOSM 2.0 map folders: index, regions opened on demand, blocks */
#include "smap.h"
#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <pthread.h>
#include <zlib.h>
#include <math.h>

/* A file directory is never loaded as a whole: entries are found by binary
 * search through pread; a few 4 KB pages of the directory are kept in RAM. */
#define SM_DIR_PAGE      4096u
#define SM_DIR_PAGES     4
#define SM_DIR_PER_PAGE  (SM_DIR_PAGE / sizeof(sm_dirent_t))

typedef struct {
    int      fd;
    uint32_t n;                      /* number of directory entries */
    uint32_t off;                    /* directory file offset */
    uint32_t pg[SM_DIR_PAGES];       /* cached page numbers */
    uint32_t stamp[SM_DIR_PAGES];
    uint32_t tick;
    uint8_t *buf;                    /* SM_DIR_PAGES * SM_DIR_PAGE, NULL: not yet */
} sm_dir_t;

typedef struct {
    char         dir[256];
    sm_info_t    info;
    sm_region_t *regions;
    int          nregions;
    sm_dir_t     idx;                /* index.smi */
    char         ver_created[32];    /* version.txt next to index.smi */
    char         ver_origin[16];
    char         ver_name[80];
} map_t;

typedef struct {
    int          map, region;        /* -1: free */
    sm_dir_t     dir;
    unsigned     last_use;
    int          busy;               /* reads in progress */
    int          bad;                /* could not be opened: do not retry every time */
} slot_t;

static map_t   g_m[SMAP_MAX_MAPS];
static int     g_nm;
static slot_t  g_slot[SMAP_MAX_OPEN];
static unsigned g_tick;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static unsigned long g_reads, g_read_kb;

static int read_at(int fd, void *buf, size_t n, uint64_t off)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (char *)buf + got, n - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static void dir_close(sm_dir_t *d)
{
    if (d->fd >= 0) close(d->fd);
    free(d->buf);
    d->fd = -1; d->buf = NULL; d->n = 0; d->off = 0; d->tick = 0;
}

/* header of a file: the directory stays on disk; 0 ok */
static int open_file(const char *path, int ftype, sm_dir_t *d)
{
    sm_header_t h;
    int i;
    d->fd = -1; d->n = 0; d->off = 0; d->tick = 0; d->buf = NULL;
    for (i = 0; i < SM_DIR_PAGES; i++) { d->pg[i] = 0xFFFFFFFFu; d->stamp[i] = 0; }
    d->fd = open(path, O_RDONLY);
    if (d->fd < 0) return -1;
    if (read_at(d->fd, &h, sizeof(h), 0) != 0 || h.magic != SM_MAGIC || h.version != SM_VERSION || (int)h.ftype != ftype) {
        navlog("map: %s is not a SyncOSM 2.0 file (or a newer version)", path);
        close(d->fd); d->fd = -1;
        return -1;
    }
    d->n = h.nblocks;
    d->off = h.dir_off;
    return 0;
}

/* copy of one directory entry (binary search step); NULL on a read error */
static const sm_dirent_t *dir_entry(sm_dir_t *d, uint32_t idx, sm_dirent_t *tmp)
{
    uint32_t pg = idx / SM_DIR_PER_PAGE, in = idx % SM_DIR_PER_PAGE;
    int i, slot = -1;
    uint8_t *page;
    if (!d->buf) {
        d->buf = (uint8_t *)malloc(SM_DIR_PAGES * SM_DIR_PAGE);
        if (!d->buf) return NULL;
    }
    for (i = 0; i < SM_DIR_PAGES; i++) {
        page = d->buf + (size_t)i * SM_DIR_PAGE;
        if (d->pg[i] == pg) {
            d->stamp[i] = ++d->tick;
            memcpy(tmp, page + (size_t)in * sizeof(*tmp), sizeof(*tmp));
            return tmp;
        }
        if (slot < 0 || d->stamp[i] < d->stamp[slot]) slot = i;
    }
    {
        uint64_t base = (uint64_t)d->off + (uint64_t)pg * SM_DIR_PAGE;
        uint64_t left = (uint64_t)d->n * sizeof(sm_dirent_t) - (uint64_t)pg * SM_DIR_PAGE;
        size_t len = left < SM_DIR_PAGE ? (size_t)left : SM_DIR_PAGE;
        page = d->buf + (size_t)slot * SM_DIR_PAGE;
        /* A failed or partial read must not leave the old page marked valid. */
        d->pg[slot] = 0xFFFFFFFFu;
        if (read_at(d->fd, page, len, base) != 0) return NULL;
        d->pg[slot] = pg;
        d->stamp[slot] = ++d->tick;
        memcpy(tmp, page + (size_t)in * sizeof(*tmp), sizeof(*tmp));
        return tmp;
    }
}

/* binary search of the directory in the file; 1: found, *out filled */
static int dir_find(sm_dir_t *d, int kind, uint64_t key, sm_dirent_t *out)
{
    uint32_t lo = 0, hi = d->n;
    sm_dirent_t e;
    int i;
    /* a cached page that covers the key: search inside it, no file read */
    if (d->buf) {
        for (i = 0; i < SM_DIR_PAGES; i++) {
            uint32_t start, cnt;
            sm_dirent_t first, last;
            uint8_t *page;
            if (d->pg[i] == 0xFFFFFFFFu) continue;
            start = d->pg[i] * SM_DIR_PER_PAGE;
            if (start >= d->n) continue;
            cnt = d->n - start;
            if (cnt > SM_DIR_PER_PAGE) cnt = SM_DIR_PER_PAGE;
            page = d->buf + (size_t)i * SM_DIR_PAGE;
            memcpy(&first, page, sizeof(first));
            memcpy(&last, page + (size_t)(cnt - 1) * sizeof(last), sizeof(last));
            if ((int)first.kind > kind || ((int)first.kind == kind && first.key > key)) continue;
            if ((int)last.kind < kind || ((int)last.kind == kind && last.key < key)) continue;
            lo = 0; hi = cnt;
            while (lo < hi) {
                uint32_t m = lo + (hi - lo) / 2;
                memcpy(&e, page + (size_t)m * sizeof(e), sizeof(e));
                if ((int)e.kind < kind || ((int)e.kind == kind && e.key < key)) lo = m + 1; else hi = m;
            }
            if (lo >= cnt) return 0;
            memcpy(&e, page + (size_t)lo * sizeof(e), sizeof(e));
            if ((int)e.kind != kind || e.key != key) return 0;
            d->stamp[i] = ++d->tick;
            *out = e;
            return 1;
        }
    }
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (!dir_entry(d, m, &e)) return 0;
        if ((int)e.kind < kind || ((int)e.kind == kind && e.key < key)) lo = m + 1; else hi = m;
    }
    if (lo >= d->n || !dir_entry(d, lo, &e)) return 0;
    if ((int)e.kind != kind || e.key != key) return 0;
    *out = e;
    return 1;
}

static uint8_t *read_block(int fd, const sm_dirent_t *e, size_t *len)
{
    uint8_t *c, *u;
    *len = 1;
    if ((e->method != 0 && e->method != 8) ||
        (e->method == 0 && e->csize != e->usize) ||
        e->csize == UINT32_MAX || e->usize == UINT32_MAX) {
        navlog("map: invalid block sizes or compression method");
        return NULL;
    }
    c = (uint8_t *)malloc((size_t)e->csize + 1);
    if (!c) return NULL;
    if (read_at(fd, c, e->csize, e->off) != 0) { free(c); return NULL; }
    pthread_mutex_lock(&g_mx);
    g_reads++;
    g_read_kb += e->csize / 1024;
    pthread_mutex_unlock(&g_mx);
    if (e->method == 0) u = c;
    else {
        z_stream zs;
        int rc;
        u = (uint8_t *)malloc((size_t)e->usize + 1);
        if (!u) { free(c); return NULL; }
        memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, -15) != Z_OK) { free(c); free(u); return NULL; }
        zs.next_in = c; zs.avail_in = e->csize;
        zs.next_out = u; zs.avail_out = e->usize;
        rc = inflate(&zs, Z_FINISH);
        inflateEnd(&zs);
        free(c);
        if (rc != Z_STREAM_END || zs.total_out != e->usize) { free(u); navlog("map: a block does not inflate"); return NULL; }
    }
    if (crc32(0L, u, e->usize) != e->crc) { free(u); navlog("map: a block has a wrong crc (damaged file?)"); return NULL; }
    *len = e->usize;
    return u;
}

/* ------------------------------------------------------------ projection */

#define R_EARTH 6371000.0
void bm_geo_to_mg(double lat, double lon, double *x, double *y)
{
    if (lat > 85.0) lat = 85.0;
    if (lat < -85.0) lat = -85.0;
    *x = R_EARTH * lon * M_PI / 180.0;
    *y = R_EARTH * log(tan(M_PI / 4 + lat * M_PI / 360.0));
}
void bm_mg_to_geo(double x, double y, double *lat, double *lon)
{
    *lon = x / R_EARTH * 180.0 / M_PI;
    *lat = (2.0 * atan(exp(y / R_EARTH)) - M_PI / 2) * 180.0 / M_PI;
}

/* ------------------------------------------------------------ maps */

static int open_map(const char *dir)
{
    map_t *m = &g_m[g_nm];
    char path[320];
    sm_dirent_t ec;
    uint8_t *info;
    size_t len;
    if (strlen(dir) >= sizeof(m->dir) || snprintf(path, sizeof(path), "%s/index.smi", dir) >= (int)sizeof(path)) {
        navlog("map: directory path too long: %s", dir);
        return -1;
    }
    memset(m, 0, sizeof(*m));
    m->idx.fd = -1;
    strcpy(m->dir, dir);
    if (open_file(path, SMF_INDEX, &m->idx) != 0) return -1;
    info = dir_find(&m->idx, SMB_INFO, 0, &ec) ? read_block(m->idx.fd, &ec, &len) : NULL;
    if (!info || len < sizeof(sm_info_t)) {
        navlog("map: %s: no map info", path);
        free(info); dir_close(&m->idx);
        return -1;
    }
    memcpy(&m->info, info, sizeof(sm_info_t));
    if (m->info.nregions > (len - sizeof(sm_info_t)) / sizeof(sm_region_t) ||
        !memchr(m->info.name, 0, sizeof(m->info.name))) {
        navlog("map: %s: invalid map info", path);
        free(info); dir_close(&m->idx);
        return -1;
    }
    m->nregions = (int)m->info.nregions;
    m->regions = (sm_region_t *)malloc((size_t)m->nregions * sizeof(sm_region_t) + 1);
    if (!m->regions) {
        navlog("map: %s: out of memory", path);
        free(info); dir_close(&m->idx);
        return -1;
    }
    memcpy(m->regions, info + sizeof(sm_info_t), (size_t)m->nregions * sizeof(sm_region_t));
    free(info);
    {
        int i;
        for (i = 0; i < m->nregions; i++) if (!memchr(m->regions[i].file, 0, sizeof(m->regions[i].file))) {
            navlog("map: %s: invalid region filename", path);
            free(m->regions); m->regions = NULL; dir_close(&m->idx);
            return -1;
        }
    }
    {
        char vp[400], line[256];
        FILE *vf;
        if (snprintf(vp, sizeof(vp), "%s/version.txt", dir) < (int)sizeof(vp) && (vf = fopen(vp, "r"))) {
            while (fgets(line, sizeof(line), vf)) {
                char *eq = strchr(line, '='), *e, *k = line;
                if (!eq) continue;
                *eq++ = 0;
                e = eq + strlen(eq);
                while (e > eq && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
                while (*k == ' ' || *k == '\t') k++;
                if (!strcmp(k, "created")) snprintf(m->ver_created, sizeof(m->ver_created), "%s", eq);
                else if (!strcmp(k, "origin")) snprintf(m->ver_origin, sizeof(m->ver_origin), "%s", eq);
                else if (!strcmp(k, "name")) snprintf(m->ver_name, sizeof(m->ver_name), "%s", eq);
            }
            fclose(vf);
        }
    }
    {
        double la0, lo0, la1, lo1;
        bm_mg_to_geo(m->info.bbox[0], m->info.bbox[1], &la0, &lo0);
        bm_mg_to_geo(m->info.bbox[2], m->info.bbox[3], &la1, &lo1);
        navlog("map %s: \"%s\", %d region(s), %u towns, lat %.4f..%.4f lon %.4f..%.4f%s%s%s%s",
               dir, m->info.name, m->nregions, m->info.ntowns, la0, la1, lo0, lo1,
               m->info.langs[0][0] ? ", names also in " : "", m->info.langs[0], m->info.langs[1][0] ? " " : "", m->info.langs[1]);
    }
    g_nm++;
    return 0;
}

/* official maps come first: 0 official, 1 unknown, 2 unofficial */
typedef struct { char name[128]; int rank; } mdir_t;

static int is_earth_name(const char *s)
{
    static const char e[] = "earth";
    int i;
    for (i = 0; i < 5; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        if (c != e[i]) return 0;
    }
    return s[5] == '\0';
}

static int ver_rank_dir(const char *root, const char *dname)
{
    char p[420], line[128];
    FILE *f;
    int rank = 1;
    if (is_earth_name(dname)) return -1;
    snprintf(p, sizeof(p), "%s/%s/version.txt", root, dname);
    if (!(f = fopen(p, "r"))) return 1;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "origin=", 7)) {
            if (!strncmp(line + 7, "official", 8)) rank = 0;
            else if (!strncmp(line + 7, "unofficial", 10)) rank = 2;
            break;
        }
    }
    fclose(f);
    return rank;
}

static int cmp_mdir(const void *a, const void *b)
{
    const mdir_t *x = (const mdir_t *)a, *y = (const mdir_t *)b;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    return strcmp(x->name, y->name);
}

int smap_init(const char *const *roots, int nroots)
{
    int r, i;
    for (i = 0; i < SMAP_MAX_OPEN; i++) { g_slot[i].map = -1; g_slot[i].dir.fd = -1; }
    for (r = 0; r < nroots && g_nm < SMAP_MAX_MAPS; r++) {
        DIR *d = opendir(roots[r]);
        struct dirent *de;
        mdir_t *list = NULL;
        size_t nn = 0, cap = 0, k;
        if (!d) continue;
        navlog("maps: scanning %s", roots[r]);
        while ((de = readdir(d)) != NULL) {
            char p[400];
            struct stat st;
            if (de->d_name[0] == '.') continue;
            if (strlen(de->d_name) >= sizeof(list[0].name)) {
                navlog("maps: directory name too long in %s: %s", roots[r], de->d_name);
                continue;
            }
            snprintf(p, sizeof(p), "%s/%s/index.smi", roots[r], de->d_name);
            if (stat(p, &st) == 0) {
                if (nn == cap) {
                    cap = cap ? cap * 2 : 32;
                    mdir_t *next = (mdir_t *)realloc(list, cap * sizeof(mdir_t));
                    if (!next) break;
                    list = next;
                }
                snprintf(list[nn].name, sizeof(list[nn].name), "%s", de->d_name);
                list[nn].rank = ver_rank_dir(roots[r], de->d_name);
                nn++;
            } else {
                size_t l = strlen(de->d_name);
                if (l > 4 && !strcmp(de->d_name + l - 4, ".bin"))
                    navlog("maps: %s/%s is a map of SyncOSM 1.x - make it again with map-tools 2.0", roots[r], de->d_name);
            }
        }
        closedir(d);
        if (list && nn > 1) qsort(list, nn, sizeof(mdir_t), cmp_mdir);
        for (k = 0; k < nn && g_nm < SMAP_MAX_MAPS; k++) {
            char p[400];
            snprintf(p, sizeof(p), "%s/%s", roots[r], list[k].name);
            open_map(p);
        }
        free(list);
        if (g_nm) break;                     /* maps only from the first folder that has any */
    }
    {
        int a, b;
        for (a = 0; a < g_nm; a++) {
            const char *oa = g_m[a].ver_origin;
            if (strcmp(oa, "unofficial")) continue;
            for (b = 0; b < g_nm; b++) {
                const char *ob = g_m[b].ver_origin;
                double ox, oy, sa, si;
                const char *an, *bn;
                if (a == b || strcmp(ob, "official")) continue;
                ox = (double)((g_m[a].info.bbox[2] < g_m[b].info.bbox[2] ? g_m[a].info.bbox[2] : g_m[b].info.bbox[2]) -
                              (g_m[a].info.bbox[0] > g_m[b].info.bbox[0] ? g_m[a].info.bbox[0] : g_m[b].info.bbox[0]));
                oy = (double)((g_m[a].info.bbox[3] < g_m[b].info.bbox[3] ? g_m[a].info.bbox[3] : g_m[b].info.bbox[3]) -
                              (g_m[a].info.bbox[1] > g_m[b].info.bbox[1] ? g_m[a].info.bbox[1] : g_m[b].info.bbox[1]));
                if (ox <= 0 || oy <= 0) continue;
                sa = (double)(g_m[a].info.bbox[2] - g_m[a].info.bbox[0]) * (double)(g_m[a].info.bbox[3] - g_m[a].info.bbox[1]);
                si = ox * oy;
                if (sa > 0 && si < sa * 0.05) continue;      /* just touching: ignore */
                an = g_m[a].ver_name[0] ? g_m[a].ver_name : g_m[a].info.name;
                bn = g_m[b].ver_name[0] ? g_m[b].ver_name : g_m[b].info.name;
                navlog("map warning: unofficial map \"%s\" (%s) overlaps official map \"%s\" (%s): the official map is used first",
                       an, g_m[a].info.name, bn, g_m[b].info.name);
            }
        }
    }
    navlog("maps: %d map(s)", g_nm);
    return g_nm;
}

void smap_shutdown(void)
{
    int i;
    pthread_mutex_lock(&g_mx);
    for (i = 0; i < SMAP_MAX_OPEN; i++) {
        dir_close(&g_slot[i].dir);
        memset(&g_slot[i], 0, sizeof(g_slot[i]));
        g_slot[i].dir.fd = -1; g_slot[i].map = -1; g_slot[i].region = -1;
    }
    for (i = 0; i < g_nm; i++) { dir_close(&g_m[i].idx); free(g_m[i].regions); memset(&g_m[i], 0, sizeof(g_m[i])); g_m[i].idx.fd = -1; }
    g_nm = 0;
    pthread_mutex_unlock(&g_mx);
}

int smap_count(void) { return g_nm; }
const sm_info_t *smap_info(int m) { return m >= 0 && m < g_nm ? &g_m[m].info : NULL; }
const char *smap_ver_created(int m) { return m >= 0 && m < g_nm ? g_m[m].ver_created : ""; }
const char *smap_ver_origin(int m) { return m >= 0 && m < g_nm ? g_m[m].ver_origin : ""; }
const char *smap_ver_name(int m) { return m >= 0 && m < g_nm ? g_m[m].ver_name : ""; }
void smap_bbox(int m, int32_t *bb) { memcpy(bb, g_m[m].info.bbox, 4 * sizeof(int32_t)); }
const sm_region_t *smap_region(int m, int r) { return m >= 0 && m < g_nm && r >= 0 && r < g_m[m].nregions ? &g_m[m].regions[r] : NULL; }

int smap_lang_part(int m, const char *lang)
{
    int i;
    if (m < 0 || m >= g_nm || !lang || !*lang) return 0;
    for (i = 0; i < SM_MAX_LANGS; i++) {
        if (!g_m[m].info.langs[i][0] || !g_m[m].info.langs[i][1]) continue;
        if (lang[0] == g_m[m].info.langs[i][0] && lang[1] == g_m[m].info.langs[i][1]) return i + 1;
    }
    return 0;
}

/* the part at index want of a 0x1F-separated name; NULL when missing or empty */
static const char *name_span(const char *s, size_t len, int want, size_t *out_len)
{
    const char *p = s, *e = s + len, *q;
    int part = 0;
    if (want < 0) return NULL;
    while (p < e) {
        q = memchr(p, SM_NAME_SEP, (size_t)(e - p));
        if (part == want) {
            size_t l = q ? (size_t)(q - p) : (size_t)(e - p);
            if (!l) return NULL;
            *out_len = l;
            return p;
        }
        if (!q) break;
        p = q + 1;
        part++;
    }
    return NULL;
}

const char *smap_name_pick(const char *s, size_t len, int m, const char *lang, size_t *out_len)
{
    int cand[SM_MAX_LANGS + 3], nc = 0, i, j;
    const char *p;
    *out_len = 0;
    if (!s || !len) return s;
    j = smap_lang_part(m, lang);
    if (j > 0) cand[nc++] = j;                          /* the UI language */
    cand[nc++] = 0;                                     /* the native (main) name */
    j = smap_lang_part(m, "en");
    if (j > 0) cand[nc++] = j;                          /* English */
    for (i = 1; i <= SM_MAX_LANGS; i++) cand[nc++] = i; /* any other */
    for (i = 0; i < nc; i++) {
        if (i > 0) {                                    /* skip duplicates */
            int dup = 0;
            for (j = 0; j < i; j++) if (cand[j] == cand[i]) dup = 1;
            if (dup) continue;
        }
        p = name_span(s, len, cand[i], out_len);
        if (p) return p;
    }
    return s;
}

int smap_overlaps_official(int m)
{
    int b;
    if (m < 0 || m >= g_nm || strcmp(g_m[m].ver_origin, "unofficial")) return 0;
    for (b = 0; b < g_nm; b++) {
        double ox, oy, sa, si;
        if (b == m || strcmp(g_m[b].ver_origin, "official")) continue;
        ox = (double)((g_m[m].info.bbox[2] < g_m[b].info.bbox[2] ? g_m[m].info.bbox[2] : g_m[b].info.bbox[2]) -
                      (g_m[m].info.bbox[0] > g_m[b].info.bbox[0] ? g_m[m].info.bbox[0] : g_m[b].info.bbox[0]));
        oy = (double)((g_m[m].info.bbox[3] < g_m[b].info.bbox[3] ? g_m[m].info.bbox[3] : g_m[b].info.bbox[3]) -
                      (g_m[m].info.bbox[1] > g_m[b].info.bbox[1] ? g_m[m].info.bbox[1] : g_m[b].info.bbox[1]));
        if (ox <= 0 || oy <= 0) continue;
        sa = (double)(g_m[m].info.bbox[2] - g_m[m].info.bbox[0]) * (double)(g_m[m].info.bbox[3] - g_m[m].info.bbox[1]);
        si = ox * oy;
        if (sa > 0 && si < sa * 0.05) continue;          /* just touching: ignore */
        return 1;
    }
    return 0;
}

static int in_sq(int64_t x, int64_t y, uint64_t key)
{
    int d = SM_KEY_DEPTH(key);
    int64_t x0 = sm_x0(d, SM_KEY_IX(key)), y0 = sm_x0(d, SM_KEY_IY(key)), s = sm_side(d);
    return x >= x0 && x < x0 + s && y >= y0 && y < y0 + s;
}

int smap_region_of(int m, int32_t x, int32_t y)
{
    int r;
    if (m < 0 || m >= g_nm) return -1;
    for (r = 0; r < g_m[m].nregions; r++) if (in_sq(x, y, g_m[m].regions[r].key)) return r;
    return -1;
}

/* the region holding a square of a region band (its centre) */
static int region_of_key(int m, uint64_t key)
{
    int d = SM_KEY_DEPTH(key);
    int64_t s = sm_side(d);
    return smap_region_of(m, (int32_t)(sm_x0(d, SM_KEY_IX(key)) + s / 2), (int32_t)(sm_x0(d, SM_KEY_IY(key)) + s / 2));
}

/* caller holds g_mx; returns a slot with the region open (busy++), or NULL */
static slot_t *slot_get(int m, int r)
{
    int i, free_i = -1, lru = -1;
    for (i = 0; i < SMAP_MAX_OPEN; i++) {
        slot_t *s = &g_slot[i];
        if (s->map == m && s->region == r) { s->last_use = ++g_tick; if (s->bad) return NULL; s->busy++; return s; }
        if (s->map < 0) { if (free_i < 0) free_i = i; }
        else if (!s->busy && (lru < 0 || s->last_use < g_slot[lru].last_use)) lru = i;
    }
    if (free_i < 0) {
        if (lru < 0) return NULL;                 /* all busy */
        free_i = lru;
        dir_close(&g_slot[lru].dir);
    }
    {
        slot_t *s = &g_slot[free_i];
        char path[400];
        memset(s, 0, sizeof(*s));
        s->map = m; s->region = r; s->dir.fd = -1;
        s->last_use = ++g_tick;
        snprintf(path, sizeof(path), "%s/%s", g_m[m].dir, g_m[m].regions[r].file);
        if (open_file(path, SMF_REGION, &s->dir) != 0) {
            navlog("map: cannot open %s", path);
            s->bad = 1;
            return NULL;
        }
        s->busy = 1;
        return s;
    }
}

uint8_t *smap_read(int m, int kind, uint64_t key, size_t *len)
{
    sm_dirent_t ec;
    uint8_t *b;
    int found, fd;
    int in_index = kind == SMB_INFO || kind == SMB_G1 || kind == SMB_TOWNS || kind == SMB_PORTALS ||
                   kind == SMB_SIDX || kind == SMB_SENT ||
                   (kind == SMB_CELL && SM_KEY_BAND(key) < SM_NBANDS && k_sm_bands[SM_KEY_BAND(key)].in_index);
    *len = 0;
    if (m < 0 || m >= g_nm) return NULL;
    if (in_index) {
        pthread_mutex_lock(&g_mx);
        found = dir_find(&g_m[m].idx, kind, key, &ec);
        fd = g_m[m].idx.fd;
        pthread_mutex_unlock(&g_mx);
        return found ? read_block(fd, &ec, len) : NULL;
    }
    {
        int r = -1;
        slot_t *s;
        if (kind == SMB_CELL || kind == SMB_G0) r = region_of_key(m, key);
        if (r < 0) return NULL;
        pthread_mutex_lock(&g_mx);
        s = slot_get(m, r);
        if (!s) { pthread_mutex_unlock(&g_mx); return NULL; }
        found = dir_find(&s->dir, kind, key, &ec);
        fd = s->dir.fd;
        pthread_mutex_unlock(&g_mx);
        b = found ? read_block(fd, &ec, len) : NULL;
        pthread_mutex_lock(&g_mx);
        s->busy--;
        pthread_mutex_unlock(&g_mx);
        return b;
    }
}

uint8_t *smap_read_region(int m, int r, int kind, uint64_t key, size_t *len)
{
    sm_dirent_t ec;
    uint8_t *b;
    int found, fd;
    slot_t *s;
    *len = 0;
    if (m < 0 || m >= g_nm || r < 0 || r >= g_m[m].nregions) return NULL;
    pthread_mutex_lock(&g_mx);
    s = slot_get(m, r);
    if (!s) { pthread_mutex_unlock(&g_mx); return NULL; }
    found = dir_find(&s->dir, kind, key, &ec);
    fd = s->dir.fd;
    pthread_mutex_unlock(&g_mx);
    b = found ? read_block(fd, &ec, len) : NULL;
    pthread_mutex_lock(&g_mx);
    s->busy--;
    pthread_mutex_unlock(&g_mx);
    return b;
}

int smap_nregions(int m) { return m >= 0 && m < g_nm ? g_m[m].nregions : 0; }

void smap_stats(smap_stats_t *st)
{
    int i;
    memset(st, 0, sizeof(*st));
    pthread_mutex_lock(&g_mx);
    for (i = 0; i < SMAP_MAX_OPEN; i++) if (g_slot[i].map >= 0 && !g_slot[i].bad) {
        st->open_regions++;
        st->dir_bytes += SM_DIR_PAGES * SM_DIR_PAGE;
    }
    st->reads = g_reads;
    st->read_kb = g_read_kb;
    pthread_mutex_unlock(&g_mx);
}
