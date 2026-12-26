/* pcmplay.c - see pcmplay.h */
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD                 /* the head unit build has no NEON flags */
#include "minimp3.h"
#include "pcmplay.h"
#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

/* ---- decoding: the whole file into 16-bit interleaved samples */

typedef struct { int16_t *s; size_t n; int rate, ch; } pcm_t;

static volatile int g_abort;
void pcm_play_abort(void) { g_abort = 1; }

static unsigned char *read_all(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *b;
    long n;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 8 * 1024 * 1024 || !(b = (unsigned char *)malloc((size_t)n))) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int decode_mp3(const unsigned char *b, size_t len, pcm_t *p)
{
    static mp3dec_t dec;
    mp3dec_frame_info_t fi;
    int16_t frame[MINIMP3_MAX_SAMPLES_PER_FRAME];
    size_t pos = 0, cap = 0;
    mp3dec_init(&dec);
    memset(p, 0, sizeof(*p));
    while (pos < len) {
        int ns = mp3dec_decode_frame(&dec, b + pos, (int)(len - pos > 0x7fffffff ? 0x7fffffff : len - pos), frame, &fi);
        if (fi.frame_bytes == 0) break;                 /* no more frames */
        pos += (size_t)fi.frame_bytes;
        if (ns <= 0) continue;                          /* a skipped frame (ID3 etc.) */
        if (!p->rate) { p->rate = fi.hz; p->ch = fi.channels; }
        if (fi.hz != p->rate || fi.channels != p->ch) continue;
        if (p->n + (size_t)ns * p->ch > cap) {
            size_t nc = cap ? cap * 2 : 48000 * 2;
            int16_t *q;
            while (nc < p->n + (size_t)ns * p->ch) nc *= 2;
            if (!(q = (int16_t *)realloc(p->s, nc * sizeof(int16_t)))) { free(p->s); p->s = NULL; return -1; }
            p->s = q; cap = nc;
        }
        memcpy(p->s + p->n, frame, (size_t)ns * p->ch * sizeof(int16_t));
        p->n += (size_t)ns * p->ch;
    }
    return p->n ? 0 : -1;
}

static uint32_t le32(const unsigned char *b) { return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }
static unsigned le16(const unsigned char *b) { return b[0] | b[1] << 8; }

static int decode_wav(const unsigned char *b, size_t len, pcm_t *p)   /* PCM 16-bit only */
{
    size_t pos = 12;
    int fmt_ok = 0;
    memset(p, 0, sizeof(*p));
    if (len < 44 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) return -1;
    while (pos + 8 <= len) {
        uint32_t sz = le32(b + pos + 4);
        if ((size_t)sz > len - pos - 8) return -1;
        if (!memcmp(b + pos, "fmt ", 4) && sz >= 16) {
            if (le16(b + pos + 8) != 1 || le16(b + pos + 22) != 16) return -2;   /* not PCM 16 */
            p->ch = (int)le16(b + pos + 10);
            p->rate = (int)le32(b + pos + 12);
            if ((p->ch != 1 && p->ch != 2) || p->rate < 8000 || p->rate > 192000) return -1;
            fmt_ok = 1;
        } else if (!memcmp(b + pos, "data", 4) && fmt_ok) {
            size_t n = sz > len - pos - 8 ? len - pos - 8 : sz;
            if (!n || n % (2u * (unsigned)p->ch)) return -1;
            if (!(p->s = (int16_t *)malloc(n))) return -1;
            memcpy(p->s, b + pos + 8, n);
            p->n = n / 2;
            return 0;
        }
        pos += 8 + sz + (sz & 1);
    }
    return -1;
}

/* ---- output */

