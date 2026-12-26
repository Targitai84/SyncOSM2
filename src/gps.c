/*
 * gps.c -- car position inside syncosm.
 *
 * NAV source (the car), path confirmed by GPS Reader on 2026-10-29:
 *   OpenReceiver(QUEUE)                       our receive queue (libNS_MessageQueue)
 *   McOpenSender("NS_NPPService")             the notification broker
 *   NPSubscribeToNotification(h, QUEUE, N)    broker starts sending N to QUEUE
 *   ReceiveMessage(rx, 4096, buf)             blocking, in our own thread
 *   NPUnsubscribeFromNotification(h, QUEUE, N) on exit, so the broker stops
 *
 * Safety (same rules as F-Dash canreader):
 *   - unsubscribe once BEFORE subscribing: clears what a killed run left;
 *   - unsubscribe on quit, SIGTERM/SIGINT/SIGHUP (app.c) and, as a last
 *     resort, from the crash handler (gps_emergency_stop);
 *   - the libraries are loaded with dlopen: if they are missing or refuse to
 *     load, syncosm still draws the map, only the car arrow is absent;
 *   - read only: nothing is ever sent to NAV except (un)subscribe.
 *
 * Message (308 bytes): 136-byte envelope, notification name at 0x94, then the
 * 96-byte struct _NAV_LOCdata at the end:
 *   +0 f64 lat   +8 f64 lon   +48 f64 heading   +56 f32 error m?
 *   +64 u32 fix type?   +72 u32 tick ms   +84 u32 not converged?
 */

#include "gps.h"
#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>

#define QUEUE_NAME   "SYNCOSM_GPS"
#define NAV_NTFY     "NAV/NTFY_NavLocData"
#define NAV_LOC_SIZE 96
#define RX_BUF_SIZE  4096          /* mq msgsize of OpenReceiver queues is 4095 */
#define WAKE_CMD     0x4E47u       /* "NG": our own wake-up message on quit */

/* ------------------------------------------------------------------------- *
 *  PAS application symbols. libNS_FrameworkUnified.so expects to live in a
 *  PAS framework app and resolves these against the executable. Build.bat exports the required symbols via syncosm_exports.list. g_PasLogParams is zeroed: every log zone
 *  off, the library never logs on our behalf. We never run the PAS
 *  dispatcher, so none of the callbacks is called.
 * ------------------------------------------------------------------------- */
char g_PasLogParams[12120];
char g_PasVersion[48];

int PasOnInitialization(void *)     __asm__("_Z19PasOnInitializationPv");
int PasOnStart(void *)              __asm__("_Z10PasOnStartPv");
int PasOnStop(void *)               __asm__("_Z9PasOnStopPv");
int PasOnDestroy(void *)            __asm__("_Z12PasOnDestroyPv");
int PasOnDebugDump(void *)          __asm__("_Z14PasOnDebugDumpPv");
int PasSSFrameworkInterface(void *) __asm__("_Z23PasSSFrameworkInterfacePv");
int PasCreateStateMachine(void *)   __asm__("_Z21PasCreateStateMachinePv");

int PasOnInitialization(void *p)     { (void)p; return 0; }
int PasOnStart(void *p)              { (void)p; return 0; }
int PasOnStop(void *p)               { (void)p; return 0; }
int PasOnDestroy(void *p)            { (void)p; return 0; }
int PasOnDebugDump(void *p)          { (void)p; return 0; }
int PasSSFrameworkInterface(void *p) { (void)p; return 0; }
int PasCreateStateMachine(void *p)   { (void)p; return 0; }

/* ------------------------------------------------------------------------- */

typedef void *(*fn_open_t)(const char *);
typedef int   (*fn_recv_t)(void *, int, void *);
typedef int   (*fn_close_t)(void *);
typedef int   (*fn_np_t)(void *, const char *, const char *);
typedef int   (*fn_send_t)(void *, const char *, unsigned, unsigned, const void *);

