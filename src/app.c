/*
 * app.c -- syncosm main loop: maps, camera, touch, HTTP control, heartbeat.
 *
 * The QML app owns the screen area; it tells syncosm where to put the window
 * (/api/view, repeated every 500 ms as a heartbeat) and syncosm hides the
 * window by itself when the heartbeat stops (app closed, HMI switched to
 * another screen, QML crashed).
 */

#include "app.h"
#include "smap.h"
#include "tiles.h"
#include "render.h"
#include "style.h"
#include "plat.h"
#include "httpsrv.h"
#include "navlog.h"
#include "pcmplay.h"
#include "text.h"
#include "labels.h"
#include "gps.h"
#include "track.h"
#include "navdb.h"
#include "route.h"
#include "cluster.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>

#define MAX_MAPS   16
/* the last view (position and zoom) survives reboots here; the installer
 * creates the folder and the uninstaller removes it */
#define STATE_DIR_DEFAULT "/fs/rwdata/fmods/apps/syncosm"
#define STATE_FILE        "last_view.txt"
#define STATE_SAVE_MS     60000      /* while running: at most once a minute, */
#define STATE_SAVE_MIN_M  100.0      /* and only when the view moved this far or the zoom changed */
#define ZOOM_MIN   7.0      /* overview cells start here */
#define ZOOM_MAX   20.5     /* street level with house numbers and junction detail */

/* -------------------------------------------------------------------- */
/* configuration                                                         */

typedef struct {
    int        port;
    plat_cfg_t plat;
    int        cache_mb;
    int        graph_mb;            /* memory for the road graph of the route worker */
    int        hb_timeout_ms;
    int        depth_bias;
    int        log_tiles;
    int        offset_x, offset_y;
    double     start_lat, start_lon, start_zoom;
    int        debug_show;          /* show full screen without the QML app */
    char       theme[32];           /* start theme (the page switches day/night) */
    char       gps_file[128];       /* test only: JSON position file instead of NAV */
    int        idle_quit_ms;        /* quit when the app sends nothing for this long */
    int        anim_fps;            /* frame rate while the car moves */
    int        gps_blend_ms;        /* how fast a correction at a new fix fades */
    int        label_refresh_ms;    /* re-place labels at least this often while moving */
    double     tilt;                /* pseudo 3D angle in course-up mode, 0 = flat */
    double     off_route_m;         /* reroute when this far from the route */
    double     snap_m;              /* draw the car on the route / road only when GPS is this close */
    int        orient;              /* start orientation: 0 north up, 1 course up */
    int        view3d;              /* start in pseudo 3D */
    int        follow;              /* keep the car in the middle */
    int        log;                 /* 1: write <usb>/maps/syncosm.log */
    int        map_cache;           /* 1: draw the map into a texture now and then, reuse it */
    int        cluster_mode;        /* 0 off, 1 Ford, 2 GAL */
    char       language[16];        /* UI language for the page (lang/<code>.txt) */
} cfg_t;

static cfg_t g_cfg;
static char  g_state_dir[256] = STATE_DIR_DEFAULT;   /* the saved view lives here */
static char  g_appdir[256] = ".";

static void cfg_defaults(cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->port = SYNCOSM_PORT;
    c->plat.zorder = 10;
    c->plat.display = -1;
    c->plat.pipeline = -1;
    c->plat.msaa = 4;
    c->plat.touch = 1;
    c->plat.swap_interval = 1;
    c->cache_mb = 48;
    c->graph_mb = 48;
    c->hb_timeout_ms = 3000;
    snprintf(c->plat.join_group, sizeof(c->plat.join_group), "auto");
    snprintf(c->theme, sizeof(c->theme), "day");
    c->idle_quit_ms = 20000;
    c->anim_fps = 25;
    c->gps_blend_ms = 400;
    c->label_refresh_ms = 1000;
    c->tilt = 45;
    c->off_route_m = 100;
    c->snap_m = 15;
    c->follow = 1;
    snprintf(c->language, sizeof(c->language), "en");
    c->map_cache = 1;
}

static void cfg_set(cfg_t *c, const char *k, const char *v)
{
    if (!strcmp(k, "port")) c->port = atoi(v);
    else if (!strcmp(k, "zorder")) c->plat.zorder = atoi(v);
    else if (!strcmp(k, "display")) c->plat.display = atoi(v);
    else if (!strcmp(k, "pipeline")) c->plat.pipeline = atoi(v);
    else if (!strcmp(k, "msaa")) c->plat.msaa = atoi(v);
    else if (!strcmp(k, "touch")) c->plat.touch = atoi(v);
    else if (!strcmp(k, "swap_interval")) c->plat.swap_interval = atoi(v);
    else if (!strcmp(k, "cache_mb")) c->cache_mb = atoi(v);
    else if (!strcmp(k, "graph_mb")) c->graph_mb = atoi(v);
    else if (!strcmp(k, "heartbeat_ms")) c->hb_timeout_ms = atoi(v);
    else if (!strcmp(k, "depth_bias")) c->depth_bias = atoi(v);
    else if (!strcmp(k, "log_tiles")) c->log_tiles = atoi(v);
    else if (!strcmp(k, "offset_x")) c->offset_x = atoi(v);
    else if (!strcmp(k, "offset_y")) c->offset_y = atoi(v);
    else if (!strcmp(k, "lat")) c->start_lat = atof(v);
    else if (!strcmp(k, "lon")) c->start_lon = atof(v);
    else if (!strcmp(k, "zoom")) c->start_zoom = atof(v);
    else if (!strcmp(k, "debug_show")) c->debug_show = atoi(v);
    else if (!strcmp(k, "join_group")) snprintf(c->plat.join_group, sizeof(c->plat.join_group), "%s", v);
    else if (!strcmp(k, "theme")) snprintf(c->theme, sizeof(c->theme), "%s", v);
    else if (!strcmp(k, "gps_file")) snprintf(c->gps_file, sizeof(c->gps_file), "%s", v);
    else if (!strcmp(k, "follow")) c->follow = atoi(v);
    else if (!strcmp(k, "idle_quit_ms")) c->idle_quit_ms = atoi(v);
    else if (!strcmp(k, "anim_fps")) c->anim_fps = atoi(v);
    else if (!strcmp(k, "gps_blend_ms")) c->gps_blend_ms = atoi(v);
    else if (!strcmp(k, "label_refresh_ms")) c->label_refresh_ms = atoi(v);
    else if (!strcmp(k, "tilt")) c->tilt = atof(v);
    else if (!strcmp(k, "off_route_m")) c->off_route_m = atof(v);
    else if (!strcmp(k, "snap_m")) c->snap_m = atof(v);
    else if (!strcmp(k, "orient")) c->orient = !strcmp(v, "course") || !strcmp(v, "1");
    else if (!strcmp(k, "view3d")) c->view3d = atoi(v);
    else if (!strcmp(k, "log")) c->log = atoi(v);
    else if (!strcmp(k, "map_cache")) c->map_cache = atoi(v);
    else if (!strcmp(k, "cluster_mode")) {
        int m = atoi(v);
        c->cluster_mode = m >= CLUSTER_OFF && m <= CLUSTER_GAL ? m : CLUSTER_OFF;
    }
    else if (!strcmp(k, "state_dir")) {
        if (*v) snprintf(g_state_dir, sizeof(g_state_dir), "%s", v);
        while (strlen(g_state_dir) > 1 && g_state_dir[strlen(g_state_dir) - 1] == '/') g_state_dir[strlen(g_state_dir) - 1] = '\0';
    }
    else if (!strcmp(k, "language")) {
        size_t i;
        snprintf(c->language, sizeof(c->language), "%s", v);
        for (i = 0; c->language[i]; i++)          /* a file name part: letters only */
            if (!((c->language[i] >= 'a' && c->language[i] <= 'z') || (c->language[i] >= 'A' && c->language[i] <= 'Z') ||
                  c->language[i] == '_' || c->language[i] == '-')) { c->language[i] = '\0'; break; }
        if (!c->language[0]) snprintf(c->language, sizeof(c->language), "en");
    }
    else { navlog("cfg: unknown key '%s'", k); return; }
    navlog("cfg: %s = %s", k, v);
}

static int cfg_load_file(cfg_t *c, const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];
    if (!f) return 0;
    navlog("cfg: reading %s", path);
    while (fgets(line, sizeof(line), f)) {
        char *p = line, *eq, *e;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\n' || *p == '\r' || !*p) continue;
        eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        e = eq;
        while (e > p && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
        if (!*p) continue;
        eq++;
        while (*eq == ' ' || *eq == '\t') eq++;
        {   /* inline comment: "key = value   # text" */
            char *h = eq;
            while ((h = strchr(h, '#')) != NULL) {
                if (h == eq || h[-1] == ' ' || h[-1] == '\t') { *h = '\0'; break; }
                h++;
            }
        }
        e = eq + strlen(eq);
        while (e > eq && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
        cfg_set(c, p, eq);
    }
    fclose(f);
    return 1;
}

/* USB folders where the user keeps maps and settings */
static const char *k_usb_maps[] = { "/fs/usb0/maps", "/fs/usb1/maps", "/fs/usb2/maps", "/fs/usb3/maps" };
#define N_USB_MAPS ((int)(sizeof(k_usb_maps) / sizeof(k_usb_maps[0])))

/* the installed syncosm.cfg, then <usb>/maps/syncosm.cfg on top of it */
static void cfg_load(cfg_t *c)
{
    char path[320];
    int i;
    cfg_defaults(c);
    snprintf(path, sizeof(path), "%s/syncosm.cfg", g_appdir);
    cfg_load_file(c, path);
    for (i = 0; i < N_USB_MAPS; i++) {
        snprintf(path, sizeof(path), "%s/syncosm.cfg", k_usb_maps[i]);
        if (cfg_load_file(c, path)) break;
    }

}

/* -------------------------------------------------------------------- */
/* maps                                                                  */

static int      g_nmaps;

/* maps come only from the maps folder of the USB stick(s): every folder
 * there with an index.smi (SyncOSM 2.0) */
static void scan_maps(void)
{
    const char *roots[N_USB_MAPS + 1];
    int n = 0, i;
    for (i = 0; i < N_USB_MAPS; i++) roots[n++] = k_usb_maps[i];
    g_nmaps = smap_init(roots, n);
}

/* -------------------------------------------------------------------- */
/* shared state between the HTTP thread and the render loop             */

static pthread_mutex_t g_cmx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int    have_rect, x, y, w, h;
    long long hb_ms;
    int    hide;
    int    zoom_steps;
    double pan_dx, pan_dy;
    int    have_center;
    double lat, lon, zoom;
    int    quit;
    int    have_zorder, zorder;
    int    list_windows;
    int    have_pipeline, pipeline;
    int    home;
    char   theme[32];
    int    have_theme;
    char   language[16];
    int    have_language;
    int    follow;                  /* -1 none, 0 off, 1 on */
    long long alive_ms;             /* last request of any kind from the app */
    int    redraw;
    int    route_cancel;
    int    have_orient, orient;
} g_cmd;

static volatile sig_atomic_t g_sig_quit;     /* SIGTERM / SIGINT / SIGHUP */

void app_request_quit(void)
{
    g_sig_quit = 1;
}

static struct {
    int    visible, x, y, w, h;
    double lat, lon, zoom;
    int    draws, tiles, pending;
    char   error[160];
    char   stage[48];
} g_stat;

static void set_stage(const char *st)
{
    pthread_mutex_lock(&g_cmx);
    snprintf(g_stat.stage, sizeof(g_stat.stage), "%s", st);
    pthread_mutex_unlock(&g_cmx);
    navlog("stage: %s", st);
}

static void set_error(const char *msg)
{
    pthread_mutex_lock(&g_cmx);
    snprintf(g_stat.error, sizeof(g_stat.error), "%s", msg);
    pthread_mutex_unlock(&g_cmx);
}

static camera_t g_cam;
static gps_t    g_gps;
static int      g_follow = 1;
static double   g_car_x, g_car_y;     /* mg units, smoothed pose that is drawn */
static double   g_car_h;              /* degrees */
static int      g_car_moving;         /* track_pose says the pose still changes */

/* labels placed in the last full pass; while only the centre moves they are
 * drawn again shifted instead of placed anew every frame */
#define LAB_MAX_SHIFT 96.0
static struct {
    int       valid;
    camera_t  cam;
    long long at_ms;
    int       partial;
} g_lab;
static double   g_lab_ms_sum;         /* stats: time in full label passes */

/* ---------------------------------------------------------- navigation */
/* routing + search data of every map; the active one is the map the car
 * (or, without GPS, the map centre) is in. Routes can cross linked maps. */
static navdb_t   g_dbs[MAX_MAPS];
static char      g_db_names[MAX_MAPS][64];
static int       g_db_map[MAX_MAPS];    /* index into g_maps */
static int       g_ndb;
static navdb_t  *volatile g_dba;        /* active map */
static navdb_t  *g_route_db;            /* the map of the active route (main loop) */
static volatile int g_have_db;         /* 0 loading, 1 ready, -1 none */
static int       g_orient;              /* 0 north up, 1 map turns with the course */
static int       g_tilt_on;             /* pseudo 3D on/off, independent of g_orient */
static long long g_cam_anim_ms;         /* last camera mode animation step */

/* everything below is guarded by g_nmx: the HTTP thread reads it for
 * /api/status, the route worker writes results */
static pthread_mutex_t g_nmx = PTHREAD_MUTEX_INITIALIZER;
static route_t   g_route;               /* active route (npts 0 = none) */
static int       g_route_ver;           /* bumps on every new route */
static route_pos_t g_rpos;              /* car on the route (from GPS fixes) */
static int       g_off_count, g_wrong_count;
static long long g_last_reroute_ms;
static int       g_arrived;
static long long g_arrived_ms;
static int       g_via_next;            /* waypoints of g_route already passed */
static int       g_route_file_dirty;    /* route.txt must follow g_route (main loop writes it) */
/* the route from route.txt, driven again once GPS and the nav data are there */
static struct {
    int         pending;
    double      dx, dy;
    char        name[128];
    route_via_t via[ROUTE_MAX_VIA];
    int         nvia;
} g_resume;
static char      g_nav_err[96];
static int       g_pin_valid;
static double    g_pin_x, g_pin_y;
static char      g_pin_title[128], g_pin_sub[96];
static char      g_road_name[96];
static int       g_road_maxspeed;
/* speed cameras: the next one ahead, and the ones on the active route */
static double    g_camw_dist = -1;     /* metres to the next camera ahead, -1 none */
static int       g_camw_ms;            /* its speed limit, 0 unknown */
static int       g_camw_idx = -1;
static double   *g_rcam_along;         /* route cameras: distance from the route start */
static int      *g_rcam_idx;
static int       g_nrcam;

/* route worker: one job at a time */
static pthread_mutex_t g_rjmx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rjcv = PTHREAD_COND_INITIALIZER;
static pthread_t g_route_th, g_nav_th;
static int g_route_th_ok, g_nav_th_ok;
static struct {
    int    pending, busy, reroute, quit;
    double sx, sy, heading, dx, dy;
    navdb_t *db;                        /* the map to route in */
    char   name[128];
    route_via_t via[ROUTE_MAX_VIA];     /* waypoints in order */
    int    nvia;
    int    done;                        /* result ready for the main loop */
    int    rc;
    route_t r;
    double ms;
    navdb_t *rdb;                       /* the map of the result */
} g_job;
static int      g_lab_full, g_lab_reused;
static int      g_labels_placed;
static float    g_lab_m[6] = { 1, 0, 0, 0, 1, 0 };   /* labels of an earlier frame -> this frame */
static double   g_labels_ms;
static long long g_log_windows_at;
static int      g_dirty = 1;
static int      g_rect_x = -1, g_rect_y = -1;

/* -------------------------------------------------------------------- */
/* camera helpers                                                        */

static void clamp_zoom(camera_t *c)
{
    double z = cam_zoom(c);
    if (z < ZOOM_MIN) cam_set_zoom(c, ZOOM_MIN);
    if (z > ZOOM_MAX) cam_set_zoom(c, ZOOM_MAX);
}

static void screen_to_world(const camera_t *c, double px, double py, double *wx, double *wy)
{
    cam_unproject(c, px, py, wx, wy);
}

/* zoom by factor keeping the world point under (px,py) fixed */
static void zoom_at(camera_t *c, double factor, double px, double py)
{
    double wx, wy, w2x, w2y, z;
    screen_to_world(c, px, py, &wx, &wy);
    c->mpp /= factor;
    z = cam_zoom(c);
    if (z < ZOOM_MIN || z > ZOOM_MAX) clamp_zoom(c);
    screen_to_world(c, px, py, &w2x, &w2y);
    c->cx += wx - w2x;
    c->cy += wy - w2y;
}

static int    g_saved;                     /* g_saved_* hold what the file has */
static double g_saved_lat, g_saved_lon, g_saved_z;

static void state_path(char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s/%s", g_state_dir, name);
}

/* writes <state_dir>/last_view.txt when the view differs from what the file
 * already has by min_m metres or by a zoom step: the folder is on the
 * head unit's flash, so nothing is written while the car stands still.
 * Written to a temp file first and renamed, so a power cut mid-write leaves
 * the previous file. */
static void save_view_min(double min_m)
{
    char path[320], tmp[330];
    double lat, lon, z = cam_zoom(&g_cam);
    FILE *f;
    bm_mg_to_geo(g_cam.cx, g_cam.cy, &lat, &lon);
    if (lat != lat || lon != lon || z != z) return;
    if (g_saved) {
        double dy = (lat - g_saved_lat) * 111320.0;
        double dx = (lon - g_saved_lon) * 111320.0 * cos(lat * M_PI / 180.0);
        if (sqrt(dx * dx + dy * dy) < min_m && fabs(z - g_saved_z) < 0.05) return;
    }
    mkdir(g_state_dir, 0777);                  /* in case the installer did not make it */
    state_path(path, sizeof(path), STATE_FILE);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f) {
        static int warned;
        if (!warned) navlog("view: cannot write %s - the last view will not be kept", tmp);
        warned = 1;
        return;
    }
    fprintf(f, "# SyncOSM: the view when the program was last closed (written by syncosm)\n"
               "lat = %.7f\nlon = %.7f\nzoom = %.2f\n", lat, lon, z);
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        remove(tmp);
        return;
    }
    g_saved = 1;
    g_saved_lat = lat; g_saved_lon = lon; g_saved_z = z;
}

static void save_view(void) { save_view_min(20.0); }

/* ---- favourites & recent: <state_dir>/favorites.txt and recent.txt, "lat;lon;title;sub" */
#define FAV_FILE "favorites.txt"
#define FAV_MAX  100
#define REC_FILE "recent.txt"
#define REC_MAX  25
typedef struct { double lat, lon; char title[128], sub[96]; } fav_t;
static fav_t g_fav[FAV_MAX], g_rec[REC_MAX];
static int   g_nfav, g_fav_loaded, g_nrec, g_rec_loaded;
static pthread_mutex_t g_fmx = PTHREAD_MUTEX_INITIALIZER;

