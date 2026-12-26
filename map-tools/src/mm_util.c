/* mapmaker: memory, buffers, the string pool, projection */
#include "mm.h"
#include <stdarg.h>

opts_t g_opt;

void die(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "\nmapmaker: ERROR: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    mm_logf("fatal error (see stderr above)");
    exit(1);
}

/* ------------------------------------------------------------ big arrays
 *
 * A big map (a country of several GB of .osm.pbf) needs more memory than
 * the computer has. With temp files on (-tmp, or by itself for big input),
 * every allocation of BIG_MIN bytes or more lives in a temp file mapped into
 * memory: the system keeps in RAM what is being used and writes the rest to
 * the disk, instead of the build dying with "out of memory". The files are
 * deleted when the array is freed or the program ends. Same result, slower. */

#ifdef _WIN32
typedef void *HANDLE;
__declspec(dllimport) HANDLE __stdcall CreateFileA(const char *, unsigned long, unsigned long, void *, unsigned long, unsigned long, HANDLE);
__declspec(dllimport) HANDLE __stdcall CreateFileMappingA(HANDLE, void *, unsigned long, unsigned long, unsigned long, const char *);
__declspec(dllimport) void *__stdcall MapViewOfFile(HANDLE, unsigned long, unsigned long, unsigned long, size_t);
__declspec(dllimport) int __stdcall UnmapViewOfFile(const void *);
__declspec(dllimport) int __stdcall CloseHandle(HANDLE);
__declspec(dllimport) unsigned long __stdcall GetLastError(void);
__declspec(dllimport) size_t _msize(void *);
#define usable_size(p) _msize(p)
#else
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <malloc.h>
#define usable_size(p) malloc_usable_size(p)
#endif

#define BIG_MAX 512
typedef struct {
    void  *p;
    size_t size;
#ifdef _WIN32
    HANDLE f, m;
#else
    int    fd;
#endif
} big_t;
static big_t  g_big[BIG_MAX];
static int    g_nbig, g_big_on, g_big_seq;
static size_t g_big_min = (size_t)64 << 20, g_big_bytes, g_big_peak;
static char   g_big_dir[512];
static mm_mutex_t g_big_mu;

void tmp_files_on(const char *dir)
{
    const char *e = getenv("MM_TMP_MIN_KB");            /* tests: smaller arrays too */
    snprintf(g_big_dir, sizeof(g_big_dir), "%s", dir && dir[0] ? dir : ".");
    if (e && atoi(e) > 0) g_big_min = (size_t)atoi(e) << 10;
    mm_mutex_init(&g_big_mu);
    g_big_on = 1;
    printf("      temp files in %s for arrays of %.0f MB and more\n", g_big_dir, g_big_min / 1048576.0);
}
size_t tmp_files_peak(void) { return g_big_peak; }
size_t tmp_files_current(void)
{
    size_t r = 0;
    if (!g_big_on) return 0;
    mm_mutex_lock(&g_big_mu);
    r = g_big_bytes;
    mm_mutex_unlock(&g_big_mu);
    return r;
}

/* ------------------------------------------------------------ diagnostic log
 * One timestamped line per milestone, flushed immediately, so the log shows
 * exactly where a long build is and how long each phase took even if the
 * process is killed. Temporary diagnostic aid: remove once the build is fast. */
static FILE *g_logf;
static mm_mutex_t g_log_mu;
static double g_log_t0;

void mm_log_open(const char *path)
{
    if (g_logf || !path) return;
    mm_mutex_init(&g_log_mu);
    g_log_t0 = now_s();
    g_logf = fopen(path, "w");
    if (!g_logf) fprintf(stderr, "mapmaker: cannot open log file %s\n", path);
}

void mm_logf(const char *fmt, ...)
{
    char buf[3072];
    va_list ap;
    if (!g_logf) return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    mm_mutex_lock(&g_log_mu);
    fprintf(g_logf, "[+%9.1fs] %s\n", now_s() - g_log_t0, buf);
    fflush(g_logf);
    mm_mutex_unlock(&g_log_mu);
}