static struct {
    fn_open_t  OpenReceiver, McOpenSender;
    fn_recv_t  ReceiveMessage;
    fn_close_t CloseReceiver, McClose;
    fn_np_t    NPSubscribe, NPUnsubscribe;
    fn_send_t  McSend;
} ns;

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static gps_t           g_st;             /* written by the reader, copied by gps_poll */
static unsigned        g_tick;
static unsigned long   g_polled;         /* count the render loop has seen */

static int             g_mode;           /* 0 off, 1 NAV, 2 file */
static long long       g_start_ms;       /* when gps_start ran */
static char            g_file[160];
static void           *g_rx, *g_npp;
static volatile int    g_subscribed;
static int             g_stop, g_thread_done;  /* protected by g_mx */
static pthread_mutex_t g_ctl_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_th;
static int             g_have_thread;
static unsigned long   g_other;

/* Serialize start, stop and polling. The reader only takes g_mx. */
static int reader_flag(int done)
{
    int v;
    pthread_mutex_lock(&g_mx);
    v = done ? g_thread_done : g_stop;
    pthread_mutex_unlock(&g_mx);
    return v;
}

static unsigned long position_count(void)
{
    unsigned long n;
    pthread_mutex_lock(&g_mx);
    n = g_st.count;
    pthread_mutex_unlock(&g_mx);
    return n;
}

static void set_phase(const char *p)
{
    pthread_mutex_lock(&g_mx);
    snprintf(g_st.phase, sizeof(g_st.phase), "%s", p);
    pthread_mutex_unlock(&g_mx);
}

static double   rd_f64(const unsigned char *p) { double d; memcpy(&d, p, 8); return d; }
static float    rd_f32(const unsigned char *p) { float f;  memcpy(&f, p, 4); return f; }
static unsigned rd_u32(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static int memfind(const unsigned char *h, int n, const char *needle)
{
    int k = (int)strlen(needle), i;
    for (i = 0; i + k <= n; i++) if (!memcmp(h + i, needle, (size_t)k)) return i;
    return -1;
}

/* one NAV_LOCdata record -> g_st */
static void decode(const unsigned char *d)
{
    double   lat = rd_f64(d), lon = rd_f64(d + 8);
    unsigned tick = rd_u32(d + 72);

    if (!(lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0) || (lat == 0.0 && lon == 0.0))
        return;
    pthread_mutex_lock(&g_mx);
    /* NAV sends no speed we know of: from consecutive points */
    if (g_st.count > 0 && tick > g_tick && tick - g_tick < 10000) {
        double dy = (lat - g_st.lat) * 111320.0;
        double dx = (lon - g_st.lon) * 111320.0 * cos(lat * M_PI / 180.0);
        g_st.speed_kmh = sqrt(dx * dx + dy * dy) / ((tick - g_tick) / 1000.0) * 3.6;
    }
    g_tick = tick;
    g_st.lat = lat;
    g_st.lon = lon;
    g_st.heading = rd_f64(d + 48);
    g_st.err_m = rd_f32(d + 56);
    g_st.fix = (int)rd_u32(d + 64);
    {   /* the receiver's state: logged when it changes (a head unit that lost
         * its fix keeps sending the last position; this shows when and how) */
        static int pfix = -1;
        static unsigned pconv = 0xFFFFFFFFu;
        static double plat, plon;
        static unsigned same;
        unsigned conv = rd_u32(d + 84);
        same = lat == plat && lon == plon ? same + 1 : 0;
        if (g_st.fix != pfix || conv != pconv)
            navlog("gps: fix type %d, flag+84 %u, error %.0f m, %.6f %.6f", g_st.fix, conv, g_st.err_m, lat, lon);
        if (same == 120) navlog("gps: the same position for 2 minutes (fix type %d, error %.0f m)", g_st.fix, g_st.err_m);
        pfix = g_st.fix; pconv = conv; plat = lat; plon = lon;
    }
    g_st.count++;
    g_st.seen_ms = navlog_now_ms();
    g_st.valid = 1;
    snprintf(g_st.phase, sizeof(g_st.phase), "receiving");
    pthread_mutex_unlock(&g_mx);
}

static void *reader_thread(void *arg)
{
    static unsigned char buf[RX_BUF_SIZE];
    int last_errno = 0;
    (void)arg;
    while (!reader_flag(0)) {
        int n = ns.ReceiveMessage(g_rx, (int)sizeof(buf), buf);
        if (reader_flag(0)) break;
        if (n >= 212 + NAV_LOC_SIZE && memfind(buf, 212, NAV_NTFY) >= 0) {
            decode(buf + n - NAV_LOC_SIZE);
            if (position_count() == 1) navlog("gps: first NAV message (%d bytes)", n);
        } else if (n > 0) {
            if (++g_other <= 3) navlog("gps: unexpected message, %d bytes", n);
        } else {
            if (n < 0 && errno != last_errno && errno != EINTR) {
                last_errno = errno;
                navlog("gps: ReceiveMessage failed: %s (errno %d)", strerror(errno), errno);
            }
            usleep(100 * 1000);
        }
    }
    pthread_mutex_lock(&g_mx);
    g_thread_done = 1;
    pthread_mutex_unlock(&g_mx);
    return NULL;
}

static void *open_lib(const char *name)
{
    static const char *dirs[] = { "", "/fs/mp/apps/usr/lib/", "/apps/usr/lib/", "/fs/mp/usr/lib/", "/usr/lib/" };
    char path[128];
    void *h;
    size_t i;
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", dirs[i], name);
        h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            navlog("gps: loaded %s", path);
            return h;
        }
    }
    navlog("gps: cannot load %s: %s", name, dlerror());
    return NULL;
}