static void fav_clean(char *t)                  /* no field or line breaks in a name */
{
    for (; *t; t++) if (*t == ';' || *t == '\n' || *t == '\r') *t = ' ';
}

static void list_load(const char *file, fav_t *arr, int *n, int max, int *loaded, const char *label, int *trimmed) /* g_fmx held */
{
    char path[320], line[400];
    FILE *f;
    if (trimmed) *trimmed = 0;
    if (*loaded) return;
    *loaded = 1;
    *n = 0;
    state_path(path, sizeof(path), file);
    if (!(f = fopen(path, "r"))) return;
    while (*n < max && fgets(line, sizeof(line), f)) {
        fav_t *v = &arr[*n];
        char *p = line, *q;
        if (line[0] == '#') continue;
        line[strcspn(line, "\r\n")] = '\0';
        v->lat = strtod(p, &q);
        if (q == p || *q != ';') continue;
        p = q + 1;
        v->lon = strtod(p, &q);
        if (q == p) continue;
        v->title[0] = v->sub[0] = '\0';
        if (*q == ';') {
            p = q + 1;
            q = strchr(p, ';');
            if (q) *q = '\0';
            snprintf(v->title, sizeof(v->title), "%s", p);
            if (q) snprintf(v->sub, sizeof(v->sub), "%s", q + 1);
        }
        (*n)++;
    }
    /* Detect entries beyond the limit so recent.txt can be rewritten. */
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '#' || line[0] == '\0') continue;
        if (trimmed) *trimmed = 1;
        break;
    }
    fclose(f);
    navlog("%s: %d from %s%s", label, *n, path, trimmed && *trimmed ? " (excess entries cut)" : "");
}

static void list_save(const char *file, const fav_t *arr, int n, const char *hdr, const char *label) /* g_fmx held */
{
    char path[320], tmp[330];
    FILE *f;
    int k;
    mkdir(g_state_dir, 0777);
    state_path(path, sizeof(path), file);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!(f = fopen(tmp, "w"))) { navlog("%s: cannot write %s", label, tmp); return; }
    fprintf(f, "%s\n", hdr);
    for (k = 0; k < n; k++) fprintf(f, "%.6f;%.6f;%s;%s\n", arr[k].lat, arr[k].lon, arr[k].title, arr[k].sub);
    if (fclose(f) != 0 || rename(tmp, path) != 0) { remove(tmp); navlog("%s: cannot write %s", label, path); }
}

static void fav_load(void) { list_load(FAV_FILE, g_fav, &g_nfav, FAV_MAX, &g_fav_loaded, "favourites", NULL); }
static void fav_save(void) { list_save(FAV_FILE, g_fav, g_nfav, "# SyncOSM favourites: lat;lon;title;address (written by syncosm)", "favourites"); }
static void rec_save(void) { list_save(REC_FILE, g_rec, g_nrec, "# SyncOSM recent: lat;lon;title;address (written by syncosm)", "recent"); }

static void rec_load(void)   /* g_fmx held */
{
    int trimmed = 0;
    list_load(REC_FILE, g_rec, &g_nrec, REC_MAX, &g_rec_loaded, "recent", &trimmed);
    if (trimmed) {
        rec_save();
        navlog("recent: trimmed automatically to %d entries", g_nrec);
    }
}

static void rec_add(double lat, double lon, const char *title, const char *sub)
{
    fav_t item;
    int k;
    memset(&item, 0, sizeof(item));
    item.lat = lat; item.lon = lon;
    snprintf(item.title, sizeof(item.title), "%s", title ? title : "");
    snprintf(item.sub, sizeof(item.sub), "%s", sub ? sub : "");
    fav_clean(item.title); fav_clean(item.sub);
    pthread_mutex_lock(&g_fmx);
    rec_load();
    for (k = 0; k < g_nrec; k++) {
        if (fabs(g_rec[k].lat - lat) < 0.0005 && fabs(g_rec[k].lon - lon) < 0.0005 &&
            strcmp(g_rec[k].title, item.title) == 0) {
            memmove(&g_rec[k], &g_rec[k + 1], (size_t)(g_nrec - k - 1) * sizeof(fav_t));
            g_nrec--;
            break;
        }
    }
    if (g_nrec >= REC_MAX) g_nrec = REC_MAX - 1;
    if (g_nrec > 0) memmove(&g_rec[1], &g_rec[0], (size_t)g_nrec * sizeof(fav_t));
    g_rec[0] = item;
    g_nrec++;
    rec_save();
    pthread_mutex_unlock(&g_fmx);
}

static int fav_find(double lat, double lon)     /* g_fmx held; the favourite within 20 m, -1 */
{
    int k;
    for (k = 0; k < g_nfav; k++) {
        double dy = (lat - g_fav[k].lat) * 111320.0;
        double dx = (lon - g_fav[k].lon) * 111320.0 * cos(lat * M_PI / 180.0);
        if (dx * dx + dy * dy < 400.0) return k;
    }
    return -1;
}


/* ---- voice prompts --------------------------------------------------
 * <usb>/maps/voice/voice.cfg: "key = file" lines, the files (mp3/wav) next
 * to it. syncosm decides what to say and when, and plays it itself
 * (pcmplay.c: mp3/wav decoded here, written to an audio device):
 *   1 asks the audio arbiter for AUDIO_RESRC_APPLINK_NAVI (0x33: the channel
 *     of navigation apps, heard over the radio and BT music; AudioSrv_QUEUE,
 *     command 0x10 connect / 0x20 disconnect, data { resource, 0, 0, 0, 0 })
 *   2 plays the files on /dev/snd/pcmC2D1p
 *   3 gives the resource back.
 * voice.cfg can change both: "device = /dev/snd/…", "resource = 0x33" (0: none).
 * A key without a line or a file is just not said; no voice.cfg: no voice.
 * On by default; on/off is kept in <state_dir>/voice.txt. */
#define VOICE_MAX_KEYS 80
#define VOICE_MAX_SAY  6
static struct { char key[32]; char url[208]; } g_vk[VOICE_MAX_KEYS];
static int      g_nvk, g_voice_on = 1, g_voice_volume = 100;
static char     g_voice_dev[64] = "/dev/snd/pcmC2D1p";
static unsigned g_voice_res = 0x33;       /* AUDIO_RESRC_APPLINK_NAVI */
static pthread_cond_t g_vcv = PTHREAD_COND_INITIALIZER;
static unsigned g_vplayed;                /* the last utterance played (or skipped) */
static volatile int g_vquit, g_vth_up;
static pthread_t g_vth;
/* speeding: "speeding = file" in voice.cfg; said when the speed is over the
 * limit by more than tolerance km/h, again every repeat s while it lasts (0: once) */
static int      g_spd_tol = 5, g_spd_repeat = 60, g_spd_count;
static int      g_spd_warn = 1;            /* voice.cfg speeding_on: say the warning */
static long long g_spd_said_ms;
/* the early prompt: from this speed (km/h) on, this many metres before; voice.cfg "early_60 = 1000" */
#define VOICE_MAX_EARLY 8
static int      g_early_kmh[VOICE_MAX_EARLY] = { 0, 60, 90 }, g_early_m[VOICE_MAX_EARLY] = { 400, 1000, 2000 }, g_nearly = 3, g_early_cfg;
static unsigned g_voice_seq;              /* utterances so far */
#define VOICE_Q 4                           /* the last ones, for the page to catch up */
static struct { unsigned seq; long long ms; int n; char url[VOICE_MAX_SAY][208]; } g_vq[VOICE_Q];
static pthread_mutex_t g_vmx = PTHREAD_MUTEX_INITIALIZER;
/* what was said about the route: maneuver index, stages (1 early, 2 now), route version */
static int      g_va_mv = -1, g_va_stage, g_va_ver = -1, g_va_cam = -1, g_va_then = -1;

static char *trim(char *t)
{
    char *e;
    while (*t == ' ' || *t == '\t') t++;
    e = t + strlen(t);
    while (e > t && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = '\0';
    return t;
}

static void voice_load(void)
{
    const char *roots[N_USB_MAPS + 1];
    char path[256], line[320];
    int n = 0, i, missing = 0;
    FILE *f = NULL;
    for (i = 0; i < N_USB_MAPS; i++) roots[n++] = k_usb_maps[i];
    for (i = 0; i < n && !f; i++) {
        snprintf(path, sizeof(path), "%s/voice/voice.cfg", roots[i]);
        f = fopen(path, "r");
    }
    if (!f) { navlog("voice: no voice/voice.cfg in the maps folder - no voice prompts"); return; }
    path[strlen(path) - strlen("voice.cfg")] = '\0';          /* the voice folder, with '/' */
    while (fgets(line, sizeof(line), f) && g_nvk < VOICE_MAX_KEYS) {
        char *eq, *k, *v, file[256];
        if (line[0] == '#' || !(eq = strchr(line, '='))) continue;
        *eq = '\0';
        {   /* "file   # comment" */
            char *h = strchr(eq + 1, '#');
            if (h) *h = '\0';
        }
        k = trim(line); v = trim(eq + 1);
        if (!*k || !*v) continue;
        if (!strcmp(k, "volume")) { g_voice_volume = atoi(v); continue; }
        if (!strcmp(k, "device")) { snprintf(g_voice_dev, sizeof(g_voice_dev), "%s", v); continue; }
        if (!strcmp(k, "resource")) { g_voice_res = (unsigned)strtoul(v, NULL, 0); continue; }
        if (!strcmp(k, "speeding_on")) { g_spd_warn = atoi(v) != 0; continue; }
        if (!strcmp(k, "speeding_tolerance")) { g_spd_tol = atoi(v); continue; }
        if (!strcmp(k, "speeding_repeat")) { g_spd_repeat = atoi(v); continue; }
        if (!strncmp(k, "early_", 6) && k[6] >= '0' && k[6] <= '9') {
            int kmh = atoi(k + 6), m = atoi(v), j;
            if (!g_early_cfg) { g_nearly = 0; g_early_cfg = 1; }     /* the file replaces the defaults */
            if (m <= 0 || g_nearly >= VOICE_MAX_EARLY) continue;
            for (j = g_nearly; j > 0 && g_early_kmh[j - 1] > kmh; j--) { g_early_kmh[j] = g_early_kmh[j - 1]; g_early_m[j] = g_early_m[j - 1]; }
            g_early_kmh[j] = kmh; g_early_m[j] = m;
            g_nearly++;
            continue;
        }
        snprintf(file, sizeof(file), "%s%s", path, v);
        if (access(file, R_OK) != 0 && strlen(file) > 4) {     /* right.mp3 missing: right.wav will do, and back */
            char *ext = file + strlen(file) - 4;
            if (!strcmp(ext, ".mp3")) strcpy(ext, ".wav");
            else if (!strcmp(ext, ".wav")) strcpy(ext, ".mp3");
            if (access(file, R_OK) != 0) snprintf(file, sizeof(file), "%s%s", path, v);
        }
        if (access(file, R_OK) != 0) {
            if (++missing <= 10) navlog("voice: %s = %s: no such file, not said", k, v);
            continue;
        }
        snprintf(g_vk[g_nvk].key, sizeof(g_vk[g_nvk].key), "%s", k);
        snprintf(g_vk[g_nvk].url, sizeof(g_vk[g_nvk].url), "file://%s", file);
        g_nvk++;
    }
    fclose(f);
    if (g_voice_volume < 0) g_voice_volume = 0;
    if (g_voice_volume > 100) g_voice_volume = 100;
    if (g_nearly == 0) { g_early_kmh[0] = 0; g_early_m[0] = 400; g_nearly = 1; }
    {
        char e[160] = "";
        int j;
        for (j = 0; j < g_nearly; j++) snprintf(e + strlen(e), sizeof(e) - strlen(e), " %d km/h: %d m;", g_early_kmh[j], g_early_m[j]);
        navlog("voice: %svoice.cfg: %d prompt(s), %d missing, volume %d, device %s, resource 0x%x, speeding warning %s, early prompt%s",
               path, g_nvk, missing, g_voice_volume, g_voice_dev, g_voice_res, g_spd_warn ? "on" : "off", e);
    }
}

static const char *voice_url(const char *key)
{
    int i;
    if (!key) return NULL;
    for (i = 0; i < g_nvk; i++) if (!strcmp(g_vk[i].key, key)) return g_vk[i].url;
    return NULL;
}

/* say the files of these keys in a row (NULL ends; keys without a file are skipped) */
static void voice_say(const char *k0, const char *k1, const char *k2, const char *k3, const char *k4)
{
    const char *keys[5];
    char said[200];
    int i, n = 0;
    keys[0] = k0; keys[1] = k1; keys[2] = k2; keys[3] = k3; keys[4] = k4;
    if (!g_voice_on || !g_nvk) return;
    said[0] = '\0';
    pthread_mutex_lock(&g_vmx);
    {
        int slot = (int)((g_voice_seq + 1) % VOICE_Q);
        for (i = 0; i < 5 && n < VOICE_MAX_SAY; i++) {
            const char *u = voice_url(keys[i]);
            if (!u) continue;
            snprintf(g_vq[slot].url[n++], sizeof(g_vq[slot].url[0]), "%s", u);
            if (strlen(said) + strlen(keys[i]) + 2 < sizeof(said)) { strcat(said, " "); strcat(said, keys[i]); }
        }
        if (n) { g_vq[slot].n = n; g_vq[slot].seq = ++g_voice_seq; g_vq[slot].ms = navlog_now_ms(); pthread_cond_signal(&g_vcv); }
    }
    pthread_mutex_unlock(&g_vmx);
    if (n) navlog("voice:%s", said);
}

/* fastest / shortest way: <state_dir>/route_mode.txt */
static void route_mode_load(void)
{
    char path[320], line[64];
    FILE *f;
    state_path(path, sizeof(path), "route_mode.txt");
    if (!(f = fopen(path, "r"))) return;
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, " shortest = %d", &v) == 1) g_route_shortest = v != 0;
        if (sscanf(line, " avoid_toll = %d", &v) == 1) g_route_avoid_toll = v != 0;
    }
    fclose(f);
    navlog("route: %s way, toll %s (from %s)", g_route_shortest ? "shortest" : "fastest",
           g_route_avoid_toll ? "avoided" : "allowed", path);
}

static void route_mode_save(void)
{
    char path[320];
    FILE *f;
    mkdir(g_state_dir, 0777);
    state_path(path, sizeof(path), "route_mode.txt");
    if ((f = fopen(path, "w"))) {
        fprintf(f, "# SyncOSM route (written by syncosm): shortest 0 fastest/1 shortest; avoid_toll 0/1\n");
        fprintf(f, "shortest = %d\n", g_route_shortest);
        fprintf(f, "avoid_toll = %d\n", g_route_avoid_toll);
        fclose(f);
    }
}


static void voice_state_load(void)
{
    char path[320], line[64];
    FILE *f;
    state_path(path, sizeof(path), "voice.txt");
    if (!(f = fopen(path, "r"))) return;
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, " on = %d", &v) == 1) g_voice_on = v != 0;
    }
    fclose(f);
}

static void voice_state_save(void)
{
    char path[320];
    FILE *f;
    mkdir(g_state_dir, 0777);
    state_path(path, sizeof(path), "voice.txt");
    if ((f = fopen(path, "w"))) { fprintf(f, "# SyncOSM voice prompts (written by syncosm)\non = %d\n", g_voice_on); fclose(f); }
}

/* the navigation channel from the audio arbiter: 0x10 connect, 0x20 disconnect */
static void voice_channel(unsigned cmd)
{
    unsigned msg[5];
    int rc;
    if (!g_voice_res) return;
    msg[0] = g_voice_res; msg[1] = msg[2] = msg[3] = msg[4] = 0;
    rc = gps_ns_send("AudioSrv_QUEUE", NULL, cmd, msg, sizeof(msg));
    if (rc != 0) navlog("voice: audio arbiter cmd 0x%x resource 0x%x -> rc %d", cmd, g_voice_res, rc);
}

/* thread: plays what voice_say() queued, oldest first; phrases older than 8 s are dropped */
static void *voice_player(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_vmx);
    while (!g_vquit) {
        char files[VOICE_Q * VOICE_MAX_SAY][208];
        int nf = 0, k, j;
        long long now;
        if (g_vplayed == g_voice_seq) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_cond_timedwait(&g_vcv, &g_vmx, &ts);
            continue;
        }
        now = navlog_now_ms();
        for (k = 0; k < VOICE_Q; k++) {                 /* oldest first */
            int q = (int)((g_voice_seq + 1 + (unsigned)k) % VOICE_Q);
            if (!g_vq[q].seq || g_vq[q].seq <= g_vplayed || g_vq[q].seq > g_voice_seq) continue;
            if (now - g_vq[q].ms > 8000) continue;
            for (j = 0; j < g_vq[q].n; j++) {
                const char *u = g_vq[q].url[j];
                snprintf(files[nf++], sizeof(files[0]), "%s", strncmp(u, "file://", 7) ? u : u + 7);
            }
        }
        g_vplayed = g_voice_seq;
        pthread_mutex_unlock(&g_vmx);
        if (nf && g_voice_on) {
            voice_channel(0x10);
            for (k = 0; k < nf && g_voice_on && !g_vquit; k++) {
                char err[160];
                int rc = pcm_play_file(files[k], g_voice_dev, g_voice_volume, err, sizeof(err));
                if (rc != 0 && rc != -10) navlog("voice: %s on %s: %s (rc %d)", files[k], g_voice_dev, err, rc);
            }
            voice_channel(0x20);
        }
        pthread_mutex_lock(&g_vmx);
    }
    pthread_mutex_unlock(&g_vmx);
    return NULL;
}

static void voice_start(void)
{
    if (!g_nvk || g_vth_up) return;
    g_vquit = 0;
    if (pthread_create(&g_vth, NULL, voice_player, NULL) == 0) g_vth_up = 1;
    else navlog("voice: cannot start the player thread");
}

static void voice_stop(void)
{
    if (!g_vth_up) return;
    pthread_mutex_lock(&g_vmx);
    g_vquit = 1;
    pthread_cond_broadcast(&g_vcv);
    pthread_mutex_unlock(&g_vmx);
    pcm_play_abort();
    pthread_join(g_vth, NULL);
    g_vth_up = 0;
}

/* speeding: limit = the road's (or a lower one of a camera ahead) */
static void voice_speed_tick(int limit, double kmh, long long now)
{
    if (!g_voice_on || !g_spd_warn || limit <= 0 || kmh < 0 || !voice_url("speeding")) { g_spd_count = 0; return; }
    if (kmh <= limit + g_spd_tol) {
        if (kmh <= limit) { g_spd_count = 0; g_spd_said_ms = 0; }     /* back under: a new one may come */
        return;
    }
    if (++g_spd_count < 3) return;              /* 3 positions in a row, not a jump of the GPS */
    if (g_spd_said_ms && (g_spd_repeat <= 0 || now - g_spd_said_ms < (long long)g_spd_repeat * 1000)) return;
    g_spd_said_ms = now;
    navlog("voice: speeding %.0f km/h, limit %d", kmh, limit);
    voice_say("speeding", NULL, NULL, NULL, NULL);
}

