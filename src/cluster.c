/*
 * Instrument-cluster guidance for SyncOSM.
 * Message layouts and Ford symbol codes adapted from EliAnt's
 * sync3-carplay-cluster (see https://github.com/eliant-code/sync3-carplay-cluster).
 * This implementation uses SyncOSM's route data and has no CarPlay dependency.
 */
#include "cluster.h"
#include "gps.h"
#include "navlog.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <stdarg.h>
#include <sys/time.h>
#include <sys/stat.h>

#ifdef __QNXNTO__
#include "ps_layout.h"
#endif

typedef struct {
    maneuver_t mv;
    double distance, remaining, seconds;
    char destination[128];
    int version, active, arrived;
} sample_t;

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static sample_t latest;
static int mode, state, running, stopping, done;
static pthread_t worker;
static int override_owned;
static uint8_t saved_status[16];

/* Independent of the general navigation log. Only the cluster worker writes
 * this file. Keep one previous generation on the USB volume. */
static FILE *trace_file;
static char trace_path[256];
static time_t trace_retry;

static void trace_close(void)
{
    if (trace_file) { fclose(trace_file); trace_file = NULL; }
    trace_retry = 0;
}

static void trace(const char *fmt, ...)
{
    static const char *roots[] = {
        "/fs/usb0/maps", "/fs/usb1/maps", "/fs/usb2/maps", "/fs/usb3/maps"
    };
    struct timeval tv;
    struct tm tmv;
    va_list ap;
    size_t i;
    if (!navlog_enabled()) { trace_close(); return; }
    if (!trace_file) {
        time_t now = time(NULL);
        if (now < trace_retry) return;
        trace_retry = now + 2;
        for (i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
            struct stat st;
            char old[264];
            if (stat(roots[i], &st) || !S_ISDIR(st.st_mode)) continue;
            snprintf(trace_path, sizeof(trace_path), "%s/syncosm-cluster.log", roots[i]);
            if (!stat(trace_path, &st) && st.st_size >= 4 * 1024 * 1024) {
                snprintf(old, sizeof(old), "%s.1", trace_path);
                remove(old);
                rename(trace_path, old);
            }
            trace_file = fopen(trace_path, "a");
            if (trace_file) break;
        }
        if (!trace_file) return;
    }
    gettimeofday(&tv, NULL);
    {
        time_t t = tv.tv_sec;
#ifdef _WIN32
        struct tm *value = localtime(&t);
        if (value) tmv = *value; else memset(&tmv, 0, sizeof(tmv));
#else
        localtime_r(&t, &tmv);
#endif
    }
    fprintf(trace_file, "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
            tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
            tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(tv.tv_usec / 1000));
    va_start(ap, fmt);
    vfprintf(trace_file, fmt, ap);
    va_end(ap);
    fputc('\n', trace_file);
    if (fflush(trace_file) || ferror(trace_file)) {
        fclose(trace_file); trace_file = NULL;
    } else if (ftell(trace_file) >= 4L * 1024L * 1024L) {
        fclose(trace_file); trace_file = NULL; trace_retry = 0;
    }
}

static void trace_message(const char *channel, uint32_t id, const void *payload,
                          size_t size, int rc)
{
    const uint8_t *p = payload;
    if (id == 0x5009 && size >= 40) {
        uint64_t d; uint32_t code, side; uint16_t display;
        memcpy(&d, p, 8); memcpy(&code, p + 16, 4); memcpy(&side, p + 28, 4);
        memcpy(&display, p + 34, 2);
        trace("%s id=0x%04x rc=%d distance=%llu m code=%u dir=0x%02x seg=%u exit=0x%02x kind=%u side=%u unit=%u display=%u",
              channel, id, rc, (unsigned long long)d, code, p[13], p[12], p[20], p[21], side, p[33], display);
    } else if (id == 0x500f && size >= 16) {
        uint32_t seconds; uint64_t distance;
        memcpy(&seconds, p, 4); memcpy(&distance, p + 8, 8);
        trace("%s id=0x%04x rc=%d remaining=%llu m seconds=%u",
              channel, id, rc, (unsigned long long)distance, seconds);
    } else if ((id == 0x500a || id == 0x5007) && size) {
        char name[257];
        size_t n = size < 256 ? size : 256;
        size_t i;
        memcpy(name, p, n); name[n] = 0;
        for (i = 0; name[i]; i++) if ((unsigned char)name[i] < 32) name[i] = ' ';
        trace("%s id=0x%04x rc=%d name=\"%s\"", channel, id, rc, name);
    } else if (id == 0x500b && size) {
        trace("%s id=0x%04x rc=%d active=%u", channel, id, rc, p[0]);
    } else {
        char hex[16 * 3 + 1];
        size_t i, n = size < 16 ? size : 16;
        for (i = 0; i < n; i++) snprintf(hex + i * 3, 4, "%02x ", p[i]);
        hex[n * 3] = 0;
        trace("%s id=0x%04x rc=%d size=%u bytes=%s", channel, id, rc, (unsigned)size, hex);
    }
}

