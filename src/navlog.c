/*
 * navlog.c -- <usb>/maps/syncosm.log, line buffered, shared by all threads.
 * Off unless syncosm.cfg says log = 1; lines written before the config is
 * read are kept in memory and written (or dropped) once it is known.
 */

#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdarg.h>
#include <time.h>
#include <pthread.h>
#include <sys/time.h>
#include <sys/stat.h>

#define NAVLOG_NAME "syncosm.log"
#define NAVLOG_MAX  (4L * 1024L * 1024L)
#define EARLY_MAX   16384

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_file;
static char  g_path[256];
static int   g_enabled = -1;            /* -1: not decided yet (config not read) */
static int   g_stderr;
static const char *g_tag = "syncosm";
static long long g_checked = -100000;
static char  g_early[EARLY_MAX];        /* lines before the decision */
static size_t g_early_n;

/* Monotonic: the head unit sets its clock from GPS while running, and a jump
 * of the wall clock must not break timeouts or the car animation. Only
 * differences of these values are used (log lines print the wall clock). */
long long navlog_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    }
}

int navlog_enabled(void) { return g_enabled == 1; }
const char *navlog_path(void) { return g_path; }

static FILE *open_in(const char *dir)
{
    char path[256], old[264];
    struct stat st;
    FILE *f;

    if (!dir || !*dir) return NULL;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return NULL;
    snprintf(path, sizeof(path), "%s/%s", dir, NAVLOG_NAME);
    if (stat(path, &st) == 0 && st.st_size > NAVLOG_MAX) {
        snprintf(old, sizeof(old), "%s.1", path);
        remove(old);
        rename(path, old);
    }
    f = fopen(path, "a");
    if (f) snprintf(g_path, sizeof(g_path), "%s", path);
    return f;
}

/* caller holds g_mx: (re)open the file when logging is on */
static void refresh_locked(int force)
{
    long long now = navlog_now_ms();
    if (g_enabled != 1 || g_file) return;
    if (!force && now - g_checked < 1000) return;
    g_checked = now;
    {
        /* next to the maps: <usb>/maps/syncosm.log */
        static const char *roots[] = { "/fs/usb0/maps", "/fs/usb1/maps", "/fs/usb2/maps", "/fs/usb3/maps", "/fs/tmpfs" };
        size_t i;

        for (i = 0; !g_file && i < sizeof(roots) / sizeof(roots[0]); i++)
            g_file = open_in(roots[i]);
        if (g_file) setvbuf(g_file, NULL, _IOLBF, 0);
    }
}

void navlog_init(const char *tag)
{
    const char *err = getenv("SYNCOSM_STDERR");
    g_stderr = err && !strcmp(err, "1");
    if (tag && *tag) g_tag = tag;
}

void navlog_set_enabled(int on)
{
    pthread_mutex_lock(&g_mx);
    g_enabled = on ? 1 : 0;
    if (on) {
        refresh_locked(1);
        if (g_file && g_early_n) fwrite(g_early, 1, g_early_n, g_file);
    } else if (g_file) {
        fclose(g_file);
        g_file = NULL;
        g_path[0] = '\0';
    }
    g_early_n = 0;
    pthread_mutex_unlock(&g_mx);
}

void navlog_refresh(void)
{
    pthread_mutex_lock(&g_mx);
    refresh_locked(0);
    pthread_mutex_unlock(&g_mx);
}

void navlog(const char *fmt, ...)
{
    char line[1024];
    char stamp[40];
    struct timeval tv;
    struct tm tmv;
    time_t t;
    va_list ap;
    int n;

    if (g_enabled == 0 && !g_stderr) return;

    gettimeofday(&tv, NULL);
    t = tv.tv_sec;
    localtime_r(&t, &tmv);
    snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(tv.tv_usec / 1000));

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) return;

    pthread_mutex_lock(&g_mx);
    if (g_enabled < 0) {                /* keep until the config says on or off */
        int k = snprintf(g_early + g_early_n, EARLY_MAX - g_early_n, "%s %s[%d] %s\n", stamp, g_tag, (int)getpid(), line);
        if (k > 0 && g_early_n + (size_t)k < EARLY_MAX) g_early_n += (size_t)k;
    } else if (g_file && g_enabled) {
        fprintf(g_file, "%s %s[%d] %s\n", stamp, g_tag, (int)getpid(), line);
        if (ferror(g_file)) {           /* stick pulled out: reopen later */
            fclose(g_file);
            g_file = NULL;
            g_path[0] = '\0';
        }
    }
    if (g_stderr) fprintf(stderr, "%s %s %s\n", stamp, g_tag, line);
    pthread_mutex_unlock(&g_mx);
}
