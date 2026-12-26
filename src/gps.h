#ifndef GPS_H
#define GPS_H

/*
 * Car position, read inside syncosm itself.
 *
 * Normal source: the NAV notification NAV/NTFY_NavLocData (the same stream
 * the stock map uses, about once a second, GPS fused with wheel ticks and the
 * gyro). syncosm subscribes to it through NS_NPPService on start and
 * unsubscribes on every exit path it can catch, so the broker never keeps
 * sending to a dead queue. No helper process, no files.
 *
 * Test source: with gps_file set in syncosm.cfg, positions are
 * read from a JSON snapshot in the gpsreader format instead.
 */

typedef struct {
    int           valid;        /* at least one position seen */
    int           stale;        /* no new position for GPS_STALE_MS */
    double        lat, lon;
    double        heading;      /* degrees, 0 = north, clockwise */
    double        speed_kmh;    /* -1 unknown */
    int           fix;
    double        err_m;
    unsigned long count;        /* positions received */
    long long     seen_ms;      /* local time of the last new position */
    char          phase[32];    /* source state: subscribed / failed / ... */
} gps_t;

#define GPS_STALE_MS 3000

/* file == NULL or "": NAV subscription; otherwise the JSON test file.
 * Never fails hard: without GPS the map still works (phase tells why). */
void gps_start(const char *file);



/* Copy the latest state without consuming the render loop's new-fix flag. */
void gps_snapshot(gps_t *g, long long now_ms);

/* Copy the latest state; returns 1 when a new position arrived. Call from the render loop. */
int  gps_poll(gps_t *g, long long now_ms);

/* unsubscribe, stop the reader thread, close the queue (idempotent) */
void gps_stop(void);

/* from a fatal signal handler: only the unsubscribe */
void gps_emergency_stop(void);

/* NS message queues (the libraries loaded for NAV): send cmd + data to a
 * queue as `source` (NULL: our own queue, answers come to us). <0: no NS. */
int  gps_ns_send(const char *queue, const char *source, unsigned cmd, const void *data, unsigned len);

#endif
