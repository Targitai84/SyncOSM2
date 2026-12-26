/*
 * httpsrv.c -- single-threaded, multiplexed HTTP/1.1 server with keep-alive.
 *
 * A select() loop serves multiple connections in the HTTP worker thread.
 * The application handler coordinates access to shared navigation state.
 * Idle connections are closed after IDLE_MS.
 */

#include "httpsrv.h"
#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/time.h>

#define REQ_CAP     8192
#define SCRATCH_CAP (24 * 1024)
#define MAX_CONN    24
#define IDLE_MS     5000
#define MAX_REQ_PER_CONN 256

typedef struct {
    int fd;
    char buf[REQ_CAP];
    size_t used;
    long long last_ms;
    int served;
} conn_t;

static conn_t g_conns[MAX_CONN];
static char g_scratch[SCRATCH_CAP];
static pthread_mutex_t g_stop_mx = PTHREAD_MUTEX_INITIALIZER;
static int g_stop;

void http_request_stop(void)
{
    pthread_mutex_lock(&g_stop_mx);
    g_stop = 1;
    pthread_mutex_unlock(&g_stop_mx);
}

static int http_stopping(void)
{
    int stop;
    pthread_mutex_lock(&g_stop_mx);
    stop = g_stop;
    pthread_mutex_unlock(&g_stop_mx);
    return stop;
}

void http_resp_init(http_resp_t *r)
{
    if (!r) return;
    r->status = 200;
    r->ctype = "application/json";
    r->data = NULL;
    r->len = 0;
    r->free_data = 0;
    r->after = NULL;
    r->after_arg = NULL;
}

void http_resp_json(http_resp_t *r, int status, size_t len)
{
    r->status = status;
    r->ctype = "application/json";
    r->data = NULL;
    r->len = len;
}

void http_resp_text(http_resp_t *r, int status, const char *text)
{
    r->status = status;
    r->ctype = "text/plain";
    r->data = text;
    r->len = text ? strlen(text) : 0;
    r->free_data = 0;
}

static long long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default:  return "OK";
    }
}

static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    int spins = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++spins > 200) return -1;
            usleep(1000);
            continue;
        }
        return -1;
    }
    return 0;
}

static void conn_close(conn_t *c)
{
    if (!c || c->fd < 0) return;
    close(c->fd);
    c->fd = -1;
    c->used = 0;
    c->served = 0;
}

static int wants_close(const char *req)
{
    if (strstr(req, "Connection: close") || strstr(req, "Connection: Close")) return 1;
    if (strstr(req, "HTTP/1.0")) return 1;
    return 0;
}

/* Return 1 for a complete request, 0 for more data, -1 for an invalid
 * or oversized request. Only Content-Length framing is supported. */
static int request_size(const conn_t *c, size_t *head_len, size_t *total)
{
    const char *end = strstr(c->buf, "\r\n\r\n");
    const char *lf = strstr(c->buf, "\n\n");
    const char *line, *nl, *limit;
    size_t body = 0;
    int have_length = 0;
    if (lf && (!end || lf < end)) *head_len = (size_t)(lf - c->buf) + 2;
    else if (end) *head_len = (size_t)(end - c->buf) + 4;
    else return 0;
    limit = c->buf + *head_len;
    nl = memchr(c->buf, '\n', *head_len);
    if (!nl) return -1;
    line = nl + 1;                         /* skip the request line */
    while (line < limit) {
        const char *colon, *v, *last;
        nl = memchr(line, '\n', (size_t)(limit - line));
        if (!nl) return -1;
        last = nl;
        if (last > line && last[-1] == '\r') last--;
        if (last == line) break;
        colon = memchr(line, ':', (size_t)(last - line));
        if (!colon) return -1;
        if (colon - line == 17 && !strncasecmp(line, "Transfer-Encoding", 17)) return -1;
        if (colon - line == 14 && !strncasecmp(line, "Content-Length", 14)) {
            if (have_length++) return -1;
            v = colon + 1;
            while (v < last && (*v == ' ' || *v == '\t')) v++;
            if (v == last || *v < '0' || *v > '9') return -1;
            while (v < last && *v >= '0' && *v <= '9') {
                unsigned digit = (unsigned)(*v++ - '0');
                if (body > (REQ_CAP - 1u - digit) / 10u) return -1;
                body = body * 10u + digit;
            }
            while (v < last && (*v == ' ' || *v == '\t')) v++;
            if (v != last) return -1;
        }
        line = nl + 1;
    }
    if (body > REQ_CAP - 1u - *head_len) return -1;
    *total = *head_len + body;
    return c->used >= *total ? 1 : 0;
}