void mm_log_close(void)
{
    if (!g_logf) return;
    mm_logf("log closed");
    fclose(g_logf);
    g_logf = NULL;
}

static big_t *big_find(const void *p)
{
    int i;
    if (!p) return NULL;
    for (i = 0; i < g_nbig; i++) if (g_big[i].p == p) return &g_big[i];
    return NULL;
}

/* (re)map b to n bytes; the contents stay (they are in the file) */
static int big_map(big_t *b, size_t n)
{
#ifdef _WIN32
    if (b->p) UnmapViewOfFile(b->p);
    if (b->m) CloseHandle(b->m);
    b->p = NULL;
    b->m = CreateFileMappingA(b->f, NULL, 0x04 /* PAGE_READWRITE */, (unsigned long)((uint64_t)n >> 32), (unsigned long)n, NULL);
    if (!b->m) return -1;
    b->p = MapViewOfFile(b->m, 0x0002 | 0x0004 /* FILE_MAP_WRITE | READ */, 0, 0, n);
    if (!b->p) { CloseHandle(b->m); b->m = NULL; return -1; }
#else
    if (b->p) munmap(b->p, b->size);
    b->p = NULL;
    if (ftruncate(b->fd, (off_t)n) != 0) return -1;
    b->p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
    if (b->p == MAP_FAILED) { b->p = NULL; return -1; }
#endif
    g_big_bytes += n - b->size;
    if (g_big_bytes > g_big_peak) g_big_peak = g_big_bytes;
    b->size = n;
    return 0;
}

static void *big_new(size_t n)                   /* zero filled */
{
    char path[640];
    big_t *b;
    if (g_nbig >= BIG_MAX) return NULL;
    b = &g_big[g_nbig];
    memset(b, 0, sizeof(*b));
    snprintf(path, sizeof(path), "%s/mm_tmp_%d_%d.bin", g_big_dir, (int)(now_s() * 1000) & 0xFFFF, g_big_seq++);
#ifdef _WIN32
    b->f = CreateFileA(path, 0xC0000000u /* GENERIC_READ|WRITE */, 0, NULL, 2 /* CREATE_ALWAYS */,
                       0x100 | 0x04000000 /* TEMPORARY | DELETE_ON_CLOSE */, NULL);
    if (b->f == (HANDLE)(intptr_t)-1) return NULL;
#else
    b->fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (b->fd < 0) return NULL;
    unlink(path);                                /* gone when closed */
#endif
    if (big_map(b, n) != 0) {
#ifdef _WIN32
        CloseHandle(b->f);
#else
        close(b->fd);
#endif
        return NULL;
    }
    g_nbig++;
    return b->p;
}

static void big_free(big_t *b)
{
#ifdef _WIN32
    UnmapViewOfFile(b->p); CloseHandle(b->m); CloseHandle(b->f);
#else
    munmap(b->p, b->size); close(b->fd);
#endif
    g_big_bytes -= b->size;
    *b = g_big[--g_nbig];
}