#ifdef __SYNKIT__
/* the same with synkit3: no QNX sound header needed. The word numbers are those of synkit3's sdk/src/audio.c */
#include <unistd.h>
int snd_pcm_open_name(void **, const char *, int);
int snd_pcm_plugin_params(void *, void *);
int snd_pcm_plugin_setup(void *, void *);
int snd_pcm_plugin_prepare(void *, int);
int snd_pcm_plugin_status(void *, void *);
int snd_pcm_plugin_write(void *, const void *, int);
int snd_pcm_plugin_flush(void *, int);
int snd_pcm_close(void *);
const char *snd_strerror(int);
static int play_pcm(const pcm_t *p, const char *device, char *err, size_t cap)
{
    enum { WORDS = 300 };
    static int w[WORDS], got[WORDS];
    void *h = NULL;
    const unsigned char *data = (const unsigned char *)p->s;
    size_t left = p->n * sizeof(int16_t), frag;
    int rc;
    if ((rc = snd_pcm_open_name(&h, device, 1)) < 0) { snprintf(err, cap, "open %s: %s", device, snd_strerror(rc)); return -2; }
    memset(w, 0, sizeof(w)); memset(got, 0, sizeof(got));
    w[1] = 1; w[6] = 1; w[7] = 4; w[8] = p->rate; w[9] = p->ch; w[118] = 2; w[119] = 1; w[122] = 4096; w[123] = 1; w[124] = -1;
    if ((rc = snd_pcm_plugin_params(h, w)) < 0) { snprintf(err, cap, "params %d Hz %d ch: %s", p->rate, p->ch, snd_strerror(rc)); snd_pcm_close(h); return -4; }
    if ((rc = snd_pcm_plugin_prepare(h, 0)) < 0 || (rc = snd_pcm_plugin_setup(h, got)) < 0) { snprintf(err, cap, "prepare: %s", snd_strerror(rc)); snd_pcm_close(h); return -5; }
    frag = got[114] > 0 ? (size_t)got[114] : 4096;
    while (left > 0 && !g_abort) {
        static unsigned char last[65536];
        const unsigned char *from = data;
        size_t n = left < frag ? left : frag;
        int k, st = 0;
        if (n < frag && frag <= sizeof(last)) { memset(last, 0, frag); memcpy(last, data, n); from = last; }   /* whole pieces only */
        for (k = 0; k < 400 && (rc = snd_pcm_plugin_write(h, from, (int)frag)) != (int)frag; k++) {
            memset(got, 0, sizeof(got));
            snd_pcm_plugin_status(h, got); st = got[2];
            if (st == 3) usleep(5000); else snd_pcm_plugin_prepare(h, 0);
        }
        if (rc != (int)frag) { snprintf(err, cap, "write failed (%d, state %d)", rc, st); break; }
        data += n; left -= n;
    }
    snd_pcm_plugin_flush(h, 0);
    snd_pcm_close(h);
    return left && !g_abort ? -6 : 0;
}
#elif defined(__QNX__)
#include <dlfcn.h>
#include <sys/asoundlib.h>

static struct {
    int loaded;
    int (*open_name)(snd_pcm_t **, const char *, int);
    int (*close)(snd_pcm_t *);
    int (*info)(snd_pcm_t *, snd_pcm_channel_info_t *);
    int (*params)(snd_pcm_t *, snd_pcm_channel_params_t *);
    int (*prepare)(snd_pcm_t *, int);
    int (*status)(snd_pcm_t *, snd_pcm_channel_status_t *);
    ssize_t (*write)(snd_pcm_t *, const void *, size_t);
    int (*flush)(snd_pcm_t *, int);
    int (*set_disable)(snd_pcm_t *, unsigned);
    const char *(*strerror)(int);
} as;

static int load_asound(char *err, size_t cap)
{
    static const char *names[] = { "libasound.so.2", "/fs/mp/usr/lib/libasound.so.2", "/usr/lib/libasound.so.2", "libasound.so" };
    void *h = NULL;
    size_t i;
    if (as.loaded) return as.loaded > 0 ? 0 : -1;
    for (i = 0; i < sizeof(names) / sizeof(names[0]) && !h; i++) h = dlopen(names[i], RTLD_NOW);
    as.loaded = -1;
    if (!h) { snprintf(err, cap, "no libasound: %s", dlerror()); return -1; }
    as.open_name   = (int (*)(snd_pcm_t **, const char *, int))dlsym(h, "snd_pcm_open_name");
    as.close       = (int (*)(snd_pcm_t *))dlsym(h, "snd_pcm_close");
    as.info        = (int (*)(snd_pcm_t *, snd_pcm_channel_info_t *))dlsym(h, "snd_pcm_plugin_info");
    as.params      = (int (*)(snd_pcm_t *, snd_pcm_channel_params_t *))dlsym(h, "snd_pcm_plugin_params");
    as.prepare     = (int (*)(snd_pcm_t *, int))dlsym(h, "snd_pcm_plugin_prepare");
    as.status      = (int (*)(snd_pcm_t *, snd_pcm_channel_status_t *))dlsym(h, "snd_pcm_plugin_status");
    as.write       = (ssize_t (*)(snd_pcm_t *, const void *, size_t))dlsym(h, "snd_pcm_plugin_write");
    as.flush       = (int (*)(snd_pcm_t *, int))dlsym(h, "snd_pcm_plugin_flush");
    as.set_disable = (int (*)(snd_pcm_t *, unsigned))dlsym(h, "snd_pcm_plugin_set_disable");
    as.strerror    = (const char *(*)(int))dlsym(h, "snd_strerror");
    if (!as.open_name || !as.close || !as.info || !as.params || !as.prepare || !as.write || !as.flush) {
        snprintf(err, cap, "libasound: functions missing");
        return -1;
    }
    as.loaded = 1;
    return 0;
}