/* key for a maneuver; early: said before it ("in 500 m: <key>") */
static const char *voice_mv_key(int type, int early)
{
    static const char *k[] = { NULL, "straight", "slight_left", "left", "sharp_left", "slight_right",
                               "right", "sharp_right", "uturn", "roundabout", "keep_left", "keep_right", "arrive", "via" };
    if (type == MV_ARRIVE) return early ? "destination" : NULL;     /* "arrive" when there */
    if (type == MV_VIA) return early ? "waypoint" : NULL;           /* "via" when there */
    return type > 0 && type < (int)(sizeof(k) / sizeof(k[0])) ? k[type] : NULL;
}

static const char *voice_exit_key(const maneuver_t *m)
{
    static const char *k[] = { NULL, "exit_1", "exit_2", "exit_3", "exit_4", "exit_5", "exit_6", "exit_7", "exit_8" };
    return m->type == MV_ROUNDABOUT && m->exit_no > 0 && m->exit_no <= 8 ? k[m->exit_no] : NULL;
}

/* the next maneuver: early (by speed) and right before it; g_nmx held */
static void voice_route_tick(void)
{
    int mi, early_m;
    double d, v = g_gps.speed_kmh, near_m;
    const maneuver_t *m;
    if (!g_voice_on || !g_nvk || !g_rpos.valid || g_arrived || g_rpos.off_m > 60.0) return;
    if (g_va_ver != g_route_ver) { g_va_ver = g_route_ver; g_va_mv = -1; g_va_then = -1; }
    mi = route_next_maneuver(&g_route, g_rpos.along_m);
    if (mi < 0) return;
    if (mi != g_va_mv) { g_va_mv = mi; g_va_stage = mi == g_va_then ? 1 : 0; }   /* "then <it>" was said */
    m = &g_route.mv[mi];
    d = m->at_m - g_rpos.along_m;
    near_m = v / 3.6 * 6.0;                    /* ~6 s before it */
    if (near_m < 40) near_m = 40;
    early_m = g_early_m[0];
    {
        int j;
        for (j = 1; j < g_nearly; j++) if (v >= g_early_kmh[j]) early_m = g_early_m[j];
    }
    if (!(g_va_stage & 2) && d <= near_m) {
        const char *then = NULL, *then_mv = NULL;
        g_va_stage |= 3;
        if (mi + 1 < g_route.nmv && g_route.mv[mi + 1].at_m - m->at_m < 200.0 && m->type != MV_ARRIVE) {
            then_mv = voice_mv_key(g_route.mv[mi + 1].type, 1);
            if (then_mv && voice_url(then_mv)) { then = "then"; g_va_then = mi + 1; }
        }
        voice_say(voice_mv_key(m->type, 0), voice_exit_key(m), then, then_mv, NULL);
    } else if (!(g_va_stage & 1)) {
        /* said when the distance matches a recorded one: early_m 700 -> at
         * ~500 m "in 500 m"; no recorded distance fits: at early_m, no distance */
        static const struct { int m; const char *k; } b[] = {
            { 2000, "in_2km" }, { 1000, "in_1km" }, { 500, "in_500m" }, { 300, "in_300m" }, { 200, "in_200m" }, { 100, "in_100m" } };
        const char *in = NULL;
        double at = early_m;
        int i;
        for (i = 0; i < 6; i++) if (b[i].m <= early_m && voice_url(b[i].k)) { at = b[i].m * 1.05; break; }
        if (d > at) return;
        g_va_stage |= 1;
        if (d < near_m + 60) return;           /* too close for both: the "now" one comes soon */
        for (i = 0; i < 6; i++) if (b[i].m <= early_m && d >= b[i].m * 0.85 && voice_url(b[i].k)) { in = b[i].k; break; }
        if (m->type == MV_STRAIGHT) return;     /* "go straight" only right there */
        voice_say(in, voice_mv_key(m->type, 1), voice_exit_key(m), NULL, NULL);
    }
}





static int fav_is(double lat, double lon)
{
    int r;
    pthread_mutex_lock(&g_fmx);
    fav_load();
    r = fav_find(lat, lon) >= 0;
    pthread_mutex_unlock(&g_fmx);
    return r;
}

/* reads lat/lon/zoom from <state_dir>/last_view.txt; 1 if all three were there */
static int load_view(double *lat, double *lon, double *z)
{
    char path[320], line[160];
    int have = 0;
    FILE *f;
    state_path(path, sizeof(path), STATE_FILE);
    f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        double v;
        char k[16];
        if (sscanf(line, " %15[a-z] = %lf", k, &v) != 2) continue;
        if (!strcmp(k, "lat")) { *lat = v; have |= 1; }
        else if (!strcmp(k, "lon")) { *lon = v; have |= 2; }
        else if (!strcmp(k, "zoom")) { *z = v; have |= 4; }
    }
    fclose(f);
    return have == 7;
}

/* extent of all loaded maps, mg units; the view centre is kept inside it so
 * that the map cannot be dragged or zoomed out of sight */
static int    g_have_ext;
static double g_ext_x0, g_ext_y0, g_ext_x1, g_ext_y1;

static void calc_extent(void)
{
    int k;
    g_have_ext = 0;
    for (k = 0; k < g_nmaps; k++) {
        int32_t bb[4];
        smap_bbox(k, bb);
        if (bb[2] <= bb[0] || bb[3] <= bb[1]) continue;
        if (!g_have_ext || bb[0] < g_ext_x0) g_ext_x0 = bb[0];
        if (!g_have_ext || bb[1] < g_ext_y0) g_ext_y0 = bb[1];
        if (!g_have_ext || bb[2] > g_ext_x1) g_ext_x1 = bb[2];
        if (!g_have_ext || bb[3] > g_ext_y1) g_ext_y1 = bb[3];
        g_have_ext = 1;
    }
}

static void clamp_view(void)
{
    clamp_zoom(&g_cam);
    if (!g_have_ext) return;
    if (g_cam.cx < g_ext_x0) g_cam.cx = g_ext_x0;
    if (g_cam.cx > g_ext_x1) g_cam.cx = g_ext_x1;
    if (g_cam.cy < g_ext_y0) g_cam.cy = g_ext_y0;
    if (g_cam.cy > g_ext_y1) g_cam.cy = g_ext_y1;
}

/* the start view: lat/lon/zoom from syncosm.cfg, else the whole map */
static void home_view(void)
{
    double lat, lon;
    if (g_cfg.start_zoom > 0) {
        bm_geo_to_mg(g_cfg.start_lat, g_cfg.start_lon, &g_cam.cx, &g_cam.cy);
        cam_set_zoom(&g_cam, g_cfg.start_zoom);
        clamp_view();
        navlog("view: home from cfg %.5f %.5f z%.2f", g_cfg.start_lat, g_cfg.start_lon, cam_zoom(&g_cam));
        return;
    }
    if (g_have_ext) {
        double mx = (g_ext_x1 - g_ext_x0) / g_cam.w, my = (g_ext_y1 - g_ext_y0) / g_cam.h;
        g_cam.cx = (g_ext_x0 + g_ext_x1) * 0.5;
        g_cam.cy = (g_ext_y0 + g_ext_y1) * 0.5;
        g_cam.mpp = (mx > my ? mx : my) * 1.05;
        clamp_view();
        bm_mg_to_geo(g_cam.cx, g_cam.cy, &lat, &lon);
        navlog("view: home = map extent centre %.5f %.5f z%.2f", lat, lon, cam_zoom(&g_cam));
        return;
    }
    bm_geo_to_mg(47.0, 28.85, &g_cam.cx, &g_cam.cy);
    cam_set_zoom(&g_cam, 8);
}

static void init_camera(void)
{
    double lat = 0, lon = 0, z = 0;
    g_cam.w = 800;
    g_cam.h = 480;
    calc_extent();
    /* order: the view saved on the head unit, then lat/lon/zoom from
     * syncosm.cfg (<usb>/maps, then the installed one), then the whole map */
    if (load_view(&lat, &lon, &z)) {
        if (z < ZOOM_MIN) z = ZOOM_MIN;
        if (z > ZOOM_MAX) z = ZOOM_MAX;
        {
            double x, y;
            bm_geo_to_mg(lat, lon, &x, &y);
            /* a saved view outside the maps is a lost view: start from home */
            if (!g_have_ext || (x >= g_ext_x0 && x <= g_ext_x1 && y >= g_ext_y0 && y <= g_ext_y1)) {
                g_cam.cx = x;
                g_cam.cy = y;
                cam_set_zoom(&g_cam, z);
                navlog("view: restored from %s/%s: %.5f %.5f z%.2f", g_state_dir, STATE_FILE, lat, lon, z);
                g_saved = 1;
                g_saved_lat = lat; g_saved_lon = lon; g_saved_z = z;
                return;
            }
            navlog("view: saved view %.5f %.5f z%.2f is outside the maps - ignored", lat, lon, z);
        }
    }
    home_view();
}

/* -------------------------------------------------------------------- */
/* touch: pan with one finger, pinch with two, double tap zooms in       */

#define MAX_TOUCH 4
static struct {
    int  n;
    int  id[MAX_TOUCH];
    double x[MAX_TOUCH], y[MAX_TOUCH];
    double pinch_d;
    long long down_ms;
    double down_x, down_y;
    int moved;
    long long last_tap_ms;
    double last_tap_x, last_tap_y;
} g_touch;

static int touch_find(int id)
{
    int i;
    for (i = 0; i < g_touch.n; i++) if (g_touch.id[i] == id) return i;
    return -1;
}

static double pinch_dist(void)
{
    double dx = g_touch.x[1] - g_touch.x[0], dy = g_touch.y[1] - g_touch.y[0];
    return sqrt(dx * dx + dy * dy);
}

static void on_touch(const plat_touch_t *ev, void *arg)
{
    int i = touch_find(ev->id);
    long long now = navlog_now_ms();
    (void)arg;

    if (ev->type == TOUCH_DOWN) {
        if (i < 0 && g_touch.n < MAX_TOUCH) {
            i = g_touch.n++;
            g_touch.id[i] = ev->id;
        }
        if (i < 0) return;
        g_touch.x[i] = ev->x;
        g_touch.y[i] = ev->y;
        if (g_touch.n == 1) {
            g_touch.down_ms = now;
            g_touch.down_x = ev->x;
            g_touch.down_y = ev->y;
            g_touch.moved = 0;
        } else if (g_touch.n == 2) {
            g_touch.pinch_d = pinch_dist();
            g_touch.moved = 1;
        }
        return;
    }
    if (i < 0) return;

    if (ev->type == TOUCH_MOVE) {
        double ox = g_touch.x[i], oy = g_touch.y[i];
        if (g_touch.n == 1) {
            double dx = ev->x - ox, dy = ev->y - oy;
            if (g_follow && fabs(ev->x - g_touch.down_x) + fabs(ev->y - g_touch.down_y) > 12) g_follow = 0;
            g_cam.cx -= dx * g_cam.mpp;
            g_cam.cy += dy * g_cam.mpp;
            if (fabs(ev->x - g_touch.down_x) + fabs(ev->y - g_touch.down_y) > 12) g_touch.moved = 1;
            g_touch.x[i] = ev->x;
            g_touch.y[i] = ev->y;
            g_dirty = 1;
        } else if (g_touch.n >= 2 && i < 2) {
            double mx0 = (g_touch.x[0] + g_touch.x[1]) * 0.5, my0 = (g_touch.y[0] + g_touch.y[1]) * 0.5;
            double mx1, my1, d;
            g_touch.x[i] = ev->x;
            g_touch.y[i] = ev->y;
            mx1 = (g_touch.x[0] + g_touch.x[1]) * 0.5;
            my1 = (g_touch.y[0] + g_touch.y[1]) * 0.5;
            d = pinch_dist();
            /* pan by the midpoint movement, then zoom around the midpoint */
            g_cam.cx -= (mx1 - mx0) * g_cam.mpp;
            g_cam.cy += (my1 - my0) * g_cam.mpp;
            if (g_touch.pinch_d > 10 && d > 10) zoom_at(&g_cam, d / g_touch.pinch_d, mx1, my1);
            g_touch.pinch_d = d;
            g_dirty = 1;
        } else {
            g_touch.x[i] = ev->x;
            g_touch.y[i] = ev->y;
        }
        return;
    }

    /* TOUCH_UP */
    if (g_touch.n == 1 && !g_touch.moved && now - g_touch.down_ms < 300) {
        if (now - g_touch.last_tap_ms < 400 &&
            fabs(ev->x - g_touch.last_tap_x) + fabs(ev->y - g_touch.last_tap_y) < 40) {
            zoom_at(&g_cam, 2.0, ev->x, ev->y);
            g_dirty = 1;
            g_touch.last_tap_ms = 0;
        } else {
            g_touch.last_tap_ms = now;
            g_touch.last_tap_x = ev->x;
            g_touch.last_tap_y = ev->y;
        }
    }
    for (; i + 1 < g_touch.n; i++) {
        g_touch.id[i] = g_touch.id[i + 1];
        g_touch.x[i] = g_touch.x[i + 1];
        g_touch.y[i] = g_touch.y[i + 1];
    }
    g_touch.n--;
    if (g_touch.n == 2) g_touch.pinch_d = pinch_dist();
}

/* -------------------------------------------------------------------- */
/* HTTP API (port 8093)                                                  */

static int qparam(const char *uri, const char *key, char *out, size_t cap)
{
    const char *q = strchr(uri, '?');
    size_t kl = strlen(key);
    if (!q) return 0;
    q++;
    while (*q) {
        const char *amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        if (seg > kl && !strncmp(q, key, kl) && q[kl] == '=') {
            size_t vl = seg - kl - 1;
            if (vl >= cap) vl = cap - 1;
            memcpy(out, q + kl + 1, vl);
            out[vl] = '\0';
            return 1;
        }
        if (!amp) break;
        q = amp + 1;
    }
    return 0;
}

static int qint(const char *uri, const char *key, int *v)
{
    char b[32];
    if (!qparam(uri, key, b, sizeof(b))) return 0;
    *v = atoi(b);
    return 1;
}

static int qdbl(const char *uri, const char *key, double *v)
{
    char b[48];
    if (!qparam(uri, key, b, sizeof(b))) return 0;
    *v = atof(b);
    return 1;
}

static void json_str(char *out, size_t cap, const char *s)
{
    size_t o = 0;
    if (!cap) return;
    for (; s && *s && o + 7 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) { o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c); }
        else out[o++] = (char)c;
    }
    out[o] = '\0';
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && s[1] && s[2]) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = '\0';
}

static void *route_worker(void *arg)
{
    (void)arg;
    for (;;) {
        double sx, sy, hd, dx, dy;
        char name[128];
        route_via_t via[ROUTE_MAX_VIA];
        int nvia;
        route_t r;
        double ms = 0;
        int rc;
        navdb_t *db;
        pthread_mutex_lock(&g_rjmx);
        while (!g_job.pending && !g_job.quit) pthread_cond_wait(&g_rjcv, &g_rjmx);
        if (g_job.quit) {
            if (g_job.done) { route_free(&g_job.r); g_job.done = 0; }
            pthread_mutex_unlock(&g_rjmx);
            break;
        }
        g_job.pending = 0;
        g_job.busy = 1;
        sx = g_job.sx; sy = g_job.sy; hd = g_job.heading; dx = g_job.dx; dy = g_job.dy;
        db = g_job.db;
        snprintf(name, sizeof(name), "%s", g_job.name);
        nvia = g_job.nvia;
        memcpy(via, g_job.via, sizeof(via));
        pthread_mutex_unlock(&g_rjmx);

        rc = route_compute_via(db, sx, sy, hd, via, nvia, dx, dy, &r, &ms);
        if (rc == 0) snprintf(r.dest_name, sizeof(r.dest_name), "%s", name);

        pthread_mutex_lock(&g_rjmx);
        if (g_job.done) route_free(&g_job.r);   /* an older result nobody took */
        g_job.r = r;
        g_job.rdb = db;
        g_job.rc = rc;
        g_job.ms = ms;
        g_job.done = 1;
        g_job.busy = 0;
        pthread_mutex_unlock(&g_rjmx);
    }
    return NULL;
}

/* a road of this map within 500 m: the point is in this map */
static int db_has_road(const navdb_t *db, double x, double y)
{
    nav_snap_t sn;
    return db && navdb_nearest(db, x, y, 500.0, -1, 0, &sn) == 0;
}

/* the map for a point: the active one while it has roads there (so it does
 * not flip in the strip along a border that both maps cover), else the first
 * map with a road near the point, else the active one */
static navdb_t *db_for_point(double x, double y)
{
    navdb_t *cur = g_dba;
    int k;
    if (g_have_db != 1 || g_ndb <= 1) return cur;
    if (db_has_road(cur, x, y)) return cur;
    for (k = 0; k < g_ndb; k++) {
        int32_t bb[4];
        smap_bbox(g_db_map[k], bb);
        if (&g_dbs[k] == cur || x < bb[0] || x > bb[2] || y < bb[1] || y > bb[3]) continue;
        if (db_has_road(&g_dbs[k], x, y)) return &g_dbs[k];
    }
    return cur;
}

/* an unofficial map that overlaps an official one: the official map wins,
 * a route to it is refused like a route to another map file */
static int db_blocked_unofficial(const navdb_t *db)
{
    return db && db->unofficial && smap_overlaps_official(db->map);
}

static const char *db_name(const navdb_t *db)
{
    int k;
    for (k = 0; k < g_ndb; k++) if (&g_dbs[k] == db) return g_db_names[k];
    return "";
}

/* switch the active map to where the car / the view is */
static void db_follow(double x, double y)
{
    navdb_t *d = db_for_point(x, y);
    if (d && d != g_dba) {
        navlog("nav: now in %s - search and new routes use this map", db_name(d));
        g_dba = d;
    }
}

/* routing and search data of every map, in the background */
static void *nav_loader(void *arg)
{
    int k;
    long long t0 = navlog_now_ms();
    (void)arg;
    for (k = 0; k < g_nmaps && g_ndb < MAX_MAPS; k++) {
        if (navdb_open(&g_dbs[g_ndb], k) != 0) continue;
        snprintf(g_db_names[g_ndb], sizeof(g_db_names[0]), "%s", smap_info(k)->name);
        g_db_map[g_ndb] = k;
        g_dbs[g_ndb].unofficial = !strcmp(smap_ver_origin(k), "unofficial");
        g_ndb++;
    }
    if (!g_ndb) {
        navlog("nav: no maps - search and routing are off");
        g_have_db = -1;
        return NULL;
    }
    navdb_set_list(g_dbs, g_ndb);
    navlog("nav: portal links between maps: %d", navdb_link_portals());
    g_dba = &g_dbs[0];
    {
        if (pthread_create(&g_route_th, NULL, route_worker, NULL) == 0) g_route_th_ok = 1;
    }
    navlog("nav: %d map(s) with routing data, ready after %lld ms", g_ndb, navlog_now_ms() - t0);
    g_have_db = 1;                      /* last: the other threads look at it */
    return NULL;
}