void *xmalloc(size_t n)
{
    void *p = NULL;
    if (g_big_on && n >= g_big_min) {
        mm_mutex_lock(&g_big_mu);
        p = big_new(n);
        mm_mutex_unlock(&g_big_mu);
    }
    if (!p) p = malloc(n ? n : 1);
    if (!p) die("out of memory (%.0f MB)", n / 1048576.0);
    return p;
}
void *xcalloc(size_t n, size_t s)
{
    void *p = NULL;
    if (g_big_on && (double)n * s >= (double)g_big_min) {
        mm_mutex_lock(&g_big_mu);
        p = big_new(n * s);
        mm_mutex_unlock(&g_big_mu);
    }
    if (!p) p = calloc(n ? n : 1, s ? s : 1);
    if (!p) die("out of memory (%.0f MB)", (double)n * s / 1048576.0);
    return p;
}
void *xrealloc(void *p, size_t n)
{
    if (g_big_on) {
        big_t *b;
        mm_mutex_lock(&g_big_mu);
        b = g_nbig ? big_find(p) : NULL;
        if (b) {
            void *rp;
            if (n > b->size && big_map(b, n) != 0) {
                mm_mutex_unlock(&g_big_mu);
                die("out of disk space for temp files (%.0f MB)", n / 1048576.0);
            }
            rp = b->p;
            mm_mutex_unlock(&g_big_mu);
            return rp;
        }
        if (n >= g_big_min) {                    /* grows into a temp file */
            void *q = big_new(n);
            mm_mutex_unlock(&g_big_mu);
            if (q) {
                if (p) { size_t o = usable_size(p); memcpy(q, p, o < n ? o : n); free(p); }
                return q;
            }
        } else {
            mm_mutex_unlock(&g_big_mu);
        }
    }
    p = realloc(p, n ? n : 1);
    if (!p) die("out of memory (%.0f MB)", n / 1048576.0);
    return p;
}
void xfree(void *p)
{
    if (g_big_on && p) {
        big_t *b;
        mm_mutex_lock(&g_big_mu);
        b = g_nbig ? big_find(p) : NULL;
        if (b) {
            big_free(b);
            mm_mutex_unlock(&g_big_mu);
            return;
        }
        mm_mutex_unlock(&g_big_mu);
    }
    free(p);
}
char *xstrdup(const char *s) { size_t n = strlen(s) + 1; char *d = (char *)xmalloc(n); memcpy(d, s, n); return d; }

/* wall-clock seconds with sub-second resolution (used for phase timings) */
#if defined(_WIN32) && defined(MAPMAKER_MINGW)
__declspec(dllimport) int __stdcall QueryPerformanceCounter(int64_t *);
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(int64_t *);
double now_s(void)
{
    static int64_t freq;
    int64_t c;
    if (!freq) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return freq ? (double)c / (double)freq : (double)time(NULL);
}
#elif !defined(_WIN32)
double now_s(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    return (double)time(NULL);
}
#else
double now_s(void) { return clock_s(); }
#endif

/* ------------------------------------------------------------ diagnostic counters */

mm_count_t g_mc;
static mm_count_t g_mc_snap;

void mm_count_snap(void) { g_mc_snap = g_mc; }

void mm_count_log(const char *what, double t0, const char *detail)
{
    mm_count_t d;
    double dt = now_s() - t0;
    d.node_xy_calls = g_mc.node_xy_calls - g_mc_snap.node_xy_calls;
    d.node_xy_hits = g_mc.node_xy_hits - g_mc_snap.node_xy_hits;
    d.gid_of_calls = g_mc.gid_of_calls - g_mc_snap.gid_of_calls;
    d.gid_of_hits = g_mc.gid_of_hits - g_mc_snap.gid_of_hits;
    d.pir_calls = g_mc.pir_calls - g_mc_snap.pir_calls;
    d.pir_verts = g_mc.pir_verts - g_mc_snap.pir_verts;
    d.sea_pir_calls = g_mc.sea_pir_calls - g_mc_snap.sea_pir_calls;
    d.sea_pir_verts = g_mc.sea_pir_verts - g_mc_snap.sea_pir_verts;
    g_mc_snap = g_mc;
    if (d.sea_pir_calls) {
        mm_logf("%s: %.1f s%s%s; node_xy %llu (hit %llu), gid_of %llu (hit %llu), "
                "point_in_ring %llu calls / %llu pts, sea point_in_ring %llu calls / %llu pts",
                what, dt, detail && detail[0] ? "; " : "", detail && detail[0] ? detail : "",
                (unsigned long long)d.node_xy_calls, (unsigned long long)d.node_xy_hits,
                (unsigned long long)d.gid_of_calls, (unsigned long long)d.gid_of_hits,
                (unsigned long long)d.pir_calls, (unsigned long long)d.pir_verts,
                (unsigned long long)d.sea_pir_calls, (unsigned long long)d.sea_pir_verts);
    } else {
        mm_logf("%s: %.1f s%s%s; node_xy %llu (hit %llu), gid_of %llu (hit %llu), "
                "point_in_ring %llu calls / %llu pts",
                what, dt, detail && detail[0] ? "; " : "", detail && detail[0] ? detail : "",
                (unsigned long long)d.node_xy_calls, (unsigned long long)d.node_xy_hits,
                (unsigned long long)d.gid_of_calls, (unsigned long long)d.gid_of_hits,
                (unsigned long long)d.pir_calls, (unsigned long long)d.pir_verts);
    }
    printf("      %-22s %7.1f s  node_xy=%llu (hit %llu)  gid_of=%llu (hit %llu)  point_in_ring=%llu (%llu pts)\n",
           what, dt, (unsigned long long)d.node_xy_calls, (unsigned long long)d.node_xy_hits,
           (unsigned long long)d.gid_of_calls, (unsigned long long)d.gid_of_hits,
           (unsigned long long)d.pir_calls, (unsigned long long)d.pir_verts);
}