static void conn_process(conn_t *c, http_fn fn, void *ctx, size_t head_len, size_t consumed)
{
    char method[16], uri[1024];
    http_resp_t r;
    char hdr[320];
    int hlen, keep;
    const char *body;
    char saved;

    if (sscanf(c->buf, "%15s %1023s", method, uri) != 2) {
        conn_close(c);
        return;
    }
    /* Inspect this request's headers only, excluding a pipelined request. */
    saved = c->buf[head_len];
    c->buf[head_len] = '\0';
    keep = !wants_close(c->buf);
    c->buf[head_len] = saved;

    http_resp_init(&r);
    if (fn(ctx, uri, &r, g_scratch, sizeof(g_scratch)) != 0)
        http_resp_text(&r, 500, "worker error");

    body = r.data ? r.data : g_scratch;

    hlen = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 %d %s\r\n"
                    "Content-Type: %s\r\n"
                    "Content-Length: %lu\r\n"
                    "Connection: %s\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Cache-Control: no-store\r\n"
                    "\r\n",
                    r.status, status_text(r.status), r.ctype ? r.ctype : "text/plain",
                    (unsigned long)r.len, keep ? "keep-alive" : "close");

    if (write_all(c->fd, hdr, (size_t)hlen) == 0 && r.len)
        write_all(c->fd, body, r.len);

    /* Deferred work (tile prefetch) runs after the reply is on the wire, so
     * it never delays the reply itself. */
    if (r.after) r.after(r.after_arg);
    if (r.free_data) free((void *)r.data);

    if (consumed < c->used)
        memmove(c->buf, c->buf + consumed, c->used - consumed);
    c->used -= consumed;
    c->buf[c->used] = '\0';

    c->last_ms = now_ms();
    c->served++;

    if (!keep || c->served >= MAX_REQ_PER_CONN) conn_close(c);
}

static void conn_readable(conn_t *c, http_fn fn, void *ctx)
{
    ssize_t n;

    if (c->used + 1 >= sizeof(c->buf)) { conn_close(c); return; }

    n = read(c->fd, c->buf + c->used, sizeof(c->buf) - 1 - c->used);
    if (n == 0) { conn_close(c); return; }
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return;
        conn_close(c);
        return;
    }

    c->used += (size_t)n;
    c->buf[c->used] = '\0';
    c->last_ms = now_ms();

    /* Serve every complete request already buffered: keep-alive replies and
     * pipelined requests are both handled here. conn_process() may close the
     * socket, hence the fd check. */
    while (c->fd >= 0 && c->used > 0) {
        size_t head_len, total;
        int ready = request_size(c, &head_len, &total);
        if (ready < 0) { conn_close(c); break; }
        if (!ready) break;
        conn_process(c, fn, ctx, head_len, total);
    }
}

/* A client we cannot serve right now must be told so: a silent close looks
 * like a broken tile to the image loader and is never retried. */
static void conn_reject_busy(int fd)
{
    static const char busy[] =
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 4\r\n"
        "Connection: close\r\n"
        "\r\n"
        "busy";
    (void)write_all(fd, busy, sizeof(busy) - 1);
    close(fd);
}

static void conn_add(int fd)
{
    int i, slot = -1, one = 1;
    struct timeval tv;

    for (i = 0; i < MAX_CONN; i++) {
        if (g_conns[i].fd < 0) { slot = i; break; }
    }
    if (slot < 0) { conn_reject_busy(fd); return; }

    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));

    /* Short receive timeout bounds a partial header; send timeout bounds a
     * client that stops reading. Neither can block the select loop for long. */
    tv.tv_sec = 0; tv.tv_usec = 250 * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    tv.tv_sec = 4; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));

    g_conns[slot].fd = fd;
    g_conns[slot].used = 0;
    g_conns[slot].served = 0;
    g_conns[slot].last_ms = now_ms();
}

int http_bind(int port)
{
    int fd, opt = 1;
    struct sockaddr_in addr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return -1; }
    if (listen(fd, 32) < 0) { close(fd); return -1; }
    return fd;
}

int http_serve_forever(int listen_fd, http_fn fn, void *ctx)
{
    int i;

    if (listen_fd < 0) return -1;

    for (i = 0; i < MAX_CONN; i++) g_conns[i].fd = -1;

    {
        int flags = fcntl(listen_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
    }

    while (!http_stopping()) {
        fd_set rd;
        struct timeval tv;
        int maxfd = listen_fd;
        int sel;

        FD_ZERO(&rd);
        FD_SET(listen_fd, &rd);
        for (i = 0; i < MAX_CONN; i++) {
            if (g_conns[i].fd >= 0) {
                FD_SET(g_conns[i].fd, &rd);
                if (g_conns[i].fd > maxfd) maxfd = g_conns[i].fd;
            }
        }

        tv.tv_sec = 1;
        tv.tv_usec = 0;
        sel = select(maxfd + 1, &rd, NULL, NULL, &tv);
        if (sel < 0) {
            if (errno == EINTR) continue;
            usleep(20 * 1000);
            continue;
        }

        if (http_stopping()) break;

        if (FD_ISSET(listen_fd, &rd)) {
            for (;;) {
                int client = accept(listen_fd, NULL, NULL);
                if (client < 0) break;
                conn_add(client);
            }
        }

        for (i = 0; i < MAX_CONN; i++) {
            if (g_conns[i].fd >= 0 && FD_ISSET(g_conns[i].fd, &rd))
                conn_readable(&g_conns[i], fn, ctx);
        }

        {
            long long now = now_ms();
            for (i = 0; i < MAX_CONN; i++) {
                if (g_conns[i].fd >= 0 && now - g_conns[i].last_ms > IDLE_MS)
                    conn_close(&g_conns[i]);
            }
        }
    }
    for (i = 0; i < MAX_CONN; i++) conn_close(&g_conns[i]);
    return 0;
}