static void u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t metres(double d)
{
    if (!isfinite(d) || d <= 0) return 0;
    if (d >= 4294967295.0) return UINT32_MAX;
    return (uint64_t)(d + 0.5);
}

/* Only the worker performs synchronous IPC. */
static int native_msg(uint32_t id, const void *payload, size_t size)
{
    static uint8_t msg[0x1a88];
    int rc;
    if (size > sizeof(msg) - 8) return -1;
    memset(msg, 0, sizeof(msg));
    u32(msg, id);
    memcpy(msg + 8, payload, size);
    rc = gps_ns_send("VS_CLUSTER_PROXY", "SYNCOSM", 0x5002, msg, sizeof(msg));
    trace_message("Ford cmd=0x5002", id, payload, size, rc);
    return rc;
}

static int nav_msg(int m, uint32_t id, const void *payload, size_t size)
{
    if (m == CLUSTER_FORD) return native_msg(id, payload, size);
    else {
        uint8_t msg[0x118];
        int rc;
        if (size > sizeof(msg) - 8) return -1;
        memset(msg, 0, sizeof(msg));
        u32(msg, id);
        memcpy(msg + 8, payload, size);
        rc = gps_ns_send("GAL Application", "GalManager", 0x3018, msg, sizeof(msg));
        trace_message("GAL cmd=0x3018", id, payload, size, rc);
        return rc;
    }
}

static int status_msg(int m, int active)
{
    uint8_t p[8] = {0};
    p[0] = active != 0;
    return nav_msg(m, 0x500b, p, sizeof(p));
}

/* Ford GalNavClusterSymbolInfo. Offsets here are relative to payload +8. */
static void symbol(uint8_t p[40], const maneuver_t *mv, double distance)
{
    uint32_t code = 0;
    uint8_t dir = 0;
    uint64_t d = metres(distance);
    memset(p, 0, 40);
    u64(p, d);
    p[12] = 1;
    switch (mv->type) {
    case MV_SLIGHT_LEFT:  code = 7; dir = 0x20; break;
    case MV_LEFT:         code = 6; dir = 0x40; break;
    case MV_SHARP_LEFT:   code = 5; dir = 0x60; break;
    case MV_SLIGHT_RIGHT: code = 1; dir = 0xf0; break;
    case MV_RIGHT:        code = 2; dir = 0xc0; break;
    case MV_SHARP_RIGHT:  code = 3; dir = 0xa0; break;
    case MV_UTURN:        code = 4; dir = 0xff; break;
    case MV_KEEP_LEFT:    code = 26; p[12] = 2; p[20] = 0x40; p[21] = 9; break;
    case MV_KEEP_RIGHT:   code = 27; p[12] = 2; p[20] = 0xc0; p[21] = 9; break;
    case MV_ROUNDABOUT: {
        /* The route's angle describes entry, so estimate the exit direction
         * from the exit number for a conventional four-arm roundabout. */
        int a = mv->exit_no > 0 ? (2 - mv->exit_no) * 90 : 0;
        int ccw = (-a % 360 + 360) % 360;
        int step = ((ccw + 22) / 45) % 8;
        if (step == 4) step = ccw > 180 ? 5 : 3;
        code = 20; dir = (uint8_t)(step << 5);
        break;
    }
    case MV_ARRIVE: code = 19; break;
    default: break;
    }
    p[13] = dir;
    u32(p + 16, code);
    /* Right-hand traffic. Ford close-up view uses unit 4, default is 5. */
    p[33] = d < 400 ? 4 : 5;
    {
        uint16_t display = (uint16_t)(d / 5);
        memcpy(p + 34, &display, 2);
    }
}

static void dest_distance(const sample_t *s)
{
    uint8_t p[16] = {0};
    uint32_t sec = (uint32_t)metres(s->seconds);
    memcpy(p, &sec, 4);
    u64(p + 8, metres(s->remaining));
    native_msg(0x500f, p, sizeof(p));
}

/* Read only layouts verified by the reference project. Unknown firmware is
 * deliberately left untouched. Never synthesize a restoration status. */