static void route_request(navdb_t *db, double sx, double sy, double heading, double dx, double dy, const char *name,
                          const route_via_t *via, int nvia, int reroute)
{
    pthread_mutex_lock(&g_rjmx);
    if (nvia > ROUTE_MAX_VIA) nvia = ROUTE_MAX_VIA;
    g_job.nvia = via ? nvia : 0;
    if (g_job.nvia) memcpy(g_job.via, via, (size_t)g_job.nvia * sizeof(route_via_t));
    g_job.db = db;
    g_job.sx = sx; g_job.sy = sy; g_job.heading = heading;
    g_job.dx = dx; g_job.dy = dy;
    g_job.reroute = reroute;
    snprintf(g_job.name, sizeof(g_job.name), "%s", name ? name : "");
    g_job.pending = 1;
    pthread_cond_signal(&g_rjcv);
    pthread_mutex_unlock(&g_rjmx);
}

/* where the route starts from: the car if we have it, else the map centre */
static void route_origin(double *x, double *y, double *heading)
{
    gps_t gp;
    gps_snapshot(&gp, navlog_now_ms());
    if (gp.valid && !gp.stale) {
        bm_geo_to_mg(gp.lat, gp.lon, x, y);
        *heading = gp.heading;                 /* NAV keeps it while standing (gyro) */
    } else if (g_gps.valid) {
        *x = g_car_x; *y = g_car_y; *heading = -1;
    } else {
        *x = g_cam.cx; *y = g_cam.cy; *heading = -1;
    }
}

/* a route is on: compute it again with the current mode (fast/short, toll) */
static void route_reroute_active(void)
{
    pthread_mutex_lock(&g_nmx);
    if (g_route.npts >= 2 && !g_arrived) {
        double dx = g_route.dest_x, dy = g_route.dest_y, sx, sy, hd;
        char name[128];
        route_via_t via[ROUTE_MAX_VIA];
        int nvia = 0, k;
        snprintf(name, sizeof(name), "%s", g_route.dest_name);
        for (k = g_via_next; k < g_route.nvia; k++) via[nvia++] = g_route.via[k];
        pthread_mutex_unlock(&g_nmx);
        route_origin(&sx, &sy, &hd);
        route_request(g_route_db ? g_route_db : g_dba, sx, sy, g_gps.speed_kmh > 3 ? hd : -1, dx, dy, name, via, nvia, 1);
    } else pthread_mutex_unlock(&g_nmx);
}

static const char *k_mv_names[] = { "none", "straight", "slight_left", "left", "sharp_left", "slight_right",
                                    "right", "sharp_right", "uturn", "roundabout", "keep_left", "keep_right", "arrive", "via" };

static size_t nav_json(char *s, size_t cap)
{
    char e1[200], e2[200], e3[200], e4[200], e5[200], e6[140];
    size_t n;
    int busy, mvi = -1, mvi2 = -1;
    double left_m = 0, left_s = 0, mv_dist = 0;
    pthread_mutex_lock(&g_rjmx);
    busy = g_job.pending || g_job.busy;
    pthread_mutex_unlock(&g_rjmx);
    pthread_mutex_lock(&g_nmx);
    if (g_route.npts) {
        double along = g_rpos.valid ? g_rpos.along_m : 0;
        mvi = route_next_maneuver(&g_route, along);
        if (mvi >= 0) {
            mv_dist = g_route.mv[mvi].at_m - along;
            if (mvi + 1 < g_route.nmv) mvi2 = mvi + 1;
        }
        left_m = g_route.length_m - along;
        left_s = route_time_left(&g_route, along);
    }
    json_str(e1, sizeof(e1), mvi >= 0 ? g_route.mv[mvi].street : "");
    json_str(e2, sizeof(e2), g_route.npts ? g_route.dest_name : "");
    json_str(e3, sizeof(e3), g_road_name);
    json_str(e4, sizeof(e4), g_pin_title);
    json_str(e5, sizeof(e5), g_pin_sub);
    json_str(e6, sizeof(e6), mvi >= 0 ? g_route.mv[mvi].lanes : "");
    {
        double plat = 0, plon = 0, clat = 0, clon = 0;
        if (g_pin_valid) bm_mg_to_geo(g_pin_x, g_pin_y, &plat, &plon);
        if (g_gps.valid) bm_mg_to_geo(g_car_x, g_car_y, &clat, &clon);   /* drawn (snapped) car */
        n = (size_t)snprintf(s, cap,
            "\"nav\":{\"db\":%d,\"map\":\"%s\",\"routing\":%d,\"computing\":%d,\"ver\":%d,\"error\":\"%s\",\"arrived\":%d,"
            "\"mv\":\"%s\",\"mv_exit\":%d,\"mv_angle\":%.0f,\"mv_dist\":%.0f,\"mv_street\":\"%s\",\"mv2\":\"%s\",\"mv2_gap\":%.0f,"
            "\"lanes\":\"%s\",\"lanes_mask\":%u,\"left_m\":%.0f,\"left_s\":%.0f,\"dest\":\"%s\",\"off_m\":%.0f,\"vias\":%d},"
            "\"road\":{\"name\":\"%s\",\"maxspeed\":%d},\"cam\":{\"dist\":%.0f,\"maxspeed\":%d,\"n\":%u},\"orient\":\"%s\",\"tilt\":%d,\"car\":[%.6f,%.6f],"
            "\"pin\":{\"valid\":%d,\"lat\":%.6f,\"lon\":%.6f,\"title\":\"%s\",\"sub\":\"%s\",\"fav\":%d},",
            g_have_db, g_have_db == 1 ? db_name(g_dba) : "", g_route.npts > 0, busy, g_route_ver, g_nav_err, g_arrived,
            mvi >= 0 ? k_mv_names[g_route.mv[mvi].type] : "none", mvi >= 0 ? g_route.mv[mvi].exit_no : 0,
            mvi >= 0 ? g_route.mv[mvi].angle : 0.0, mv_dist, e1,
            mvi2 >= 0 ? k_mv_names[g_route.mv[mvi2].type] : "none",
            mvi2 >= 0 ? g_route.mv[mvi2].at_m - g_route.mv[mvi].at_m : 0.0,
            e6, mvi >= 0 ? g_route.mv[mvi].lanes_mask : 0u,
            left_m, left_s, e2, g_rpos.valid ? g_rpos.off_m : 0.0, g_route.npts ? g_route.nvia - g_via_next : 0,
            e3, g_road_maxspeed, g_camw_dist, g_camw_ms, g_have_db == 1 && g_dba ? g_dba->h.ncams : 0u, g_orient ? "course" : "north", g_tilt_on, clat, clon,
            g_pin_valid, plat, plon, e4, e5, g_pin_valid ? fav_is(plat, plon) : 0);
    }
    pthread_mutex_unlock(&g_nmx);
    if (n < cap) n += (size_t)snprintf(s + n, cap - n, "\"route_mode\":\"%s\",", g_route_shortest ? "short" : "fast");
    if (n < cap) n += (size_t)snprintf(s + n, cap - n, "\"avoid_toll\":%d,", g_route_avoid_toll ? 1 : 0);
    if (n < cap) n += (size_t)snprintf(s + n, cap - n, "\"cluster_mode\":%d,", cluster_mode());
    if (n < cap) n += (size_t)snprintf(s + n, cap - n, "\"cluster_state\":%d,", cluster_state());
    if (n < cap) {      /* voice: recent prompts and playback sequence for status */
        int k, j, first = 1;
        long long t = navlog_now_ms();
        pthread_mutex_lock(&g_vmx);
        n += (size_t)snprintf(s + n, cap - n, "\"voice\":{\"on\":%d,\"prompts\":%d,\"volume\":%d,\"speeding\":%d,\"tol\":%d,\"seq\":%u,\"said\":[",
                              g_voice_on, g_nvk, g_voice_volume, voice_url("speeding") != NULL ? 1 : 0, g_spd_tol, g_voice_seq);
        for (k = 0; k < VOICE_Q && n < cap; k++) {      /* oldest first */
            int q = (int)((g_voice_seq + 1 + (unsigned)k) % VOICE_Q);
            if (!g_vq[q].seq || g_vq[q].seq > g_voice_seq) continue;
            n += (size_t)snprintf(s + n, cap - n, "%s{\"seq\":%u,\"age_ms\":%lld,\"files\":[", first ? "" : ",", g_vq[q].seq, t - g_vq[q].ms);
            first = 0;
            for (j = 0; j < g_vq[q].n && n < cap; j++) {
                char u[420];
                json_str(u, sizeof(u), g_vq[q].url[j]);
                n += (size_t)snprintf(s + n, cap - n, "%s\"%s\"", j ? "," : "", u);
            }
            if (n < cap) n += (size_t)snprintf(s + n, cap - n, "]}");
        }
        if (n < cap) n += (size_t)snprintf(s + n, cap - n, "]},");
        pthread_mutex_unlock(&g_vmx);
    }
    return n < cap ? n : cap - 1;
}

static size_t status_json(char *s, size_t cap)
{
    tiles_stats_t ts;
    size_t n;
    int k;
    tiles_get_stats(&ts);
    pthread_mutex_lock(&g_cmx);
    n = (size_t)snprintf(s, cap,
        "{\"ok\":true,\"version\":\"%s\",\"visible\":%d,\"rect\":[%d,%d,%d,%d],"
        "\"lat\":%.6f,\"lon\":%.6f,\"zoom\":%.2f,"
        "\"draws\":%d,\"labels\":%d,\"labels_ms\":%.1f,"
        "\"cells_drawn\":%d,\"pending\":%d,\"cells\":%d,\"gpu_cells\":%d,\"gpu_mb\":%.1f,\"cpu_mb\":%.1f,"
        "\"queued\":%d,\"loads\":%lu,\"avg_load_ms\":%.1f,\"stencil\":%d,\"zorder\":%d,\"child\":%d,\"pipeline\":%d,\"stage\":\"%s\",\"log\":\"%s\",\"log_on\":%d,\"lang\":\"%s\",\"error\":\"%s\",\"theme\":\"%s\",\"follow\":%d,"
        "\"gps\":{\"phase\":\"%s\",\"valid\":%d,\"stale\":%d,\"lat\":%.6f,\"lon\":%.6f,\"heading\":%.1f,\"speed_kmh\":%.1f,\"fix\":%d},",
        SYNCOSM_VERSION, g_stat.visible, g_stat.x, g_stat.y, g_stat.w, g_stat.h,
        g_stat.lat, g_stat.lon, g_stat.zoom,
        g_stat.draws, g_labels_placed, g_labels_ms,
        g_stat.tiles, g_stat.pending, ts.total, ts.gpu, ts.gpu_bytes / 1048576.0, ts.cpu_bytes / 1048576.0,
        ts.queued + ts.loading, ts.loads, ts.loads ? (double)ts.load_ms_total / ts.loads : 0.0,
        plat_has_stencil(), plat_get_zorder(), plat_is_child(), plat_get_pipeline(), g_stat.stage, navlog_path(), navlog_enabled(), g_cfg.language, g_stat.error, style_theme(), g_follow,
        g_gps.phase, g_gps.valid, g_gps.stale, g_gps.lat, g_gps.lon, g_gps.heading, g_gps.speed_kmh, g_gps.fix);
    pthread_mutex_unlock(&g_cmx);
    if (n < cap) n += nav_json(s + n, cap - n);
    if (n < cap) n += (size_t)snprintf(s + n, cap - n, "\"maps\":[");
    for (k = 0; k < g_nmaps && n < cap; k++)
        n += (size_t)snprintf(s + n, cap - n, "%s\"%s\"", k ? "," : "", smap_info(k)->name);
    if (n < cap) n += (size_t)snprintf(s + n, cap - n, "]}");
    if (n >= cap) n = cap - 1;
    return n;
}

