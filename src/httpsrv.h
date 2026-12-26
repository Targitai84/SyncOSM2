#ifndef HTTPSRV_H
#define HTTPSRV_H

#include <stddef.h>

typedef struct {
    int status;
    const char *ctype;
    const char *data;   /* NULL: the server sends `scratch` instead */
    size_t len;
    int free_data;

    /* Runs after the reply has been written: used for tile prefetching, so
     * the wait for the neighbouring tile is never added to this reply. */
    int (*after)(void *arg);
    void *after_arg;
} http_resp_t;

/*
 * Handler fills resp. JSON is built into scratch and left there (data = NULL),
 * binary bodies point at memory that stays valid until the reply is written
 * (tile cache or malloc with free_data set).
 */
typedef int (*http_fn)(void *ctx, const char *uri, http_resp_t *resp,
                       char *scratch, size_t cap);

void http_resp_init(http_resp_t *r);
void http_resp_json(http_resp_t *r, int status, size_t len);
void http_resp_text(http_resp_t *r, int status, const char *text);

int  http_bind(int port);
/* Request a graceful stop from another thread. The serve loop closes clients. */
void http_request_stop(void);
/* Blocks until stopped. Each connection serves up to MAX_REQ_PER_CONN requests. */
int  http_serve_forever(int listen_fd, http_fn fn, void *ctx);

#endif /* HTTPSRV_H */