/* console progress line, printed when the whole percent changes */
void mm_progress(const char *what, uint64_t done, uint64_t total, const char *extra, int *last_pct)
{
    int pct = total ? (int)((double)done * 100.0 / (double)total) : 100;
    if (pct == *last_pct) return;
    *last_pct = pct;
    printf("\r      %-18s %3d%%  %-52s", what, pct, extra ? extra : "");
    fflush(stdout);
}
void mm_progress_end(void) { printf("\n"); }

/* ------------------------------------------------------------ buffers */

void buf_put(buf_t *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 256;
        while (c < b->n + n) c *= 2;
        b->p = (uint8_t *)xrealloc(b->p, c);
        b->cap = c;
    }
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
}
void buf_u8(buf_t *b, unsigned v) { uint8_t c = (uint8_t)v; buf_put(b, &c, 1); }
void buf_varint(buf_t *b, uint64_t v)
{
    uint8_t t[10];
    int n = 0;
    while (v >= 0x80) { t[n++] = (uint8_t)(v | 0x80); v >>= 7; }
    t[n++] = (uint8_t)v;
    buf_put(b, t, (size_t)n);
}
void buf_zz(buf_t *b, int64_t v) { buf_varint(b, ((uint64_t)v << 1) ^ (uint64_t)(v >> 63)); }
void buf_free(buf_t *b) { xfree(b->p); b->p = NULL; b->n = b->cap = 0; }

/* ------------------------------------------------------------ strings */

typedef struct {
    char *sp; size_t spn, spcap;
    uint32_t *soff; size_t sn, scap;
    uint32_t *sh; size_t shcap;
    uint32_t *map;
} strtab_t;

static strtab_t g_strtab;
static MM_TLS strtab_t *t_strtab;

static uint32_t shash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

static void sh_rehash(strtab_t *st)
{
    size_t i, nc = st->shcap ? st->shcap * 2 : (1u << 16);
    uint32_t *t = (uint32_t *)xcalloc(nc, 4);
    for (i = 1; i < st->sn; i++) {
        size_t k = shash(st->sp + st->soff[i]) & (nc - 1);
        while (t[k]) k = (k + 1) & (nc - 1);
        t[k] = (uint32_t)i + 1;
    }
    xfree(st->sh);
    st->sh = t;
    st->shcap = nc;
}