static int read_projection_status(uint8_t b[16])
{
#ifdef __QNXNTO__
    char line[512], path[80];
    int pid = 0, fd, ok;
    uint32_t address = ps_address();
    FILE *p;
    if (!address) {
        static int reported;
        if (!reported) {
            FILE *f = fopen(PS_PATH, "rb");
            reported = 1;
            if (f) {
                long size = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
                if (size > 0 && size <= 8 * 1024 * 1024) {
                    uint8_t *data = malloc((size_t)size);
                    if (data && !fseek(f, 0, SEEK_SET) &&
                        fread(data, 1, (size_t)size, f) == (size_t)size) {
                        navlog("cluster: unverified projection binary size=%ld cksum=%u symbol=0x%x",
                               size, ps_cksum(data, (size_t)size), ps_symbol(data, (size_t)size));
                        trace("unverified projection binary size=%ld cksum=%u symbol=0x%x",
                              size, ps_cksum(data, (size_t)size), ps_symbol(data, (size_t)size));
                    }
                    free(data);
                }
                fclose(f);
            }
        }
        return 0;
    }
    if (!(p = popen("pidin ar", "r"))) return 0;
    while (fgets(line, sizeof(line), p)) {
        if (strstr(line, "MM_ProjectionService") && sscanf(line, "%d", &pid) == 1) break;
        pid = 0;
    }
    pclose(p);
    if (pid <= 0) return 0;
    snprintf(path, sizeof(path), "/proc/%d/as", pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ok = lseek(fd, (off_t)address, SEEK_SET) == (off_t)address && read(fd, b, 16) == 16;
    close(fd);
    return ok && b[0] <= 1 && b[1] == 0 && b[2] == 0 && b[3] == 0 && b[4] <= 1;
#else
    (void)b;
    return 0;
#endif
}

static int projection_msg(const uint8_t b[16])
{
    int rc = gps_ns_send("VS_CLUSTER_PROXY", "ProjectionManager", 0x4005, b, 16);
    trace_message("Projection", 0x4005, b, 16, rc);
    return rc;
}

static int projection_enable(void)
{
    uint8_t aa[16] = {0};
    if (override_owned) return 1;
    if (!read_projection_status(saved_status)) {
        navlog("cluster: projection override unavailable for this firmware/status; GAL only");
        trace("projection override unavailable for this firmware/status; GAL only");
        return 0;
    }
    u32(aa, 1); aa[4] = 1; aa[5] = 1; u64(aa + 8, 0x0e3fa070ULL);
    if (!projection_msg(aa)) {
        override_owned = 1;
        navlog("cluster: temporary Android Auto navigation status sent");
        return 1;
    }
    navlog("cluster: projection override failed");
    trace("projection override failed");
    return 0;
}

static void set_state(int s)
{
    pthread_mutex_lock(&mx); state = s; pthread_mutex_unlock(&mx);
}

static void projection_restore(void)
{
    uint8_t current[16];
    if (!override_owned) return;
    /* Prefer SYNC's current state, including a disconnected phone. */
    if (!read_projection_status(current)) memcpy(current, saved_status, 16);
    if (!projection_msg(current)) override_owned = 0;
    else {
        navlog("cluster: projection restore failed");
        trace("projection restore failed");
    }
}

static void *run_cluster(void *unused)
{
    int active_mode = CLUSTER_OFF, last_version = -1, last_road = -1, last_requested = CLUSTER_OFF;
    int seen_version = -1, seen_pt = -1;
    time_t last_tick = 0, last_road_time = 0, last_projection = 0;
    time_t next_start = 0, next_clear = 0, next_restore = 0;
    (void)unused;
    for (;;) {
        sample_t s;
        int m, quit;
        time_t now = time(NULL);
        pthread_mutex_lock(&mx);
        s = latest; m = mode; quit = stopping;
        pthread_mutex_unlock(&mx);
        if (!navlog_enabled() && trace_file) trace_close();
        if (quit) m = CLUSTER_OFF;
        if (m != last_requested) {
            trace("mode %d -> %d", last_requested, m);
            last_requested = m;
        }
        if (active_mode != CLUSTER_OFF && (m != active_mode || !s.active)) {
            if (!quit && now < next_clear) { usleep(250000); continue; }
            if (s.arrived) {
                uint8_t p[264] = {0};
                snprintf((char *)p, 256, "%s", s.destination);
                status_msg(active_mode, 1);
                nav_msg(active_mode, 0x5007, p, sizeof(p));
            }
            if (status_msg(active_mode, 0)) {
                navlog("cluster: could not clear guidance");
                trace("could not clear guidance");
                next_clear = now + 5;
                if (!quit) { usleep(250000); continue; }
            }
            next_clear = 0;
            if (active_mode == CLUSTER_GAL) {
                uint8_t blank[256] = {0};
                nav_msg(active_mode, 0x500a, blank, sizeof(blank));
                { uint8_t p[8] = {0}; native_msg(0x500b, p, sizeof(p)); }
                projection_restore();
            }
            active_mode = CLUSTER_OFF;
            trace("guidance stopped");
            set_state(0);
            last_tick = last_road_time = last_projection = 0;
            last_version = -1; last_road = -1;
            seen_version = -1; seen_pt = -1;
        }
        if (override_owned && active_mode == CLUSTER_OFF && (quit || now >= next_restore)) {
            projection_restore();
            next_restore = now + 5;
        }
        if (quit) break;
        if (m != CLUSTER_OFF && s.active) {
            if (active_mode == CLUSTER_OFF && !override_owned && now >= next_start) {
                next_start = now + 5;
                if (!status_msg(m, 1)) {
                    active_mode = m;
                    set_state(1);
                    navlog("cluster: %s guidance started", m == CLUSTER_FORD ? "Ford" : "GAL");
                    trace("guidance started mode=%d route=%d", m, s.version);
                    if (m == CLUSTER_GAL) {
                        if (!projection_enable()) set_state(2);
                        last_projection = now;
                    }
                } else {
                    set_state(3);
                    trace("guidance start failed mode=%d", m);
                }
            }
            if (active_mode == m) {
                uint8_t p[40];
                int changed = last_version != s.version || last_road != s.mv.pt;
                if (seen_version != s.version || seen_pt != s.mv.pt) {
                    trace("maneuver route=%d point=%d type=%d exit=%d angle=%.1f distance=%.1f remaining=%.1f seconds=%.1f",
                          s.version, s.mv.pt, s.mv.type, s.mv.exit_no, s.mv.angle,
                          s.distance, s.remaining, s.seconds);
                    seen_version = s.version; seen_pt = s.mv.pt;
                }
                if (last_tick != now || changed) {
                    symbol(p, &s.mv, s.distance);
                    if (nav_msg(m, 0x5009, p, sizeof(p)))
                        navlog("cluster: symbol send failed");
                    dest_distance(&s);
                    last_tick = now;
                }
                if (changed || now - last_road_time >= 4) {
                    uint8_t road[256] = {0};
                    snprintf((char *)road, sizeof(road), "%s", s.mv.street);
                    if (!nav_msg(m, 0x500a, road, sizeof(road))) {
                        last_road = s.mv.pt; last_version = s.version; last_road_time = now;
                    }
                }
                if (m == CLUSTER_GAL && override_owned && now - last_projection >= 5) {
                    uint8_t aa[16] = {0};
                    u32(aa, 1); aa[4] = 1; aa[5] = 1; u64(aa + 8, 0x0e3fa070ULL);
                    projection_msg(aa); last_projection = now;
                }
            }
        }
        usleep(250000);
    }
    if (override_owned) navlog("cluster: projection status could not be restored");
    if (override_owned) trace("projection status could not be restored");
    trace_close();
    pthread_mutex_lock(&mx); done = 1; pthread_mutex_unlock(&mx);
    return NULL;
}

void cluster_start(int initial)
{
    pthread_mutex_lock(&mx);
    mode = initial >= 0 && initial <= CLUSTER_GAL ? initial : CLUSTER_OFF;
    stopping = done = 0;
    if (!running && pthread_create(&worker, NULL, run_cluster, NULL) == 0) running = 1;
    pthread_mutex_unlock(&mx);
}

void cluster_set_mode(int m)
{
    if (m < 0 || m > CLUSTER_GAL) return;
    pthread_mutex_lock(&mx);
    if (mode != m) state = 0;
    mode = m;
    pthread_mutex_unlock(&mx);
}

int cluster_mode(void)
{
    int m;
    pthread_mutex_lock(&mx); m = mode; pthread_mutex_unlock(&mx);
    return m;
}

int cluster_state(void)
{
    int s;
    pthread_mutex_lock(&mx); s = state; pthread_mutex_unlock(&mx);
    return s;
}

void cluster_publish(const maneuver_t *mv, double distance, double remaining,
                     double seconds, const char *destination, int version,
                     int active, int arrived)
{
    pthread_mutex_lock(&mx);
    if (mv) latest.mv = *mv;
    else memset(&latest.mv, 0, sizeof(latest.mv));
    latest.distance = distance; latest.remaining = remaining; latest.seconds = seconds;
    latest.version = version; latest.active = active; latest.arrived = arrived;
    snprintf(latest.destination, sizeof(latest.destination), "%s", destination ? destination : "");
    pthread_mutex_unlock(&mx);
}

void cluster_stop(void)
{
    int i, finished = 0;
    pthread_mutex_lock(&mx); stopping = 1; pthread_mutex_unlock(&mx);
    if (!running) return;
    for (i = 0; i < 40; i++) {
        pthread_mutex_lock(&mx); finished = done; pthread_mutex_unlock(&mx);
        if (finished) break;
        usleep(50000);
    }
    if (finished) { pthread_join(worker, NULL); running = 0; }
    else navlog("cluster: IPC still blocked at shutdown");
}