#define SYM(lib, var, type, name) \
    do { ns.var = (type)dlsym(lib, name); if (!ns.var) { navlog("gps: %s missing", name); ok = 0; } } while (0)

static int load_ns(void)
{
    void *mq, *fw;
    int ok = 1;
    mq = open_lib("libNS_MessageQueue.so");
    if (!mq) return -1;
    fw = open_lib("libNS_FrameworkUnified.so");
    if (!fw) return -1;
    SYM(mq, OpenReceiver,   fn_open_t,  "OpenReceiver");
    SYM(mq, ReceiveMessage, fn_recv_t,  "ReceiveMessage");
    SYM(fw, McOpenSender,   fn_open_t,  "McOpenSender");
    SYM(fw, McClose,        fn_close_t, "McClose");
    SYM(fw, NPSubscribe,    fn_np_t,    "NPSubscribeToNotification");
    SYM(fw, NPUnsubscribe,  fn_np_t,    "NPUnsubscribeFromNotification");
    ns.CloseReceiver = (fn_close_t)dlsym(mq, "CloseReceiver");     /* optional */
    ns.McSend        = (fn_send_t)dlsym(fw, "McSend");             /* optional: wake-up */
    return ok ? 0 : -1;
}

static void start_nav(void)
{
    int rc;
    if (load_ns() != 0) {
        set_phase("no NS libraries");
        return;
    }
    g_rx = ns.OpenReceiver(QUEUE_NAME);                 /* must exist before we subscribe */
    if (!g_rx) {
        navlog("gps: OpenReceiver(%s) failed errno %d", QUEUE_NAME, errno);
        set_phase("queue failed");
        return;
    }
    g_npp = ns.McOpenSender("NS_NPPService");
    if (!g_npp) {
        navlog("gps: McOpenSender(NS_NPPService) failed");
        set_phase("broker unavailable");
        return;
    }
    /* a syncosm killed with -9 could not unsubscribe: clear that first */
    rc = ns.NPUnsubscribe(g_npp, QUEUE_NAME, NAV_NTFY);
    navlog("gps: clean-start unsubscribe rc=%d", rc);

    pthread_mutex_lock(&g_mx);
    g_stop = 0;
    g_thread_done = 0;
    pthread_mutex_unlock(&g_mx);
    if (pthread_create(&g_th, NULL, reader_thread, NULL) != 0) {
        navlog("gps: cannot start reader thread");
        set_phase("thread failed");
        return;
    }
    g_have_thread = 1;
    rc = ns.NPSubscribe(g_npp, QUEUE_NAME, NAV_NTFY);
    navlog("gps: subscribe %s -> queue %s rc=%d (0 == OK)", NAV_NTFY, QUEUE_NAME, rc);
    if (rc == 0) {
        g_subscribed = 1;
        set_phase("subscribed");
    } else {
        set_phase("subscribe failed");
    }
}