static int http_handler(void *ctx, const char *uri, http_resp_t *resp, char *scratch, size_t cap)
{
    (void)ctx;
    pthread_mutex_lock(&g_cmx);
    g_cmd.alive_ms = navlog_now_ms();       /* the page is still there */
    pthread_mutex_unlock(&g_cmx);
    if (!strncmp(uri, "/api/view", 9)) {
        int x, y, w, h;
        if (qint(uri, "x", &x) && qint(uri, "y", &y) && qint(uri, "w", &w) && qint(uri, "h", &h)) {
            pthread_mutex_lock(&g_cmx);
            g_cmd.have_rect = 1;
            g_cmd.x = x; g_cmd.y = y; g_cmd.w = w; g_cmd.h = h;
            g_cmd.hb_ms = navlog_now_ms();
            g_cmd.hide = 0;
            pthread_mutex_unlock(&g_cmx);
        } else {
            http_resp_text(resp, 400, "need x,y,w,h");
            return 0;
        }
    } else if (!strncmp(uri, "/api/hide", 9)) {
        pthread_mutex_lock(&g_cmx);
        g_cmd.hide = 1;
        g_cmd.have_rect = 0;
        g_cmd.hb_ms = 0;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/zoom", 9)) {
        int d = 0;
        qint(uri, "d", &d);
        pthread_mutex_lock(&g_cmx);
        g_cmd.zoom_steps += d;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/pan", 8)) {
        double dx = 0, dy = 0;
        qdbl(uri, "dx", &dx);
        qdbl(uri, "dy", &dy);
        pthread_mutex_lock(&g_cmx);
        g_cmd.pan_dx += dx;
        g_cmd.pan_dy += dy;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/center", 11)) {
        double lat, lon, z = -1;
        if (!qdbl(uri, "lat", &lat) || !qdbl(uri, "lon", &lon)) {
            http_resp_text(resp, 400, "need lat,lon");
            return 0;
        }
        qdbl(uri, "zoom", &z);
        pthread_mutex_lock(&g_cmx);
        g_cmd.have_center = 1;
        g_cmd.lat = lat; g_cmd.lon = lon; g_cmd.zoom = z;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/home", 9)) {
        pthread_mutex_lock(&g_cmx);
        g_cmd.home = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/layer", 10)) {
        int z;
        if (!qint(uri, "z", &z)) {
            http_resp_text(resp, 400, "need z");
            return 0;
        }
        pthread_mutex_lock(&g_cmx);
        g_cmd.have_zorder = 1;
        g_cmd.zorder = z;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/pipeline", 13)) {
        int p;
        if (!qint(uri, "p", &p)) {
            http_resp_text(resp, 400, "need p");
            return 0;
        }
        pthread_mutex_lock(&g_cmx);
        g_cmd.have_pipeline = 1;
        g_cmd.pipeline = p;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/theme", 10)) {
        char n[32];
        if (!qparam(uri, "name", n, sizeof(n))) {
            http_resp_text(resp, 400, "need name");
            return 0;
        }
        pthread_mutex_lock(&g_cmx);
        snprintf(g_cmd.theme, sizeof(g_cmd.theme), "%s", n);
        g_cmd.have_theme = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/language", 13)) {
        char code[16];
        size_t i;
        int ok;
        if (!qparam(uri, "code", code, sizeof(code))) {
            http_resp_text(resp, 400, "language code required");
            return 0;
        }
        ok = code[0] != 0;
        for (i = 0; code[i]; i++)
            if (!((code[i] >= 'a' && code[i] <= 'z') || (code[i] >= 'A' && code[i] <= 'Z') ||
                  code[i] == '_' || code[i] == '-')) ok = 0;
        if (!ok) {
            http_resp_text(resp, 400, "language must be letters, _ or -");
            return 0;
        }
        pthread_mutex_lock(&g_cmx);
        snprintf(g_cmd.language, sizeof(g_cmd.language), "%s", code);
        g_cmd.have_language = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/log", 8)) {
        int on = -1;
        qint(uri, "on", &on);
        if (on < 0) on = !navlog_enabled();
        g_cfg.log = on != 0;
        navlog_set_enabled(g_cfg.log);
    } else if (!strncmp(uri, "/api/follow", 11)) {
        int on = 1;
        qint(uri, "on", &on);
        pthread_mutex_lock(&g_cmx);
        g_cmd.follow = on ? 1 : 0;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/windows", 12)) {
        pthread_mutex_lock(&g_cmx);
        g_cmd.list_windows = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/quit", 9)) {
        pthread_mutex_lock(&g_cmx);
        g_cmd.quit = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/about", 10)) {
        int a, b, nwarn = 0;
        size_t n = 0;
        n += (size_t)snprintf(scratch + n, cap - n, "{\"ok\":true,\"version\":\"%s\",\"credit\":\"%s\",\"maps\":[", SYNCOSM_VERSION, SYNCOSM_CREDIT);
        for (a = 0; a < g_nmaps && n + 400 < cap; a++) {
            const sm_info_t *inf = smap_info(a);
            const char *orig = smap_ver_origin(a), *vname = smap_ver_name(a);
            char nm[128], ds[160], on[32], cr[48];
            json_str(nm, sizeof(nm), inf ? inf->name : "");
            json_str(ds, sizeof(ds), vname && *vname ? vname : (inf ? inf->name : ""));
            json_str(on, sizeof(on), orig && *orig ? orig : "unknown");
            json_str(cr, sizeof(cr), smap_ver_created(a));
            n += (size_t)snprintf(scratch + n, cap - n, "%s{\"name\":\"%s\",\"origin\":\"%s\",\"origin_name\":\"%s\",\"created\":\"%s\",\"preferred\":%d}",
                                  a ? "," : "", nm, on, ds, cr, orig && !strcmp(orig, "official") ? 1 : 0);
        }
        n += (size_t)snprintf(scratch + n, cap - n, "],\"warnings\":[");
        for (a = 0; a < g_nmaps && n + 400 < cap; a++) {
            const char *oa = smap_ver_origin(a);
            int32_t ba[4];
            if (!oa || strcmp(oa, "unofficial")) continue;
            smap_bbox(a, ba);
            for (b = 0; b < g_nmaps; b++) {
                const char *ob = smap_ver_origin(b);
                int32_t bb[4];
                double ox, oy, sa, si;
                char msg[300], esc[600];
                const char *an, *bn;
                if (a == b || !ob || strcmp(ob, "official")) continue;
                smap_bbox(b, bb);
                ox = (double)((ba[2] < bb[2] ? ba[2] : bb[2]) - (ba[0] > bb[0] ? ba[0] : bb[0]));
                oy = (double)((ba[3] < bb[3] ? ba[3] : bb[3]) - (ba[1] > bb[1] ? ba[1] : bb[1]));
                if (ox <= 0 || oy <= 0) continue;
                sa = (double)(ba[2] - ba[0]) * (double)(ba[3] - ba[1]);
                si = ox * oy;
                if (sa > 0 && si < sa * 0.05) continue;
                an = smap_ver_name(a)[0] ? smap_ver_name(a) : smap_info(a)->name;
                bn = smap_ver_name(b)[0] ? smap_ver_name(b) : smap_info(b)->name;
                snprintf(msg, sizeof(msg), "Unofficial map \"%s\" (%s) overlaps official map \"%s\" (%s): the official map is used first",
                         an, smap_info(a)->name, bn, smap_info(b)->name);
                json_str(esc, sizeof(esc), msg);
                n += (size_t)snprintf(scratch + n, cap - n, "%s\"%s\"", nwarn++ ? "," : "", esc);
            }
        }
        if (n < cap) n += (size_t)snprintf(scratch + n, cap - n, "]}");
        http_resp_json(resp, 200, n < cap ? n : cap - 1);
        return 0;
    } else if (!strncmp(uri, "/api/search", 11)) {
        char q[256];
        nav_hit_t hits[20];
        int nh = 0, k;
        size_t n = 0;
        double rx, ry, hd;
        q[0] = '\0';
        qparam(uri, "q", q, sizeof(q));
        url_decode(q);
        route_origin(&rx, &ry, &hd);
        if (g_have_db == 1 && q[0] == '@') {    /* "@poi_fuel": the nearest of a category */
            int c, m;
            for (c = SC_POI_FUEL; c <= SC_POI_CARWASH; c++) if (!strcmp(q + 1, k_sm_classes[c].name)) break;
            if (c <= SC_POI_CARWASH) {
                /* every map: the nearest ones of all of them */
                for (m = 0; m < g_ndb; m++) {
                    nav_hit_t mh[20];
                    int mn = navdb_poi_search(&g_dbs[m], c, NULL, rx, ry, 1e9, mh, 20), j;
                    for (j = 0; j < mn; j++) {
                        int pos;
                        if (nh == 20 && mh[j].dist_m >= hits[19].dist_m) continue;
                        pos = nh < 20 ? nh++ : 19;
                        while (pos > 0 && hits[pos - 1].dist_m > mh[j].dist_m) { hits[pos] = hits[pos - 1]; pos--; }
                        hits[pos] = mh[j];
                    }
                }
            }
        } else if (g_have_db == 1 && q[0]) nh = navdb_search_all(q, rx, ry, hits, 20);
        n += (size_t)snprintf(scratch + n, cap - n, "{\"ok\":true,\"db\":%d,\"results\":[", g_have_db);
        for (k = 0; k < nh && n + 600 < cap; k++) {
            char t[200], sb[140];
            double lat, lon;
            json_str(t, sizeof(t), hits[k].title);
            json_str(sb, sizeof(sb), hits[k].sub);
            bm_mg_to_geo(hits[k].x, hits[k].y, &lat, &lon);
            n += (size_t)snprintf(scratch + n, cap - n, "%s{\"kind\":%d,\"cls\":\"%s\",\"title\":\"%s\",\"sub\":\"%s\",\"lat\":%.6f,\"lon\":%.6f,\"dist_m\":%.0f}",
                                  k ? "," : "", hits[k].kind,
                                  hits[k].kind == 3 && hits[k].cls > 0 && hits[k].cls < SC_COUNT ? k_sm_classes[hits[k].cls].name : "",
                                  t, sb, lat, lon, hits[k].dist_m);
        }
        n += (size_t)snprintf(scratch + n, cap - n, "]}");
        http_resp_json(resp, 200, n < cap ? n : cap - 1);
        return 0;
    } else if (!strncmp(uri, "/api/tap", 8)) {
        int x, y;
        if (qint(uri, "x", &x) && qint(uri, "y", &y)) {
            double wx, wy;
            char t[128], sb[96];
            camera_t c = g_cam;                 /* copy: the main loop owns it */
            cam_unproject(&c, x, y, &wx, &wy);
            t[0] = sb[0] = '\0';
            if (g_have_db == 1) navdb_describe(db_for_point(wx, wy), wx, wy, t, sizeof(t), sb, sizeof(sb));
            /* no address: the title stays empty, the page shows "point on the map" in its language */
            pthread_mutex_lock(&g_nmx);
            g_pin_valid = 1;
            g_nav_err[0] = '\0';
            g_pin_x = wx; g_pin_y = wy;
            snprintf(g_pin_title, sizeof(g_pin_title), "%s", t);
            snprintf(g_pin_sub, sizeof(g_pin_sub), "%s", sb);
            pthread_mutex_unlock(&g_nmx);
            pthread_mutex_lock(&g_cmx);
            g_cmd.redraw = 1;
            pthread_mutex_unlock(&g_cmx);
        }
    } else if (!strncmp(uri, "/api/pin_clear", 14)) {
        pthread_mutex_lock(&g_nmx);
        g_pin_valid = 0;
        g_nav_err[0] = '\0';
        pthread_mutex_unlock(&g_nmx);
        pthread_mutex_lock(&g_cmx);
        g_cmd.redraw = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/pin", 8)) {
        double lat, lon;
        if (qdbl(uri, "lat", &lat) && qdbl(uri, "lon", &lon)) {
            char t[200], sb[120];
            int rec = 0;
            t[0] = sb[0] = '\0';
            qparam(uri, "title", t, sizeof(t)); url_decode(t);
            qparam(uri, "sub", sb, sizeof(sb)); url_decode(sb);
            if (qint(uri, "recent", &rec) && rec) rec_add(lat, lon, t, sb);
            pthread_mutex_lock(&g_nmx);
            g_pin_valid = 1;
            g_nav_err[0] = '\0';
            bm_geo_to_mg(lat, lon, &g_pin_x, &g_pin_y);
            snprintf(g_pin_title, sizeof(g_pin_title), "%s", t);
            snprintf(g_pin_sub, sizeof(g_pin_sub), "%s", sb);
            pthread_mutex_unlock(&g_nmx);
            pthread_mutex_lock(&g_cmx);
            g_cmd.have_center = 1;
            g_cmd.lat = lat; g_cmd.lon = lon; g_cmd.zoom = 17;
            g_cmd.follow = 0;
            pthread_mutex_unlock(&g_cmx);
        }
    } else if (!strncmp(uri, "/api/route_via", 14) && (g_resume.pending = 0, 1)) {
        /* the pin as a waypoint of the active route, before the destination
         * (after the waypoints already there); without a route: a plain route */
        route_via_t via[ROUTE_MAX_VIA];
        int nvia = 0, ok = 0, k;
        double dx = 0, dy = 0, sx, sy, hd;
        char name[128];
        navdb_t *db = NULL;
        name[0] = '\0';
        pthread_mutex_lock(&g_nmx);
        if (g_pin_valid && g_route.npts >= 2) {
            for (k = g_via_next; k < g_route.nvia && nvia < ROUTE_MAX_VIA - 1; k++) via[nvia++] = g_route.via[k];
            memset(&via[nvia], 0, sizeof(via[nvia]));
            via[nvia].x = g_pin_x; via[nvia].y = g_pin_y;
            snprintf(via[nvia].name, sizeof(via[nvia].name), "%.*s", (int)sizeof(via[nvia].name) - 1, g_pin_title);
            nvia++;
            dx = g_route.dest_x; dy = g_route.dest_y;
            snprintf(name, sizeof(name), "%s", g_route.dest_name);
            db = g_route_db;
            ok = 1;
        }
        pthread_mutex_unlock(&g_nmx);
        if (!ok) {
            uri = "/api/route_to";              /* nothing to stop on the way to: go there */
            goto route_to;
        }
        if (g_have_db == 1) {
            route_origin(&sx, &sy, &hd);
            if (nvia > 1) {
                /* put the new stop where it lengthens the trip least
                 * (straight lines: start, the stops in order, destination) */
                route_via_t nv = via[nvia - 1];
                double best = 1e30;
                int bi = nvia - 1, i;
                for (i = 0; i < nvia; i++) {          /* insert before stop i (i = nvia - 1: before the destination) */
                    double ax = i == 0 ? sx : via[i - 1].x, ay = i == 0 ? sy : via[i - 1].y;
                    double bx = i < nvia - 1 ? via[i].x : dx, by = i < nvia - 1 ? via[i].y : dy;
                    double c = hypot(nv.x - ax, nv.y - ay) + hypot(bx - nv.x, by - nv.y) - hypot(bx - ax, by - ay);
                    if (c < best) { best = c; bi = i; }
                }
                for (i = nvia - 1; i > bi; i--) via[i] = via[i - 1];
                via[bi] = nv;
            }
            if (!db) db = db_for_point(sx, sy);
            if (db_blocked_unofficial(db) || db_blocked_unofficial(db_for_point(g_pin_x, g_pin_y))) {
                navlog("route: waypoint %s is on an unofficial overlapping map - refused", g_pin_title);
                pthread_mutex_lock(&g_nmx);
                snprintf(g_nav_err, sizeof(g_nav_err), "destination in another map");
                pthread_mutex_unlock(&g_nmx);
            } else {
                navlog("route: waypoint %s added, %d in all, destination %s", g_pin_title, nvia, name);
                route_request(db, sx, sy, hd, dx, dy, name, via, nvia, 0);
                pthread_mutex_lock(&g_nmx);
                g_nav_err[0] = '\0';
                pthread_mutex_unlock(&g_nmx);
            }
        }
    } else if (!strncmp(uri, "/api/route_to", 13) && (uri[13] == '\0' || uri[13] == '?' || uri[13] == '&') && (g_resume.pending = 0, 1)) {
    route_to:;
        double lat, lon, dx, dy, sx, sy, hd;
        char name[200], sub[96];
        int ok = 0;
        name[0] = '\0';
        sub[0] = '\0';
        if (qdbl(uri, "lat", &lat) && qdbl(uri, "lon", &lon)) {
            bm_geo_to_mg(lat, lon, &dx, &dy);
            qparam(uri, "name", name, sizeof(name)); url_decode(name);
            qparam(uri, "sub", sub, sizeof(sub)); url_decode(sub);
            ok = 1;
        } else {
            pthread_mutex_lock(&g_nmx);
            if (g_pin_valid) {
                dx = g_pin_x; dy = g_pin_y;
                snprintf(name, sizeof(name), "%s", g_pin_title);
                snprintf(sub, sizeof(sub), "%s", g_pin_sub);
                ok = 1;
            }
            pthread_mutex_unlock(&g_nmx);
        }
        if (ok && g_have_db == 1) {
            navdb_t *db;
            route_origin(&sx, &sy, &hd);
            db = db_for_point(sx, sy);
            if (db_blocked_unofficial(db) || db_blocked_unofficial(db_for_point(dx, dy))) {
                navlog("route: %s is on an unofficial overlapping map - refused", name);
                pthread_mutex_lock(&g_nmx);
                snprintf(g_nav_err, sizeof(g_nav_err), "destination in another map");
                pthread_mutex_unlock(&g_nmx);
            } else {
                navlog("route: request to %s (map %s)", name, db_name(db));
                route_request(db, sx, sy, hd, dx, dy, name, NULL, 0, 0);
                /* Recent = a place a route was built to (searched or tapped
                 * on the map), not a result that was merely picked and
                 * centred. rec_add dedups and moves it to the front. */
                {
                    double rlat, rlon;
                    bm_mg_to_geo(dx, dy, &rlat, &rlon);
                    rec_add(rlat, rlon, name, sub);
                }
                pthread_mutex_lock(&g_nmx);
                g_nav_err[0] = '\0';
                pthread_mutex_unlock(&g_nmx);
            }
        } else if (g_have_db != 1) {
            pthread_mutex_lock(&g_nmx);
            snprintf(g_nav_err, sizeof(g_nav_err), "%s", g_have_db == 0 ? "nav data loading" : "no nav data");
            pthread_mutex_unlock(&g_nmx);
        }
    } else if (!strncmp(uri, "/api/route_cancel", 17)) {
        pthread_mutex_lock(&g_cmx);
        g_cmd.route_cancel = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/route_mode", 15)) {   /* ?m=fast / short, none: toggle; a route on: again */
        char m[16] = "";
        qparam(uri, "m", m, sizeof(m));
        g_route_shortest = !strcmp(m, "short") ? 1 : !strcmp(m, "fast") ? 0 : !g_route_shortest;
        route_mode_save();
        navlog("route: %s way", g_route_shortest ? "shortest" : "fastest");
        route_reroute_active();
    } else if (!strncmp(uri, "/api/route_toll", 15)) {   /* ?avoid=0/1, none: toggle; a route on: again */
        int av = -1;
        qint(uri, "avoid", &av);
        g_route_avoid_toll = av < 0 ? !g_route_avoid_toll : av != 0;
        route_mode_save();
        navlog("route: toll roads %s", g_route_avoid_toll ? "avoided" : "allowed");
        route_reroute_active();
    } else if (!strncmp(uri, "/api/cluster", 12) && (uri[12] == '\0' || uri[12] == '?')) {
        int m = -1;
        if (qint(uri, "mode", &m) && m >= CLUSTER_OFF && m <= CLUSTER_GAL) {
            cluster_set_mode(m);
            navlog("cluster: mode %d", m);
        }
    } else if (!strncmp(uri, "/api/voice", 10)) {    /* ?on=1 / 0, none: toggle */
        int on = -1;
        qint(uri, "on", &on);
        {
            g_voice_on = on < 0 ? !g_voice_on : on != 0;
            if (!g_voice_on) pcm_play_abort();          /* stop the phrase now */
            voice_state_save();
            navlog("voice: %s", g_voice_on ? "on" : "off");
        }
    } else if (!strncmp(uri, "/api/speeding", 13)) {  /* ?on=1/0, ?tol=N, none: toggle on */
        int on = -1, tol = -1;
        if (qint(uri, "on", &on)) {
            g_spd_warn = on != 0;
            if (!g_spd_warn) g_spd_count = 0;
            navlog("speeding warning: %s", g_spd_warn ? "on" : "off");
        } else if (!strstr(uri, "tol=")) {
            g_spd_warn = !g_spd_warn;
            if (!g_spd_warn) g_spd_count = 0;
            navlog("speeding warning: %s", g_spd_warn ? "on" : "off");
        }
        if (qint(uri, "tol", &tol)) {
            if (tol < 0) tol = 0;
            if (tol > 50) tol = 50;
            g_spd_tol = tol;
            g_spd_count = 0;
            navlog("speeding tolerance: %d km/h", g_spd_tol);
        }
    } else if (!strncmp(uri, "/api/fav_toggle", 15)) {   /* the pin: into the favourites or out */
        double plat = 0, plon = 0;
        int valid, k;
        char t[128], sb[96];
        pthread_mutex_lock(&g_nmx);
        valid = g_pin_valid;
        if (valid) bm_mg_to_geo(g_pin_x, g_pin_y, &plat, &plon);
        snprintf(t, sizeof(t), "%s", g_pin_title);
        snprintf(sb, sizeof(sb), "%s", g_pin_sub);
        pthread_mutex_unlock(&g_nmx);
        if (valid) {
            pthread_mutex_lock(&g_fmx);
            fav_load();
            if ((k = fav_find(plat, plon)) >= 0) {
                memmove(&g_fav[k], &g_fav[k + 1], (size_t)(g_nfav - k - 1) * sizeof(fav_t));
                g_nfav--;
                navlog("favourites: removed %s", t);
            } else if (g_nfav < FAV_MAX) {
                fav_t *v = &g_fav[g_nfav++];
                v->lat = plat; v->lon = plon;
                snprintf(v->title, sizeof(v->title), "%s", t); fav_clean(v->title);
                snprintf(v->sub, sizeof(v->sub), "%s", sb); fav_clean(v->sub);
                navlog("favourites: added %s (%.6f %.6f)", t, plat, plon);
            }
            fav_save();
            pthread_mutex_unlock(&g_fmx);
        }
    } else if (!strncmp(uri, "/api/fav_list", 13) || !strncmp(uri, "/api/fav_del", 12) ||
               !strncmp(uri, "/api/rec_list", 13) || !strncmp(uri, "/api/rec_del", 12)) {
        size_t n = 0;
        int is_rec = !strncmp(uri, "/api/rec_", 9);
        int is_del = !strncmp(uri, "/api/fav_del", 12) || !strncmp(uri, "/api/rec_del", 12);
        fav_t *arr = is_rec ? g_rec : g_fav;
        int *narr = is_rec ? &g_nrec : &g_nfav;
        int k, del = -1;
        double rx, ry, hd, rlat, rlon;
        route_origin(&rx, &ry, &hd);
        bm_mg_to_geo(rx, ry, &rlat, &rlon);
        pthread_mutex_lock(&g_fmx);
        if (is_rec) rec_load(); else fav_load();
        if (is_del && qint(uri, "i", &del) && del >= 0 && del < *narr) {
            navlog("%s: removed %s", is_rec ? "recent" : "favourites", arr[del].title);
            memmove(&arr[del], &arr[del + 1], (size_t)(*narr - del - 1) * sizeof(fav_t));
            (*narr)--;
            if (is_rec) rec_save(); else fav_save();
        }
        n += (size_t)snprintf(scratch + n, cap - n, "{\"ok\":true,\"items\":[");
        for (k = 0; k < *narr && n + 600 < cap; k++) {
            char t[260], sb[200];
            double dy = (arr[k].lat - rlat) * 111320.0, dx = (arr[k].lon - rlon) * 111320.0 * cos(rlat * M_PI / 180.0);
            json_str(t, sizeof(t), arr[k].title);
            json_str(sb, sizeof(sb), arr[k].sub);
            n += (size_t)snprintf(scratch + n, cap - n, "%s{\"i\":%d,\"title\":\"%s\",\"sub\":\"%s\",\"lat\":%.6f,\"lon\":%.6f,\"dist_m\":%.0f}",
                                  k ? "," : "", k, t, sb, arr[k].lat, arr[k].lon, sqrt(dx * dx + dy * dy));
        }
        pthread_mutex_unlock(&g_fmx);
        n += (size_t)snprintf(scratch + n, cap - n, "]}");
        http_resp_json(resp, 200, n < cap ? n : cap - 1);
        return 0;
    } else if (!strncmp(uri, "/api/tilt", 9)) {
        char m[16];
        m[0] = '\0';
        qparam(uri, "on", m, sizeof(m));
        pthread_mutex_lock(&g_cmx);
        g_cmd.orient = !strcmp(m, "1") ? 11 : !strcmp(m, "0") ? 10 : 12;   /* 12: toggle */
        g_cmd.have_orient = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (!strncmp(uri, "/api/orient", 11)) {
        char m[16];
        m[0] = '\0';
        qparam(uri, "mode", m, sizeof(m));
        pthread_mutex_lock(&g_cmx);
        g_cmd.orient = !strcmp(m, "north") ? 0 : !strcmp(m, "course") ? 1 : 2;   /* 2: toggle */
        g_cmd.have_orient = 1;
        pthread_mutex_unlock(&g_cmx);
    } else if (strncmp(uri, "/api/status", 11) != 0 && strncmp(uri, "/api/alive", 10) != 0) {
        http_resp_text(resp, 404, "unknown endpoint");
        return 0;
    }
    http_resp_json(resp, 200, status_json(scratch, cap));
    return 0;
}

static int g_listen_fd = -1;
static pthread_t g_http_thread;
static int g_http_thread_ok;

static void *http_thread(void *arg)
{
    (void)arg;
    http_serve_forever(g_listen_fd, http_handler, NULL);
    navlog("http: server loop ended");
    return NULL;
}

/* -------------------------------------------------------------------- */
/* frame                                                                 */

/* a new GPS fix (raw, not smoothed): progress, off-route, arrival, road */
static double ang_diff(double a, double b)
{
    double d = fmod(fabs(a - b), 360.0);
    return d > 180.0 ? 360.0 - d : d;
}

static void nav_on_fix(double fx, double fy, long long now, double *sx, double *sy, double *sh)
{
    nav_snap_t sn;
    int snapped = 0;
    if (g_have_db == 1) {
        double hd = g_gps.heading;
        char nm[96];
        int ms = 0;
        navdb_t *db;
        db_follow(fx, fy);                      /* the map we are in */
        db = g_dba;
        nm[0] = '\0';
        if (navdb_nearest(db, fx, fy, 30.0, hd, 0, &sn) == 0) {
            snprintf(nm, sizeof(nm), "%s", sn.name);
            ms = sn.maxspeed;
            /* map matching without a route: onto the road if it runs our way */
            if (sn.dist_m <= g_cfg.snap_m) {
                double d = ang_diff(sn.dir_deg, hd), rd = sn.dir_deg;
                if (d > 90.0) { d = 180.0 - d; rd = fmod(sn.dir_deg + 180.0, 360.0); }
                if (d <= 40.0 || g_gps.speed_kmh < 5) {
                    *sx = sn.px; *sy = sn.py;
                    if (g_gps.speed_kmh >= 5) *sh = rd;
                    snapped = 1;
                }
            }
        }
        pthread_mutex_lock(&g_nmx);
        snprintf(g_road_name, sizeof(g_road_name), "%s", nm);
        g_road_maxspeed = ms;
        pthread_mutex_unlock(&g_nmx);
        {
            int lim = ms;
            if (g_camw_ms > 0 && g_camw_dist >= 0 && g_camw_dist < 300 && (lim <= 0 || g_camw_ms < lim)) lim = g_camw_ms;
            voice_speed_tick(lim, g_gps.speed_kmh, now);
        }
    }
    pthread_mutex_lock(&g_nmx);
    if (g_route.npts >= 2) {
        route_pos_t rp;
        int reroute = 0;
        route_locate(&g_route, fx, fy, g_rpos.valid ? g_rpos.piece : -1, &rp);
        if (rp.valid && rp.off_m > 60.0 && g_rpos.valid) {
            route_pos_t full;                   /* maybe we jumped ahead: look everywhere */
            route_locate(&g_route, fx, fy, -1, &full);
            if (full.valid && full.off_m < rp.off_m) rp = full;
        }
        if (rp.valid) g_rpos = rp;
        /* on the route: the car is drawn on it */
        if (rp.valid && rp.off_m <= g_cfg.snap_m && (g_gps.speed_kmh < 5 || ang_diff(rp.dir_deg, g_gps.heading) <= 50.0)) {
            *sx = rp.px; *sy = rp.py;
            if (g_gps.speed_kmh >= 5) *sh = rp.dir_deg;
            snapped = 1;
        }
        g_off_count = rp.valid && rp.off_m > g_cfg.off_route_m ? g_off_count + 1 : 0;
        if (rp.valid && g_gps.speed_kmh > 10) {
            double d = fabs(fmod(g_gps.heading - rp.dir_deg + 540.0, 360.0) - 180.0);
            g_wrong_count = d > 150 && rp.off_m < g_cfg.snap_m ? g_wrong_count + 1 : 0;
        } else {
            g_wrong_count = 0;
        }
        while (rp.valid && g_via_next < g_route.nvia && rp.off_m < 50.0 &&
               rp.along_m >= g_route.via[g_via_next].at_m - 25.0) {
            navlog("route: waypoint %d (%s) reached", g_via_next + 1, g_route.via[g_via_next].name);
            voice_say("via", NULL, NULL, NULL, NULL);
            g_via_next++;
            g_route_file_dirty = 1;
        }
        if (!g_arrived && rp.valid && g_route.length_m - rp.along_m < 25.0 && rp.off_m < 50.0) {
            g_arrived = 1;
            g_arrived_ms = now;
            navlog("route: arrived at %s", g_route.dest_name);
            voice_say("arrive", NULL, NULL, NULL, NULL);
            g_route_file_dirty = 1;             /* a finished route is not driven again */
        }
        voice_route_tick();
        if (!g_arrived && (g_off_count >= 2 || g_wrong_count >= 3) && now - g_last_reroute_ms > 6000) {
            reroute = 1;
            g_last_reroute_ms = now;
            navlog("route: %s (%.0f m from the route) - rerouting",
                   g_off_count >= 2 ? "left the route" : "driving the wrong way", rp.off_m);
            g_off_count = g_wrong_count = 0;
        }
        if (reroute) {
            double dx = g_route.dest_x, dy = g_route.dest_y;
            char name[128];
            route_via_t via[ROUTE_MAX_VIA];
            int nvia = 0, k;
            snprintf(name, sizeof(name), "%s", g_route.dest_name);
            for (k = g_via_next; k < g_route.nvia; k++) via[nvia++] = g_route.via[k];   /* still to visit */
            pthread_mutex_unlock(&g_nmx);
            route_request(g_route_db ? g_route_db : g_dba, fx, fy, g_gps.speed_kmh > 3 ? g_gps.heading : -1, dx, dy, name,
                          via, nvia, 1);
            return;
        }
    }
    pthread_mutex_unlock(&g_nmx);
    (void)snapped;
}

static void route_cams_build(const route_t *r);

/* ---- the route survives a restart: <state_dir>/route.txt
 *   dest = <lat> <lon> <name>
 *   via = <lat> <lon> <name>      (the waypoints still ahead, in order)
 * Written only when it changes (new route, waypoint passed); removed when
 * the route is cancelled or finished. */
#define ROUTE_FILE "route.txt"

static void route_file_update(void)
{
    static char last[2048];
    static int have_last;
    char buf[2048], path[320], tmp[330];
    size_t n = 0;
    int k;
    double lat, lon;
    FILE *f;
    buf[0] = '\0';
    pthread_mutex_lock(&g_nmx);
    if (g_route.npts >= 2 && !g_arrived) {
        bm_mg_to_geo(g_route.dest_x, g_route.dest_y, &lat, &lon);
        n += (size_t)snprintf(buf + n, sizeof(buf) - n,
                              "# SyncOSM: the route being driven (written by syncosm)\ndest = %.7f %.7f %s\n",
                              lat, lon, g_route.dest_name);
        for (k = g_via_next; k < g_route.nvia && n < sizeof(buf); k++) {
            bm_mg_to_geo(g_route.via[k].x, g_route.via[k].y, &lat, &lon);
            n += (size_t)snprintf(buf + n, sizeof(buf) - n, "via = %.7f %.7f %s\n", lat, lon, g_route.via[k].name);
        }
    }
    pthread_mutex_unlock(&g_nmx);
    if (have_last && !strcmp(buf, last)) return;          /* nothing new: no flash write */
    snprintf(last, sizeof(last), "%s", buf);
    have_last = 1;
    state_path(path, sizeof(path), ROUTE_FILE);
    if (!buf[0]) {
        if (remove(path) == 0) navlog("route: %s removed", path);
        return;
    }
    mkdir(g_state_dir, 0777);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f) { navlog("route: cannot write %s", tmp); return; }
    fputs(buf, f);
    if (fclose(f) != 0 || rename(tmp, path) != 0) { remove(tmp); navlog("route: cannot write %s", path); }
}