static const char *aerr(int rc) { return as.strerror ? as.strerror(rc) : strerror(-rc); }

static int play_pcm(const pcm_t *p, const char *device, char *err, size_t cap)
{
    snd_pcm_t *h = NULL;
    snd_pcm_channel_info_t pi;
    snd_pcm_channel_params_t pp;
    snd_pcm_channel_status_t st;
    const unsigned char *data = (const unsigned char *)p->s;
    size_t left = p->n * sizeof(int16_t), frag;
    int rc;
    if (load_asound(err, cap) != 0) return -1;
    if ((rc = as.open_name(&h, device, SND_PCM_OPEN_PLAYBACK)) < 0) { snprintf(err, cap, "open %s: %s", device, aerr(rc)); return -2; }
    if (as.set_disable) as.set_disable(h, PLUGIN_DISABLE_MMAP);
    memset(&pi, 0, sizeof(pi));
    pi.channel = SND_PCM_CHANNEL_PLAYBACK;
    if ((rc = as.info(h, &pi)) < 0) { snprintf(err, cap, "info: %s", aerr(rc)); as.close(h); return -3; }
    memset(&pp, 0, sizeof(pp));
    pp.mode = SND_PCM_MODE_BLOCK;
    pp.channel = SND_PCM_CHANNEL_PLAYBACK;
    pp.start_mode = SND_PCM_START_FULL;
    pp.stop_mode = SND_PCM_STOP_STOP;
    pp.buf.block.frag_size = pi.max_fragment_size;
    pp.buf.block.frags_max = -1;
    pp.buf.block.frags_min = 1;
    pp.format.interleave = 1;
    pp.format.rate = p->rate;
    pp.format.voices = p->ch;
    pp.format.format = SND_PCM_SFMT_S16_LE;
    if ((rc = as.params(h, &pp)) < 0) { snprintf(err, cap, "params %d Hz %d ch: %s", p->rate, p->ch, aerr(rc)); as.close(h); return -4; }
    if ((rc = as.prepare(h, SND_PCM_CHANNEL_PLAYBACK)) < 0) { snprintf(err, cap, "prepare: %s", aerr(rc)); as.close(h); return -5; }
    frag = pi.max_fragment_size > 0 ? (size_t)pi.max_fragment_size : 4096;
    while (left > 0 && !g_abort) {
        size_t n = left < frag ? left : frag;
        ssize_t w = as.write(h, data, n);
        if (w < (ssize_t)n) {                           /* underrun / not started: prepare, go on */
            if (as.status) {
                memset(&st, 0, sizeof(st));
                st.channel = SND_PCM_CHANNEL_PLAYBACK;
                as.status(h, &st);
                if (st.status == SND_PCM_STATUS_READY || st.status == SND_PCM_STATUS_UNDERRUN) as.prepare(h, SND_PCM_CHANNEL_PLAYBACK);
            }
            if (w <= 0) { w = as.write(h, data, n); if (w <= 0) { snprintf(err, cap, "write failed (%d)", (int)w); break; } }
        }
        data += w;
        left -= (size_t)w;
    }
    as.flush(h, SND_PCM_CHANNEL_PLAYBACK);
    as.close(h);
    return left && !g_abort ? -6 : 0;
}
#else
static int play_pcm(const pcm_t *p, const char *device, char *err, size_t cap)
{
    (void)p;
    snprintf(err, cap, "no audio output on this platform (%s)", device);
    return -10;
}
#endif

int pcm_play_file(const char *file, const char *device, int volume_pct, char *err, size_t errcap)
{
    size_t len = 0, i;
    unsigned char *b = read_all(file, &len);
    pcm_t p;
    int rc;
    err[0] = '\0';
    g_abort = 0;
    if (!b) { snprintf(err, errcap, "cannot read %s", file); return -20; }
    rc = (len > 12 && !memcmp(b, "RIFF", 4)) ? decode_wav(b, len, &p) : decode_mp3(b, len, &p);
    free(b);
    if (rc != 0) { snprintf(err, errcap, "cannot decode %s", file); free(p.s); return -21; }
    if (volume_pct >= 0 && volume_pct < 100)
        for (i = 0; i < p.n; i++) p.s[i] = (int16_t)(p.s[i] * volume_pct / 100);
    navlog("pcm: %s: %d Hz, %d ch, %.2f s -> %s", file, p.rate, p.ch, (double)p.n / p.ch / p.rate, device);
    rc = play_pcm(&p, device, err, errcap);
    free(p.s);
    return rc;
}