static void gps_start_locked(const char *file)
{
    pthread_mutex_lock(&g_mx);
    memset(&g_st, 0, sizeof(g_st));
    g_st.speed_kmh = -1.0;
    pthread_mutex_unlock(&g_mx);
    g_polled = 0;
    if (file && *file) {
        g_mode = 2;
        snprintf(g_file, sizeof(g_file), "%s", file);
        snprintf(g_st.phase, sizeof(g_st.phase), "file");
        navlog("gps: test source %s (gps_file)", g_file);
        return;
    }
    g_mode = 1;
    g_start_ms = navlog_now_ms();
    snprintf(g_st.phase, sizeof(g_st.phase), "starting");
    start_nav();
}



void gps_start(const char *file)
{
    pthread_mutex_lock(&g_ctl_mx);
    gps_start_locked(file);
    pthread_mutex_unlock(&g_ctl_mx);
}

/* --------------------------------------------------------------- file mode */

static int jnum(const char *js, const char *key, double *v)
{
    char pat[40];
    const char *p;
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(js, pat);
    if (!p) return 0;
    *v = strtod(p + strlen(pat), NULL);
    return 1;
}

static void read_file(void)
{
    char buf[2048];
    FILE *f = fopen(g_file, "r");
    size_t n;
    double count = 0, lat, lon, v;
    if (!f) {
        set_phase("no file");
        return;
    }
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    if (!(jnum(buf, "count", &count) && count > 0 && jnum(buf, "lat", &lat) && jnum(buf, "lon", &lon)) ||
        (lat == 0.0 && lon == 0.0))
        return;
    pthread_mutex_lock(&g_mx);
    if ((unsigned long)count != g_st.count || !g_st.valid) {
        g_st.count = (unsigned long)count;
        g_st.lat = lat;
        g_st.lon = lon;
        if (jnum(buf, "heading", &v)) g_st.heading = v;
        g_st.speed_kmh = jnum(buf, "speed_kmh", &v) ? v : -1.0;
        g_st.fix = jnum(buf, "fix", &v) ? (int)v : 0;
        g_st.err_m = jnum(buf, "err_m", &v) ? v : 0.0;
        g_st.seen_ms = navlog_now_ms();
        g_st.valid = 1;
        snprintf(g_st.phase, sizeof(g_st.phase), "file");
    }
    pthread_mutex_unlock(&g_mx);
}

/* ------------------------------------------------------------------------- */

/* Caller holds g_ctl_mx. Reading a snapshot does not consume a new fix. */
static void gps_snapshot_locked(gps_t *g, long long now)
{
    if (g_mode == 2) read_file();
    pthread_mutex_lock(&g_mx);
    *g = g_st;
    pthread_mutex_unlock(&g_mx);
    g->stale = !g->valid || now - g->seen_ms > GPS_STALE_MS;
}

void gps_snapshot(gps_t *g, long long now)
{
    pthread_mutex_lock(&g_ctl_mx);
    gps_snapshot_locked(g, now);
    pthread_mutex_unlock(&g_ctl_mx);
}