static void route_file_load(void)
{
    char path[320], line[300];
    FILE *f;
    memset(&g_resume, 0, sizeof(g_resume));
    state_path(path, sizeof(path), ROUTE_FILE);
    f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        double lat, lon;
        int off = 0;
        char *nm, *e;
        int is_dest = !strncmp(line, "dest", 4), is_via = !strncmp(line, "via", 3);
        if (!is_dest && !is_via) continue;
        nm = strchr(line, '=');
        if (!nm || sscanf(nm + 1, " %lf %lf %n", &lat, &lon, &off) < 2 || off <= 0) continue;
        nm += 1 + off;
        e = nm + strlen(nm);
        while (e > nm && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = '\0';
        if (is_dest) {
            bm_geo_to_mg(lat, lon, &g_resume.dx, &g_resume.dy);
            snprintf(g_resume.name, sizeof(g_resume.name), "%s", nm);
            g_resume.pending = 1;
        } else if (g_resume.nvia < ROUTE_MAX_VIA) {
            route_via_t *v = &g_resume.via[g_resume.nvia++];
            memset(v, 0, sizeof(*v));
            bm_geo_to_mg(lat, lon, &v->x, &v->y);
            snprintf(v->name, sizeof(v->name), "%s", nm);
        }
    }
    fclose(f);
    if (g_resume.pending)
        navlog("route: %s: route to %s with %d waypoint(s) - driven again once GPS is there",
               path, g_resume.name, g_resume.nvia);
}

/* the saved route from where the car is, as soon as we know where that is */
static void route_resume_step(void)
{
    navdb_t *db;
    double sx, sy;
    if (!g_resume.pending) return;
    if (g_have_db == -1) { g_resume.pending = 0; return; }   /* the maps have no routing data */
    if (g_have_db != 1 || !g_gps.valid || g_gps.stale) return;
    g_resume.pending = 0;
    bm_geo_to_mg(g_gps.lat, g_gps.lon, &sx, &sy);
    db = db_for_point(sx, sy);
    navlog("route: driving the saved route to %s again (%d waypoint(s), map %s)", g_resume.name, g_resume.nvia, db_name(db));
    route_request(db, sx, sy, g_gps.speed_kmh > 3 ? g_gps.heading : -1, g_resume.dx, g_resume.dy, g_resume.name,
                  g_resume.via, g_resume.nvia, 0);
}

static void nav_take_route(long long now)
{
    route_t r;
    int rc, reroute;
    double ms;
    pthread_mutex_lock(&g_rjmx);
    if (!g_job.done) { pthread_mutex_unlock(&g_rjmx); goto arrived; }
    g_job.done = 0;
    r = g_job.r;
    rc = g_job.rc;
    ms = g_job.ms;
    reroute = g_job.reroute;
    if (rc == 0) g_route_db = g_job.rdb;
    memset(&g_job.r, 0, sizeof(g_job.r));
    pthread_mutex_unlock(&g_rjmx);
    if (rc == 0) {
        navlog("route: %.1f km, %.0f min, %d points, %d instructions, %d waypoint(s) (%.0f ms)%s",
               r.length_m / 1000, r.time_s / 60, r.npts, r.nmv, r.nvia, ms, reroute ? " - rerouted" : "");
        {
            int k;
            for (k = 0; k < r.nmv; k++)
                navlog("route:   %6.0f m  %-12s %s%s%s%s", r.mv[k].at_m, k_mv_names[r.mv[k].type],
                       r.mv[k].type == MV_ROUNDABOUT ? "exit " : r.mv[k].type == MV_VIA ? "waypoint " : "", r.mv[k].street,
                       r.mv[k].lanes[0] ? "  lanes " : "", r.mv[k].lanes);
        }
        pthread_mutex_lock(&g_nmx);
        route_free(&g_route);
        g_route = r;
        g_route_ver++;
        g_via_next = 0;
        g_rpos.valid = 0;
        g_off_count = g_wrong_count = 0;
        g_arrived = 0;
        g_nav_err[0] = '\0';
        if (!reroute) g_pin_valid = 0;
        if (g_gps.valid) route_locate(&g_route, g_car_x, g_car_y, -1, &g_rpos);
        route_cams_build(&g_route);
        g_route_file_dirty = 1;
        pthread_mutex_unlock(&g_nmx);
        voice_say(reroute ? "recalc" : "route_start", NULL, NULL, NULL, NULL);
        render_route_set(r.pts, r.npts);
        if (!reroute) {     /* a new route: drive view - 3D, map along the course, z18, on the car */
            g_follow = 1;
            g_tilt_on = 1;
            g_orient = 1;
            cam_set_zoom(&g_cam, 18.0);
            clamp_zoom(&g_cam);
            if (g_gps.valid) { g_cam.cx = g_car_x; g_cam.cy = g_car_y; }
            navlog("view: route ready - course up, 3D, z18");
        }
        g_dirty = 1;
    } else {
        navlog("route: failed rc=%d (%.0f ms)", rc, ms);
        pthread_mutex_lock(&g_nmx);
        snprintf(g_nav_err, sizeof(g_nav_err), "%s",
                 rc == -1 ? "start: no road nearby" : rc == -2 ? "destination: no road nearby" :
                 rc == -4 ? "waypoint: no road nearby" : "no route found");
        pthread_mutex_unlock(&g_nmx);
    }
arrived:
    if (g_arrived && now - g_arrived_ms > 8000) {   /* show "arrived" for a while, then end */
        pthread_mutex_lock(&g_nmx);
        route_free(&g_route);
        g_route_ver++;
        g_rpos.valid = 0;
        g_arrived = 0;
        g_nrcam = 0;
        pthread_mutex_unlock(&g_nmx);
        render_route_set(NULL, 0);
        g_dirty = 1;
    }
}

/* the predicted pose between fixes onto the route / the road, so the arrow
 * also stays on the line in bends (prediction runs along a tangent) */
static void snap_pose(track_pose_t *p)
{
    int done = 0;
    pthread_mutex_lock(&g_nmx);
    if (g_route.npts >= 2 && g_rpos.valid) {
        route_pos_t rp;
        route_locate(&g_route, p->x, p->y, g_rpos.piece, &rp);
        if (rp.valid && rp.off_m <= g_cfg.snap_m && ang_diff(rp.dir_deg, p->heading) <= 50.0) {
            p->x = rp.px;
            p->y = rp.py;
            done = 1;
        }
    }
    pthread_mutex_unlock(&g_nmx);
    if (!done && g_have_db == 1) {
        nav_snap_t sn;
        if (navdb_nearest(g_dba, p->x, p->y, g_cfg.snap_m, p->heading, 0, &sn) == 0) {
            double d = ang_diff(sn.dir_deg, p->heading);
            if (d > 90.0) d = 180.0 - d;
            if (d <= 40.0) { p->x = sn.px; p->y = sn.py; }
        }
    }
}

/* north up / course up, 2D / 3D: ease bearing, tilt and car position */
static void cam_mode_step(long long now)
{
    double tb, tt, to, k, db;
    long long dt = g_cam_anim_ms ? now - g_cam_anim_ms : 0;
    g_cam_anim_ms = now;
    if (!g_orient) tb = 0;
    else if (g_follow && g_gps.valid) tb = g_car_h;
    else tb = g_cam.bearing;                   /* panning around: keep the rotation */
    tt = g_tilt_on ? g_cfg.tilt : 0;
    /* the car sits lower when the view looks ahead (course up or 3D) */
    to = (g_orient || g_tilt_on) && g_follow ? g_cam.h * 0.28 : 0;
    k = dt <= 0 ? 0 : dt >= 400 ? 1 : dt / 400.0 * 2.5;
    if (k > 1) k = 1;
    db = fmod(tb - g_cam.bearing + 540.0, 360.0) - 180.0;
    if (fabs(db) < 0.05 && fabs(tt - g_cam.tilt) < 0.05 && fabs(to - g_cam.ofs_y) < 0.3) {
        if (g_cam.bearing != tb || g_cam.tilt != tt || g_cam.ofs_y != to) g_dirty = 1;
        g_cam.bearing = fmod(tb + 360.0, 360.0); g_cam.tilt = tt; g_cam.ofs_y = to;
        return;
    }
    /* the course follows the smoothed heading directly; mode changes ease in */
    if (g_orient && g_follow && fabs(db) < 25 && fabs(tt - g_cam.tilt) < 0.5) g_cam.bearing = fmod(tb + 360.0, 360.0);
    else g_cam.bearing = fmod(g_cam.bearing + db * k + 360.0, 360.0);
    g_cam.tilt += (tt - g_cam.tilt) * k;
    g_cam.ofs_y += (to - g_cam.ofs_y) * k;
    g_dirty = 1;
}

/* ------------------------------------------------------- speed cameras */

/* cameras within 30 m of a new route, ordered along it; caller holds g_nmx */
static void route_cams_build(const route_t *r)
{
    double bx0 = 1e30, by0 = 1e30, bx1 = -1e30, by1 = -1e30, pad;
    int k, n = 0;
    free(g_rcam_along); free(g_rcam_idx);
    g_rcam_along = NULL; g_rcam_idx = NULL; g_nrcam = 0;
    const navdb_t *db = g_route_db;
    if (g_have_db != 1 || !db || !db->h.ncams || r->npts < 2) return;
    for (k = 0; k < r->npts; k++) {
        double x = r->pts[2 * k], y = r->pts[2 * k + 1];
        if (x < bx0) bx0 = x;
        if (x > bx1) bx1 = x;
        if (y < by0) by0 = y;
        if (y > by1) by1 = y;
    }
    pad = 40.0 / nav_m_per_mg((by0 + by1) * 0.5);
    g_rcam_along = (double *)malloc(sizeof(double) * db->h.ncams);
    g_rcam_idx = (int *)malloc(sizeof(int) * db->h.ncams);
    if (!g_rcam_along || !g_rcam_idx) return;
    for (k = 0; k < (int)db->h.ncams; k++) {
        const nav_cam_t *c = &db->cams[k];
        route_pos_t rp;
        int j;
        if (c->x < bx0 - pad || c->x > bx1 + pad || c->y < by0 - pad || c->y > by1 + pad) continue;
        route_locate(r, c->x, c->y, -1, &rp);
        if (!rp.valid || rp.off_m > 30.0) continue;
        for (j = n; j > 0 && g_rcam_along[j - 1] > rp.along_m; j--) {   /* insertion sort */
            g_rcam_along[j] = g_rcam_along[j - 1];
            g_rcam_idx[j] = g_rcam_idx[j - 1];
        }
        g_rcam_along[j] = rp.along_m;
        g_rcam_idx[j] = k;
        n++;
    }
    g_nrcam = n;
    if (n) navlog("route: %d speed camera(s) on the route", n);
}

/* the next camera ahead of the car: along the route while routing, else in
 * a narrow cone around the course (straight road ahead) */