static uint32_t str_add_tab(strtab_t *st, const char *s)
{
    size_t k, l;
    if (!s || !*s) return 0;
    if (!st->sn) {                              /* id 0: "" */
        GROW(st->sp, 1, st->spcap, 1 << 20);
        st->sp[0] = 0; st->spn = 1;
        GROW(st->soff, 1, st->scap, 1 << 16);
        st->soff[0] = 0; st->sn = 1;
    }
    if ((st->sn + 1) * 2 > st->shcap) sh_rehash(st);
    k = shash(s) & (st->shcap - 1);
    while (st->sh[k]) {
        uint32_t id = st->sh[k] - 1;
        if (!strcmp(st->sp + st->soff[id], s)) return id;
        k = (k + 1) & (st->shcap - 1);
    }
    l = strlen(s) + 1;
    GROW(st->sp, st->spn + l, st->spcap, 1 << 20);
    memcpy(st->sp + st->spn, s, l);
    GROW(st->soff, st->sn, st->scap, 1 << 16);
    st->soff[st->sn] = (uint32_t)st->spn;
    if (st->spn + l > 0xFFFFFFF0u) die("too many names");
    st->spn += l;
    st->sh[k] = (uint32_t)st->sn + 1;
    return (uint32_t)st->sn++;
}

uint32_t str_add(const char *s) { return str_add_tab(t_strtab ? t_strtab : &g_strtab, s); }
const char *str_get_main(uint32_t id) { return id && id < g_strtab.sn ? g_strtab.sp + g_strtab.soff[id] : ""; }
const char *str_get(uint32_t id)
{
    strtab_t *st = t_strtab ? t_strtab : &g_strtab;
    return id && id < st->sn ? st->sp + st->soff[id] : "";
}

void str_worker_begin(void)
{
    strtab_t *st = (strtab_t *)xcalloc(1, sizeof(*st));
    t_strtab = st;
}
void *str_worker_take(void)
{
    void *p = t_strtab;
    t_strtab = NULL;
    return p;
}
void str_worker_merge(void *tab)
{
    strtab_t *st = (strtab_t *)tab;
    size_t i;
    if (!st) return;
    st->map = (uint32_t *)xcalloc(st->sn ? st->sn : 1, 4);
    for (i = 1; i < st->sn; i++) st->map[i] = str_add_tab(&g_strtab, st->sp + st->soff[i]);
}
uint32_t str_worker_map(void *tab, uint32_t id)
{
    strtab_t *st = (strtab_t *)tab;
    if (!id) return 0;
    if (!st) return id;
    return id < st->sn ? st->map[id] : 0;
}
void str_worker_free(void *tab)
{
    strtab_t *st = (strtab_t *)tab;
    if (!st) return;
    xfree(st->map); xfree(st->sp); xfree(st->soff); xfree(st->sh); xfree(st);
}

/* ------------------------------------------------------------ projection */

void geo_to_mg(double lat, double lon, int32_t *x, int32_t *y)
{
    if (lat > 85.0) lat = 85.0;
    if (lat < -85.0) lat = -85.0;
    *x = (int32_t)floor(R_EARTH * lon * M_PI / 180.0 + 0.5);
    *y = (int32_t)floor(R_EARTH * log(tan(M_PI / 4 + lat * M_PI / 360.0)) + 0.5);
}

void mg_to_geo(int32_t x, int32_t y, double *lat, double *lon)
{
    *lon = x / R_EARTH * 180.0 / M_PI;
    *lat = (2.0 * atan(exp(y / R_EARTH)) - M_PI / 2) * 180.0 / M_PI;
}

double m_per_mg(double y) { return 1.0 / cosh(y / R_EARTH); }

/* ------------------------------------------------------------ threading */

#ifdef MM_NO_THREADS

int  mm_thread_create(mm_thread_t *t, void *(*func)(void *), void *arg) { (void)t; func(arg); return 0; }
void mm_thread_join(mm_thread_t t) { (void)t; }
void mm_mutex_init(mm_mutex_t *m) { *m = 0; }
void mm_mutex_lock(mm_mutex_t *m) { (void)m; }
void mm_mutex_unlock(mm_mutex_t *m) { (void)m; }
void mm_mutex_destroy(mm_mutex_t *m) { (void)m; }
int  mm_cpu_count(void) { return 1; }