int gps_poll(gps_t *g, long long now)
{
    int fresh, mode;
    pthread_mutex_lock(&g_ctl_mx);
    mode = g_mode;
    gps_snapshot_locked(g, now);
    if (mode == 1 && g_subscribed && g_npp) {
        /* nothing from NAV for 20 s (NAV_Manager restarted?): subscribe again */
        static long long last_try;
        long long now_ms = navlog_now_ms(), last = g->valid ? g->seen_ms : g_start_ms;
        if (now_ms - last > 20000 && now_ms - last_try > 20000) {
            int r1, r2;
            last_try = now_ms;
            r1 = ns.NPUnsubscribe(g_npp, QUEUE_NAME, NAV_NTFY);
            r2 = ns.NPSubscribe(g_npp, QUEUE_NAME, NAV_NTFY);
            navlog("gps: nothing from NAV for %lld s - subscribed again (rc %d/%d)", (now_ms - last) / 1000, r1, r2);
        }
    }
    fresh = g->valid && g->count != g_polled;
    g_polled = g->count;
    pthread_mutex_unlock(&g_ctl_mx);
    return fresh;
}

int gps_ns_send(const char *queue, const char *source, unsigned cmd, const void *data, unsigned len)
{
    void *h;
    int rc;
    if (!ns.McOpenSender || !ns.McSend) return -100;
    if (!(h = ns.McOpenSender(queue))) return -101;
    rc = ns.McSend(h, source ? source : QUEUE_NAME, cmd, len, data);
    if (ns.McClose) ns.McClose(h);
    return rc;
}

void gps_emergency_stop(void)
{
    if (g_subscribed && g_npp && ns.NPUnsubscribe) {
        g_subscribed = 0;
        ns.NPUnsubscribe(g_npp, QUEUE_NAME, NAV_NTFY);
    }
}

static void gps_stop_locked(void)
{
    int i;
    if (g_mode != 1) { g_mode = 0; return; }
    g_mode = 0;
    pthread_mutex_lock(&g_mx);
    g_stop = 1;
    pthread_mutex_unlock(&g_mx);
    if (g_subscribed) {
        g_subscribed = 0;
        navlog("gps: unsubscribe rc=%d", ns.NPUnsubscribe(g_npp, QUEUE_NAME, NAV_NTFY));
    }
    if (g_have_thread) {
        /* the reader sits in a blocking ReceiveMessage: send ourselves one
         * message so it wakes up, sees g_stop and leaves */
        if (ns.McSend && ns.McOpenSender && !reader_flag(1)) {
            void *self = ns.McOpenSender(QUEUE_NAME);
            if (self) {
                ns.McSend(self, QUEUE_NAME, WAKE_CMD, 0, NULL);
                if (ns.McClose) ns.McClose(self);
            }
        }
        for (i = 0; i < 20 && !reader_flag(1); i++) usleep(50 * 1000);
        if (reader_flag(1)) {
            pthread_join(g_th, NULL);
            if (g_rx && ns.CloseReceiver) ns.CloseReceiver(g_rx);
            g_rx = NULL;
        } else {
            navlog("gps: reader thread still blocked - leaving it to process exit");
        }
        g_have_thread = 0;
    } else if (g_rx && ns.CloseReceiver) {
        /* OpenReceiver may have succeeded before a later startup failure. */
        ns.CloseReceiver(g_rx);
        g_rx = NULL;
    }
    if (g_npp && ns.McClose) ns.McClose(g_npp);
    g_npp = NULL;
    set_phase("stopped");
    navlog("gps: stopped (%lu positions)", position_count());
}

void gps_stop(void)
{
    pthread_mutex_lock(&g_ctl_mx);
    gps_stop_locked();
    pthread_mutex_unlock(&g_ctl_mx);
}