static void cam_warn_update(void)
{
    double best = -1, look, mpm, h;
    int bi = -1, k;
    const navdb_t *db = NULL, *bdb = NULL;
    if (g_have_db == 1) db = g_route.npts >= 2 && g_route_db ? g_route_db : g_dba;
    if (db && g_gps.valid && !g_gps.stale) {
        look = g_gps.speed_kmh / 3.6 * 25.0;           /* ~25 s ahead */
        if (look < 300) look = 300;
        if (look > 1200) look = 1200;
        mpm = nav_m_per_mg(g_car_y);
        h = g_car_h;
        pthread_mutex_lock(&g_nmx);
        if (g_route.npts >= 2 && g_rpos.valid && g_rpos.off_m < 50) {
            for (k = 0; k < g_nrcam; k++) {
                double d = g_rcam_along[k] - g_rpos.along_m;
                if (d < -5) continue;
                if (d <= look) { best = d < 0 ? 0 : d; bi = g_rcam_idx[k]; bdb = db; }
                break;
            }
        } else {
            for (k = 0; k < (int)db->h.ncams; k++) {
                const nav_cam_t *c = &db->cams[k];
                double dx = (c->x - g_car_x) * mpm, dy = (c->y - g_car_y) * mpm, d, b, diff;
                if (fabs(dx) > look || fabs(dy) > look) continue;
                d = sqrt(dx * dx + dy * dy);
                if (d > look || (best >= 0 && d >= best)) continue;
                b = atan2(dx, dy) * 180.0 / M_PI;
                diff = ang_diff(b, h);
                /* ahead and close to the line of travel (or right next to us) */
                if (d > 25 && (diff > 25 || d * sin(diff * M_PI / 180.0) > 35)) continue;
                if (d <= 25 && diff > 70) continue;
                best = d; bi = k; bdb = db;
            }
        }
        g_camw_dist = best;
        if (bi >= 0 && bi != g_va_cam) voice_say("camera", NULL, NULL, NULL, NULL);   /* once per camera */
        g_va_cam = bi;
        g_camw_idx = bi;
        g_camw_ms = bi >= 0 && bdb ? bdb->cams[bi].maxspeed : 0;
        pthread_mutex_unlock(&g_nmx);
        return;
    }
    pthread_mutex_lock(&g_nmx);
    g_camw_dist = -1; g_camw_idx = -1; g_camw_ms = 0;
    pthread_mutex_unlock(&g_nmx);
}

/* camera signs in view (from zoom 13 on) */
static void draw_cameras(void)
{
    float sxy[2 * 64];
    double x0, y0, x1, y1;
    int k, n = 0;
    int m;
    if (g_have_db != 1 || cam_zoom(&g_cam) < 13.0) return;
    cam_view_bbox(&g_cam, &x0, &y0, &x1, &y1);
    for (m = 0; m < g_ndb; m++)
    for (k = 0; k < (int)g_dbs[m].h.ncams && n < 64; k++) {
        const nav_cam_t *c = &g_dbs[m].cams[k];
        float sx, sy;
        if (c->x < x0 || c->x > x1 || c->y < y0 || c->y > y1) continue;
        if (!cam_project(&g_cam, c->x, c->y, &sx, &sy)) continue;
        if (sx < -20 || sy < g_cam.h * (g_cam.tilt > 1 ? 0.2 : 0.0) - 20 || sx > g_cam.w + 20 || sy > g_cam.h + 20) continue;
        {   /* one sign for a pair (both directions) at the same spot */
            int j, dup = 0;
            for (j = 0; j < n && !dup; j++) dup = fabs(sxy[2 * j] - sx) < 10 && fabs(sxy[2 * j + 1] - sy) < 10;
            if (dup) continue;
        }
        sxy[2 * n] = sx;
        sxy[2 * n + 1] = sy;
        n++;
    }
    render_cameras(&g_cam, sxy, n);
}

/* map cache state (render_cache_*): when the map texture is drawn again */
static int       g_cache_dirty = 1;    /* new cells, theme: draw it again */
static long long g_cache_at;
static int       g_cache_sw, g_cache_sh;
static tile_t  **g_clist;
static int       g_cn, g_cpending, g_cache_renders;
static int       g_redraw_soon;        /* draw another frame soon (a cache update was put off) */

/* frame timing for the stats line (microseconds, summed over 10 s) */
static double g_t_cells, g_t_draw, g_t_swap;
static long   g_draws_sum;

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int draw_frame(render_stats_t *rs)
{
    tiles_view_t v;
    tile_t **list;
    int n, pending;
    double hw = g_cam.w * 0.5 * g_cam.mpp, hh = g_cam.h * 0.5 * g_cam.mpp;
    double z = cam_zoom(&g_cam);
    long long now = navlog_now_ms();
    double dx = 0, dy = 0;
    int reuse;

    (void)hw; (void)hh;
    rs->draws = 0;
    rs->tiles = 0;
    if (g_cfg.map_cache && render_cache_usable()) {
        /* the map from the cache texture; draw that again only when needed */
        const camera_t *cc = render_cache_cam();
        int need = !render_cache_valid() || g_cam.w != g_cache_sw || g_cam.h != g_cache_sh;
        if (!need) {
            double dz = fabs(cam_zoom(cc) - z);
            if (g_cache_dirty) {
                if (now - g_cache_at >= 200) need = 1;      /* new cells: at most 5 times a second */
                else g_redraw_soon = 1;
            }
            if (fabs(cc->tilt - g_cam.tilt) > 0.5) need = 1;
            else if (ang_diff(cc->bearing, g_cam.bearing) > 25.0) need = 1;
            else if (dz > 0.35 || (dz > 0.001 && now - g_cache_at > 150)) need = 1;   /* zoom: sharp again soon */
            else if (!render_cache_covers(&g_cam)) need = 1;
            else if (now - g_cache_at > 2000) need = 1;
            if (!need && dz > 0.001) g_redraw_soon = 1;
        }
        if (need) {
            camera_t fc;
            if (render_cache_begin(&g_cam, &fc) == 0) {
                double t = now_us();
                cam_view_bbox(&fc, &v.x0, &v.y0, &v.x1, &v.y1);
                v.band = tiles_band_for_zoom(z);
                v.hi = z >= k_sm_bands[SMB_HIGH].zmin;
                g_cpending = tiles_prepare(&v, &g_clist, &g_cn);
                render_frame(&fc, g_clist, g_cn, rs);
                render_cache_end();
                g_t_cells += now_us() - t;
                g_cache_dirty = 0;
                g_cache_at = now;
                g_cache_sw = g_cam.w;
                g_cache_sh = g_cam.h;
                g_cache_renders++;
            }
        }
    }
    if (g_cfg.map_cache && render_cache_valid()) {
        render_clear(&g_cam);
        render_cache_draw(&g_cam);
        list = g_clist;
        n = g_cn;
        pending = g_cpending;
    } else {
        double t = now_us();
        cam_view_bbox(&g_cam, &v.x0, &v.y0, &v.x1, &v.y1);
        v.band = tiles_band_for_zoom(z);
        v.hi = z >= k_sm_bands[SMB_HIGH].zmin;
        pending = tiles_prepare(&v, &list, &n);
        render_frame(&g_cam, list, n, rs);
        g_t_cells += now_us() - t;
    }

    {   /* the route ahead of the car */
        int have = 0, piece = 0;
        double px = 0, py = 0;
        pthread_mutex_lock(&g_nmx);
        if (g_route.npts >= 2) {
            route_pos_t rp;
            if (g_gps.valid) route_locate(&g_route, g_car_x, g_car_y, g_rpos.valid ? g_rpos.piece : -1, &rp);
            else { rp.valid = 1; rp.piece = 0; rp.px = g_route.pts[0]; rp.py = g_route.pts[1]; rp.off_m = 0; }
            if (rp.valid && rp.off_m < 150) { piece = rp.piece; px = rp.px; py = rp.py; }
            else { piece = g_rpos.valid ? g_rpos.piece : 0; px = g_route.pts[2 * piece]; py = g_route.pts[2 * piece + 1]; }
            have = 1;
        }
        pthread_mutex_unlock(&g_nmx);
        if (have) render_route(&g_cam, piece, px, py, 0x2F7CF6u, 0x1A4FB0u);
    }
    render_haze(&g_cam);

    /* labels placed for an earlier camera are drawn again through the
     * affine map that takes 3 screen points of that camera to this one:
     * exact for a pure move, close enough for a little rotation or 3D
     * movement; a full placement runs again soon after */
    reuse = 0;
    if (g_lab.valid && !g_lab.partial && !pending && fabs(g_lab.cam.mpp / g_cam.mpp - 1.0) < 1e-9 &&
        g_lab.cam.w == g_cam.w && g_lab.cam.h == g_cam.h &&
        now - g_lab.at_ms < (g_cam.tilt > 0 || g_cam.bearing != g_lab.cam.bearing ? 300 : g_cfg.label_refresh_ms)) {
        double P[3][2] = { { 0.2, 0.45 }, { 0.8, 0.45 }, { 0.5, 0.85 } }, Q[3][2];
        int k, ok = 1;
        for (k = 0; k < 3; k++) {
            double wx, wy;
            float qx, qy;
            P[k][0] *= g_cam.w; P[k][1] *= g_cam.h;
            cam_unproject(&g_lab.cam, P[k][0], P[k][1], &wx, &wy);
            if (!cam_project(&g_cam, wx, wy, &qx, &qy)) ok = 0;
            Q[k][0] = qx; Q[k][1] = qy;
        }
        if (ok) {
            /* solve Q = M [P 1] for the 2x3 matrix M */
            double x1 = P[0][0], y1 = P[0][1], x2 = P[1][0], y2 = P[1][1], x3 = P[2][0], y3 = P[2][1];
            double det = x1 * (y2 - y3) + x2 * (y3 - y1) + x3 * (y1 - y2);
            if (fabs(det) > 1e-6) {
                float m[6];
                int r;
                for (r = 0; r < 2; r++) {
                    double q1 = Q[0][r], q2 = Q[1][r], q3 = Q[2][r];
                    double a = (q1 * (y2 - y3) + q2 * (y3 - y1) + q3 * (y1 - y2)) / det;
                    double b = (q1 * (x3 - x2) + q2 * (x1 - x3) + q3 * (x2 - x1)) / det;
                    double c = (q1 * (x2 * y3 - x3 * y2) + q2 * (x3 * y1 - x1 * y3) + q3 * (x1 * y2 - x2 * y1)) / det;
                    m[3 * r] = (float)a; m[3 * r + 1] = (float)b; m[3 * r + 2] = (float)c;
                }
                dx = m[2] + m[0] * g_cam.w * 0.5 + m[1] * g_cam.h * 0.5 - g_cam.w * 0.5;   /* centre shift */
                dy = m[5] + m[3] * g_cam.w * 0.5 + m[4] * g_cam.h * 0.5 - g_cam.h * 0.5;
                if (fabs(dx) < LAB_MAX_SHIFT && fabs(dy) < LAB_MAX_SHIFT && fabs(m[1]) < 0.2 && fabs(m[0] - 1) < 0.2) {
                    text_redraw(g_cam.w, g_cam.h, m);
                    memcpy(g_lab_m, m, sizeof(g_lab_m));
                    reuse = 1;
                }
            }
        }
    }
    if (reuse) {
        g_lab_reused++;
    } else {
        long long t0 = navlog_now_ms();
        int placed = 0;
        labels_frame(&g_cam, list, n, &placed);
        g_lab_m[0] = 1; g_lab_m[1] = 0; g_lab_m[2] = 0; g_lab_m[3] = 0; g_lab_m[4] = 1; g_lab_m[5] = 0;
        g_labels_placed = placed;
        g_labels_ms = (double)(navlog_now_ms() - t0);
        g_lab_ms_sum += g_labels_ms;
        g_lab_full++;
        g_lab.valid = 1;
        g_lab.partial = pending;            /* cells still loading: place again later */
        g_lab.cam = g_cam;
        g_lab.at_ms = now;
    }
    {   /* POI icons where the labels left room for them */
        const float *pxy;
        const unsigned char *pcls;
        int np = labels_pois(&pxy, &pcls), k;
        if (np > 0) {
            float t[2 * 160];
            if (np > 160) np = 160;
            for (k = 0; k < np; k++) {
                t[2 * k] = g_lab_m[0] * pxy[2 * k] + g_lab_m[1] * pxy[2 * k + 1] + g_lab_m[2];
                t[2 * k + 1] = g_lab_m[3] * pxy[2 * k] + g_lab_m[4] * pxy[2 * k + 1] + g_lab_m[5];
            }
            render_pois(&g_cam, t, pcls, np);
        }
    }
    draw_cameras();
    {   /* destination flag and tapped point */
        int dv, pv, nv = 0, k;
        double dest_x = 0, dest_y = 0, qx = 0, qy = 0, vx[ROUTE_MAX_VIA], vy[ROUTE_MAX_VIA];
        pthread_mutex_lock(&g_nmx);
        dv = g_route.npts >= 2;
        if (dv) { dest_x = g_route.dest_x; dest_y = g_route.dest_y; }
        if (dv) for (k = g_via_next; k < g_route.nvia; k++) { vx[nv] = g_route.via[k].x; vy[nv] = g_route.via[k].y; nv++; }
        pv = g_pin_valid;
        qx = g_pin_x; qy = g_pin_y;
        pthread_mutex_unlock(&g_nmx);
        for (k = 0; k < nv; k++) render_pin(&g_cam, vx[k], vy[k], 0x1E88E5u);   /* waypoints: blue */
        if (dv) render_pin(&g_cam, dest_x, dest_y, 0xE53935u);
        if (pv) render_pin(&g_cam, qx, qy, 0xFF8F00u);
    }
    if (g_gps.valid) render_car(&g_cam, g_car_x, g_car_y, g_car_h, g_gps.stale);
    return pending;
}

/* -------------------------------------------------------------------- */

int app_init(int argc, char **argv)
{
    (void)argc;

    navlog_init("syncosm");
    if (argv && argv[0]) {
        const char *s = strrchr(argv[0], '/');
        if (s) {
            size_t l = (size_t)(s - argv[0]);
            if (l >= sizeof(g_appdir)) l = sizeof(g_appdir) - 1;
            memcpy(g_appdir, argv[0], l);
            g_appdir[l] = '\0';
        }
    }
    navlog("==== SyncOSM %s (built %s %s), pid %d, app dir %s ====",
           SYNCOSM_VERSION, __DATE__, __TIME__, (int)getpid(), g_appdir);

    cfg_load(&g_cfg);
    navlog_set_enabled(g_cfg.log);          /* off by default: nothing is written */

    g_listen_fd = http_bind(g_cfg.port);
    if (g_listen_fd < 0) {
        navlog("http: port %d busy - another syncosm is running, exiting", g_cfg.port);
        return 2;
    }

    /* HTTP first: if the window or GL fails below, the app can still ask
     * /api/status and show the reason instead of "not answering" */
    snprintf(g_stat.stage, sizeof(g_stat.stage), "starting");
    if (pthread_create(&g_http_thread, NULL, http_thread, NULL) != 0) {
        navlog("FATAL: cannot start HTTP thread");
        close(g_listen_fd); g_listen_fd = -1;
        return 2;
    }
    g_http_thread_ok = 1;
    navlog("http: listening on port %d", g_cfg.port);

    set_stage("maps");
    {   /* map style: <usb>/maps/syncosm_style.xml wins over the installed one */
        char p0[320];
        const char *paths[6];
        snprintf(p0, sizeof(p0), "%s/syncosm_style.xml", g_appdir);
        paths[0] = getenv("SYNCOSM_STYLE");
        paths[1] = "/fs/usb0/maps/syncosm_style.xml";
        paths[2] = "/fs/usb1/maps/syncosm_style.xml";
        paths[3] = "/fs/usb2/maps/syncosm_style.xml";
        paths[4] = "/fs/usb3/maps/syncosm_style.xml";
        paths[5] = p0;
        if (style_load(paths, 6) != 0) {
            navlog("FATAL: no usable map style");
            set_error("map style failed (set log = 1 in syncosm.cfg and see syncosm.log)");
            return 1;
        }
        style_set_theme(g_cfg.theme);
        g_follow = g_cfg.follow;
        g_cmd.follow = -1;
    }
    scan_maps();
    voice_state_load();
    voice_load();
    voice_start();
    route_mode_load();
    if (g_nmaps == 0) {
        set_error("no SyncOSM 2.0 maps in <usb>/maps");
        navlog("maps: none found - put a map folder containing index.smi into <usb>/maps");
    }
    /* Open routing and search data for the maps in the background. */
    {
        if (pthread_create(&g_nav_th, NULL, nav_loader, NULL) == 0) g_nav_th_ok = 1;
        g_orient = g_cfg.orient;
        g_tilt_on = g_cfg.view3d;
    }

    set_stage("window");
    if (plat_init(&g_cfg.plat) != 0) {
        navlog("FATAL: window/EGL init failed");
        set_error("window/EGL init failed (set log = 1 in syncosm.cfg and see syncosm.log)");
        set_stage("failed: window");
        return 1;
    }
    set_stage("gl");
    if (render_init(plat_has_stencil()) != 0) {
        navlog("FATAL: GL init failed");
        set_error("GL init failed (set log = 1 in syncosm.cfg and see syncosm.log)");
        set_stage("failed: gl");
        return 1;
    }
    {   /* label font: next to the binary, or another one in <usb>/maps */
        char p0[320], p1[64], p2[64], p3[64], p4[64];
        const char *paths[6];
        snprintf(p0, sizeof(p0), "%s/syncosm_font.bin", g_appdir);
        snprintf(p1, sizeof(p1), "/fs/usb0/maps/syncosm_font.bin");
        snprintf(p2, sizeof(p2), "/fs/usb1/maps/syncosm_font.bin");
        snprintf(p3, sizeof(p3), "/fs/usb2/maps/syncosm_font.bin");
        snprintf(p4, sizeof(p4), "/fs/usb3/maps/syncosm_font.bin");
        paths[0] = getenv("SYNCOSM_FONT");
        paths[1] = p1; paths[2] = p2; paths[3] = p3; paths[4] = p4; paths[5] = p0;
        text_init(paths, 6);
    }
    set_stage("tiles");
    tiles_set_language(g_cfg.language);
    navdb_set_language(g_cfg.language);
    g_route_cache_mb = (size_t)(g_cfg.graph_mb > 4 ? g_cfg.graph_mb : 4);
    if (tiles_init((size_t)g_cfg.cache_mb << 20, g_cfg.log_tiles) != 0) {
        navlog("FATAL: tile cache init failed");
        set_error("tile cache init failed");
        set_stage("failed: tiles");
        return 1;
    }
    init_camera();
    route_file_load();
    {
        track_cfg_t tc;
        tc.lead_ms = 250;
        tc.max_predict_ms = 1500;
        tc.blend_ms = g_cfg.gps_blend_ms;
        track_config(&tc);
        track_reset();
    }
    gps_start(g_cfg.gps_file);
    cluster_start(g_cfg.cluster_mode);
    pthread_mutex_lock(&g_cmx);
    g_cmd.alive_ms = navlog_now_ms();       /* grace period until the page asks */
    pthread_mutex_unlock(&g_cmx);
    set_stage("ready");

    if (g_cfg.debug_show) {
        int w, h;
        plat_display_size(&w, &h);
        pthread_mutex_lock(&g_cmx);
        g_cmd.have_rect = 1;
        g_cmd.x = 0; g_cmd.y = 0; g_cmd.w = w; g_cmd.h = h;
        g_cmd.hb_ms = navlog_now_ms() + 3600L * 1000L;      /* no heartbeat needed */
        g_cfg.idle_quit_ms = 0;
        pthread_mutex_unlock(&g_cmx);
        navlog("debug_show: full screen %dx%d without the QML app", w, h);
    }
    return 0;
}