#elif defined(_WIN32)

typedef struct {
    void *DebugInfo;
    long LockCount, RecursionCount;
    void *OwningThread, *LockSemaphore;
    size_t SpinCount;
} MM_CRITICAL_SECTION;

typedef struct {
    unsigned long dwOemId;
    unsigned long dwPageSize;
    void *lpMinimumApplicationAddress, *lpMaximumApplicationAddress;
    size_t dwActiveProcessorMask;
    unsigned long dwNumberOfProcessors;
    unsigned long dwProcessorType;
    unsigned long dwAllocationGranularity;
    unsigned short wProcessorLevel, wProcessorRevision;
} MM_SYSTEM_INFO;

__declspec(dllimport) void __stdcall InitializeCriticalSection(MM_CRITICAL_SECTION *);
__declspec(dllimport) void __stdcall EnterCriticalSection(MM_CRITICAL_SECTION *);
__declspec(dllimport) void __stdcall LeaveCriticalSection(MM_CRITICAL_SECTION *);
__declspec(dllimport) void __stdcall DeleteCriticalSection(MM_CRITICAL_SECTION *);
__declspec(dllimport) HANDLE __stdcall CreateThread(void *, size_t, unsigned long (__stdcall *)(void *), void *, unsigned long, unsigned long *);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(HANDLE, unsigned long);
__declspec(dllimport) void __stdcall GetSystemInfo(MM_SYSTEM_INFO *);

typedef struct { void *(*func)(void *); void *arg; } mm_thunk_t;
static unsigned long __stdcall mm_thread_proc(void *p)
{
    mm_thunk_t *tk = (mm_thunk_t *)p;
    void *(*fn)(void *) = tk->func;
    void *arg = tk->arg;
    free(tk);
    fn(arg);
    return 0;
}

int mm_thread_create(mm_thread_t *t, void *(*func)(void *), void *arg)
{
    mm_thunk_t *tk = (mm_thunk_t *)malloc(sizeof(mm_thunk_t));
    if (!tk) return -1;
    tk->func = func; tk->arg = arg;
    *t = CreateThread(NULL, 0, mm_thread_proc, tk, 0, NULL);
    if (!*t) { free(tk); return -1; }
    return 0;
}

void mm_thread_join(mm_thread_t t)
{
    if (t) {
        WaitForSingleObject(t, 0xFFFFFFFFu);
        CloseHandle(t);
    }
}

void mm_mutex_init(mm_mutex_t *m)
{
    MM_CRITICAL_SECTION *cs = (MM_CRITICAL_SECTION *)malloc(sizeof(MM_CRITICAL_SECTION));
    if (!cs) die("out of memory");
    InitializeCriticalSection(cs);
    *m = cs;
}
void mm_mutex_lock(mm_mutex_t *m)    { EnterCriticalSection((MM_CRITICAL_SECTION *)*m); }
void mm_mutex_unlock(mm_mutex_t *m)  { LeaveCriticalSection((MM_CRITICAL_SECTION *)*m); }
void mm_mutex_destroy(mm_mutex_t *m) { DeleteCriticalSection((MM_CRITICAL_SECTION *)*m); free(*m); *m = NULL; }

int mm_cpu_count(void)
{
    MM_SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}

#else

int  mm_thread_create(mm_thread_t *t, void *(*func)(void *), void *arg) { return pthread_create(t, NULL, func, arg); }
void mm_thread_join(mm_thread_t t) { pthread_join(t, NULL); }
void mm_mutex_init(mm_mutex_t *m) { pthread_mutex_init(m, NULL); }
void mm_mutex_lock(mm_mutex_t *m) { pthread_mutex_lock(m); }
void mm_mutex_unlock(mm_mutex_t *m) { pthread_mutex_unlock(m); }
void mm_mutex_destroy(mm_mutex_t *m) { pthread_mutex_destroy(m); }

int mm_cpu_count(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

#endif