int app_run(void)
{
    long long last_report = navlog_now_ms(), last_save = navlog_now_ms(), last_check = 0, last_gps = 0, last_anim = 0, last_camw = 0, last_dbf = 0;
    int anim_ms = g_cfg.anim_fps > 0 ? 1000 / g_cfg.anim_fps : 1000;
    int have_fix = 0;
    unsigned long frames_since = 0;
    double ms_since = 0;
    int pending = 0, quit = 0;

    while (!quit) {
        int visible = plat_is_visible();
        int timeout = visible ? (pending || g_touch.n ? 16 : (g_car_moving ? anim_ms / 2 : 50)) : 200;
        long long now;

        plat_wait_events(timeout, on_touch, NULL);
        now = navlog_now_ms();

        /* commands from the QML app */
        pthread_mutex_lock(&g_cmx);
        quit = g_cmd.quit;
        if (g_sig_quit && !quit) {
            navlog("quit: signal from run.sh / system");
            quit = 1;
        }
        if (!quit && g_cfg.idle_quit_ms > 0 && now - g_cmd.alive_ms > g_cfg.idle_quit_ms) {
            /* the page was closed without /api/quit or the QML engine died:
             * do not keep the NAV subscription and the GPU memory */
            navlog("quit: no request from the app for %lld s", (now - g_cmd.alive_ms) / 1000);
            quit = 1;
        }
        if (g_cmd.hide) {
            g_cmd.hide = 0;
            if (plat_is_visible()) navlog("view: hidden by app");
            plat_set_visible(0);
            save_view();
        }
        if (g_cmd.have_rect) {
            int x = g_cmd.x + g_cfg.offset_x, y = g_cmd.y + g_cfg.offset_y;
            g_cmd.have_rect = 0;
            if (g_cmd.w != g_cam.w || g_cmd.h != g_cam.h || x != g_rect_x || y != g_rect_y || !plat_is_visible()) {
                if (plat_set_rect(x, y, g_cmd.w, g_cmd.h) == 0) {
                    if (!plat_is_visible()) {
                        navlog("view: show at %d,%d %dx%d", x, y, g_cmd.w, g_cmd.h);
                        g_log_windows_at = now + 1500;
                    }
                    g_cam.w = g_cmd.w;
                    g_cam.h = g_cmd.h;
                    g_rect_x = x;
                    g_rect_y = y;
                    plat_set_visible(1);
                    g_dirty = 1;
                } else {
                    snprintf(g_stat.error, sizeof(g_stat.error), "window resize failed");
                }
            }
        }
        if (plat_is_visible() && g_cmd.hb_ms && now - g_cmd.hb_ms > g_cfg.hb_timeout_ms) {
            navlog("view: heartbeat lost for %lld ms - hiding", now - g_cmd.hb_ms);
            g_cmd.hb_ms = 0;
            plat_set_visible(0);
            save_view();
        }
        if (g_cmd.zoom_steps) {
            zoom_at(&g_cam, pow(2.0, g_cmd.zoom_steps), g_cam.w * 0.5, g_cam.h * 0.5);
            g_cmd.zoom_steps = 0;
            g_dirty = 1;
        }
        if (g_cmd.pan_dx != 0 || g_cmd.pan_dy != 0) {
            if (fabs(g_cmd.pan_dx) + fabs(g_cmd.pan_dy) > 2) g_follow = 0;     /* dragged: stop following */
            {
                double b = g_cam.bearing * M_PI / 180.0, qx = -g_cmd.pan_dx, qy = g_cmd.pan_dy;
                g_cam.cx += (cos(b) * qx + sin(b) * qy) * g_cam.mpp;
                g_cam.cy += (-sin(b) * qx + cos(b) * qy) * g_cam.mpp;
            }
            g_cmd.pan_dx = g_cmd.pan_dy = 0;
            g_dirty = 1;
        }
        if (g_cmd.have_zorder) {
            g_cmd.have_zorder = 0;
            plat_set_zorder(g_cmd.zorder);
            g_dirty = 1;
        }
        if (g_cmd.have_pipeline) {
            g_cmd.have_pipeline = 0;
            if (g_cmd.pipeline != plat_get_pipeline()) {
                plat_set_pipeline(g_cmd.pipeline);  /* same GL context: cached VBOs stay valid */
                g_dirty = 1;
            }
        }
        if (g_cmd.list_windows) {
            g_cmd.list_windows = 0;
            plat_log_windows();
        }
        if (g_cmd.have_center) {
            bm_geo_to_mg(g_cmd.lat, g_cmd.lon, &g_cam.cx, &g_cam.cy);
            if (g_cmd.zoom > 0) { cam_set_zoom(&g_cam, g_cmd.zoom); clamp_zoom(&g_cam); }
            g_cmd.have_center = 0;
            g_dirty = 1;
        }
        if (g_cmd.home) {
            g_cmd.home = 0;
            home_view();
            g_follow = 0;
            g_dirty = 1;
        }
        if (g_cmd.have_theme) {
            g_cmd.have_theme = 0;
            if (style_set_theme(g_cmd.theme) == 0) { g_dirty = 1; g_lab.valid = 0; g_cache_dirty = 1; }
            else navlog("style: no theme '%s'", g_cmd.theme);
        }
        if (g_cmd.have_language) {
            char language[16];
            g_cmd.have_language = 0;
            snprintf(language, sizeof(language), "%s", g_cmd.language);
            snprintf(g_cfg.language, sizeof(g_cfg.language), "%s", language);
            tiles_set_language(language);
            navdb_set_language(language);
            g_lab.valid = 0;
            g_cache_dirty = 1;
            g_dirty = 1;
            navlog("language: %s", language);
            if (g_have_db == 1 && g_gps.valid) {     /* street name in the new language */
                double fx, fy;
                nav_snap_t sn;
                bm_geo_to_mg(g_gps.lat, g_gps.lon, &fx, &fy);
                if (navdb_nearest(g_dba, fx, fy, 30.0, g_gps.heading, 0, &sn) == 0) {
                    pthread_mutex_lock(&g_nmx);
                    snprintf(g_road_name, sizeof(g_road_name), "%s", sn.name);
                    pthread_mutex_unlock(&g_nmx);
                }
            }
        }
        if (g_cmd.redraw) { g_cmd.redraw = 0; g_dirty = 1; }
        if (g_cmd.have_orient) {
            g_cmd.have_orient = 0;
            if (g_cmd.orient >= 10) g_tilt_on = g_cmd.orient == 12 ? !g_tilt_on : g_cmd.orient - 10;
            else g_orient = g_cmd.orient == 2 ? !g_orient : g_cmd.orient;
            g_follow = 1;
            if (g_gps.valid) { g_cam.cx = g_car_x; g_cam.cy = g_car_y; }
            navlog("view: %s, %s", g_orient ? "course up" : "north up", g_tilt_on ? "3D" : "2D");
            g_dirty = 1;
        }
        if (g_cmd.route_cancel) {
            g_cmd.route_cancel = 0;
            pthread_mutex_lock(&g_nmx);
            route_free(&g_route);
            g_route_ver++;
            g_via_next = 0;
            g_rpos.valid = 0;
            g_arrived = 0;
            g_nrcam = 0;
            pthread_mutex_unlock(&g_nmx);
            render_route_set(NULL, 0);
            navlog("route: cancelled");
            g_route_file_dirty = 1;
            g_dirty = 1;
        }
        if (g_cmd.follow >= 0) {
            g_follow = g_cmd.follow;
            g_cmd.follow = -1;
            if (g_follow && g_gps.valid) { g_cam.cx = g_car_x; g_cam.cy = g_car_y; }
            g_dirty = 1;
        }
        pthread_mutex_unlock(&g_cmx);

        if (now - last_gps >= 40) {
            int was_stale = g_gps.stale;
            last_gps = now;
            if (gps_poll(&g_gps, now)) {
                double fx, fy;
                if (!have_fix) {
                    navlog("gps: first position %.6f %.6f heading %.0f (%s)",
                           g_gps.lat, g_gps.lon, g_gps.heading, g_gps.phase);
                    have_fix = 1;
                }
                bm_geo_to_mg(g_gps.lat, g_gps.lon, &fx, &fy);
                {
                    double px = fx, py = fy, ph = g_gps.heading;
                    nav_on_fix(fx, fy, now, &px, &py, &ph);   /* + snap to the road */
                    track_fix(px, py, ph, g_gps.speed_kmh,
                              1.0 / cos(g_gps.lat * M_PI / 180.0), g_gps.seen_ms);
                }
                last_anim = 0;              /* move the marker in this pass */
            } else if (g_gps.stale != was_stale && g_gps.valid) {
                navlog("gps: position %s", g_gps.stale ? "stale (no update for 3 s)" : "fresh again");
                g_dirty = 1;
            }
        }
        /* smooth marker: a new pose every anim frame while the car moves */
        if (g_gps.valid && now - last_anim >= anim_ms) {
            track_pose_t p;
            double moved;
            last_anim = now;
            g_car_moving = track_pose(now, &p);
            snap_pose(&p);
            moved = hypot(p.x - g_car_x, p.y - g_car_y) / g_cam.mpp;
            if (moved > 0.2 || fabs(p.heading - g_car_h) > 0.3) {
                g_car_x = p.x;
                g_car_y = p.y;
                g_car_h = p.heading;
                if (g_follow) { g_cam.cx = g_car_x; g_cam.cy = g_car_y; }
                g_dirty = 1;
            }
        }

        nav_take_route(now);
        route_resume_step();
        /* Publish a copy while holding the route lock. IPC runs on its own
         * worker so the map and GPS loop never wait for the cluster service. */
        pthread_mutex_lock(&g_nmx);
        {
            int mi = -1;
            int usable = g_route.npts >= 2 && g_rpos.valid && g_gps.valid &&
                         !g_gps.stale && g_rpos.off_m <= 60.0;
            if (usable) mi = route_next_maneuver(&g_route, g_rpos.along_m);
            cluster_publish(mi >= 0 ? &g_route.mv[mi] : NULL,
                            mi >= 0 ? g_route.mv[mi].at_m - g_rpos.along_m : 0,
                            usable ? g_route.length_m - g_rpos.along_m : 0,
                            usable ? route_time_left(&g_route, g_rpos.along_m) : 0,
                            g_route.dest_name, g_route_ver,
                            usable && mi >= 0 && !g_arrived, usable && g_arrived);
        }
        pthread_mutex_unlock(&g_nmx);
        if (g_route_file_dirty) { g_route_file_dirty = 0; route_file_update(); }
        cam_mode_step(now);
        if (now - last_camw >= 250) { last_camw = now; cam_warn_update(); }
        if (g_have_db == 1 && g_ndb > 1 && !(g_gps.valid && !g_gps.stale) && now - last_dbf >= 1000) {
            last_dbf = now;                     /* no GPS: the map in the middle of the screen */
            db_follow(g_cam.cx, g_cam.cy);
        }

        if (tiles_take_ready()) {
            g_dirty = 1;
            g_lab.valid = 0;                /* new cells: their labels too */
            g_cache_dirty = 1;
        }
        if (g_redraw_soon) { g_redraw_soon = 0; g_dirty = 1; }
        if (g_dirty && !(g_follow && g_gps.valid)) clamp_view();
        else if (g_dirty) clamp_zoom(&g_cam);

        if (plat_is_visible() && g_dirty) {
            render_stats_t rs;
            long long t0 = navlog_now_ms();
            double u0 = now_us(), u1;
            g_dirty = 0;
            pending = draw_frame(&rs);
            u1 = now_us();
            plat_swap();
            g_t_draw += u1 - u0;
            g_t_swap += now_us() - u1;
            g_draws_sum += rs.draws;
            frames_since++;
            ms_since += (double)(navlog_now_ms() - t0);

            pthread_mutex_lock(&g_cmx);
            g_stat.draws = rs.draws;
            g_stat.tiles = rs.tiles;
            g_stat.pending = pending;
            pthread_mutex_unlock(&g_cmx);
        } else if (!plat_is_visible()) {
            pending = 0;
        }

        pthread_mutex_lock(&g_cmx);
        g_stat.visible = plat_is_visible();
        g_stat.x = g_rect_x; g_stat.y = g_rect_y; g_stat.w = g_cam.w; g_stat.h = g_cam.h;
        bm_mg_to_geo(g_cam.cx, g_cam.cy, &g_stat.lat, &g_stat.lon);
        g_stat.zoom = cam_zoom(&g_cam);
        pthread_mutex_unlock(&g_cmx);

        if (g_log_windows_at && now >= g_log_windows_at) {
            g_log_windows_at = 0;
            plat_log_windows();       /* how the stack looks with our window shown */
        }
        if (plat_is_visible() && now - last_check >= 1000) {
            plat_check_window();
            last_check = now;
        }
        if (now - last_report >= 10000) {
            if (frames_since) {
                tiles_stats_t ts;
                tiles_get_stats(&ts);
                navlog("stats: %lu frames, %.1f ms/frame, z%.2f, %d cells on GPU (%.1f MB), %d loading, "
                       "%lu loads avg %.0f ms; labels %d full (%.1f ms) %d reused; gps %.0f km/h",
                       frames_since, ms_since / frames_since, cam_zoom(&g_cam), ts.gpu,
                       ts.gpu_bytes / 1048576.0, ts.queued + ts.loading, ts.loads,
                       ts.loads ? (double)ts.load_ms_total / ts.loads : 0.0,
                       g_lab_full, g_lab_full ? g_lab_ms_sum / g_lab_full : 0.0, g_lab_reused,
                       g_gps.valid ? g_gps.speed_kmh : -1.0);
                g_lab_full = g_lab_reused = 0;
                /* where the frame time goes: our drawing (cells / the rest:
                 * route, labels, car...) and the swap, which waits for the GPU */
                navlog("stats: frame = draw %.1f ms (cells %.1f) + swap %.1f ms, %ld draw calls, render thread busy %.0f%%, map texture drawn %d times",
                       g_t_draw / 1000.0 / frames_since, g_t_cells / 1000.0 / frames_since,
                       g_t_swap / 1000.0 / frames_since, g_draws_sum / (long)frames_since,
                       (g_t_draw + g_t_swap) / 1e4 / ((now - last_report) / 1000.0), g_cache_renders);
                {
                    smap_stats_t ms;
                    smap_stats(&ms);
                    navlog("stats: memory: cells %d (GPU %.1f MB, CPU %.1f MB, labels %.1f MB of %d MB), regions open %d (%.0f KB), read %lu blocks / %lu KB from the stick",
                           ts.total, ts.gpu_bytes / 1048576.0, ts.cpu_bytes / 1048576.0, ts.label_bytes / 1048576.0, g_cfg.cache_mb,
                           ms.open_regions, ms.dir_bytes / 1024.0, ms.reads, ms.read_kb);
                }
                g_cache_renders = 0;
                g_t_draw = g_t_cells = g_t_swap = 0;
                g_draws_sum = 0;
                pthread_mutex_lock(&g_nmx);
                if (g_route.npts && g_rpos.valid) {
                    int mi = route_next_maneuver(&g_route, g_rpos.along_m);
                    navlog("stats: route %.0f/%.0f m, %.0f m off, next %s in %.0f m",
                           g_rpos.along_m, g_route.length_m, g_rpos.off_m,
                           mi >= 0 ? k_mv_names[g_route.mv[mi].type] : "-",
                           mi >= 0 ? g_route.mv[mi].at_m - g_rpos.along_m : 0.0);
                }
                pthread_mutex_unlock(&g_nmx);
                g_lab_ms_sum = 0;
            }
            frames_since = 0;
            ms_since = 0;
            last_report = now;
        }
        if (now - last_save >= STATE_SAVE_MS) {
            /* a power cut (ignition off) may not let the page close cleanly */
            last_save = now;
            save_view_min(STATE_SAVE_MIN_M);
        }
        navlog_refresh();
    }
    navlog("quit requested");
    return 0;
}

void app_wait_quit(void)
{
    pthread_mutex_lock(&g_cmx);
    g_cmd.alive_ms = navlog_now_ms();
    pthread_mutex_unlock(&g_cmx);
    for (;;) {
        int q;
        pthread_mutex_lock(&g_cmx);
        q = g_cmd.quit || g_sig_quit ||
            (g_cfg.idle_quit_ms > 0 && navlog_now_ms() - g_cmd.alive_ms > g_cfg.idle_quit_ms);
        pthread_mutex_unlock(&g_cmx);
        if (q) break;
        usleep(200000);
        navlog_refresh();
    }
    navlog("quit requested (after failed init)");
}

void app_shutdown(void)
{
    int k;
    if (g_http_thread_ok) {
        http_request_stop();
        pthread_join(g_http_thread, NULL);
        g_http_thread_ok = 0;
    }
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    cluster_stop();                 /* clear guidance before stopping NS */
    voice_stop();                           /* the player gives the channel back */
    gps_stop();                     /* unsubscribe from the GPS broker */
    save_view();
    if (g_nav_th_ok) { pthread_join(g_nav_th, NULL); g_nav_th_ok = 0; }
    pthread_mutex_lock(&g_rjmx);
    g_job.quit = 1;
    pthread_cond_broadcast(&g_rjcv);
    pthread_mutex_unlock(&g_rjmx);
    if (g_route_th_ok) { pthread_join(g_route_th, NULL); g_route_th_ok = 0; }
    pthread_mutex_lock(&g_nmx);
    route_free(&g_route);
    free(g_rcam_along); free(g_rcam_idx);
    g_rcam_along = NULL; g_rcam_idx = NULL; g_nrcam = 0;
    pthread_mutex_unlock(&g_nmx);
    route_reset();
    for (k = 0; k < g_ndb; k++) navdb_close(&g_dbs[k]);
    g_ndb = 0;
    g_have_db = -1;
    /* Stop the tile worker before closing maps or label resources. */
    render_route_set(NULL, 0);
    tiles_release_gpu();
    tiles_shutdown();
    navdb_shutdown();
    smap_shutdown();
    text_shutdown();
    labels_shutdown();
    render_shutdown();
    plat_shutdown();
    navlog("==== syncosm stopped ====");
}
