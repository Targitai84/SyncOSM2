#ifndef NAVLOG_H
#define NAVLOG_H

/*
 * One log file on the USB stick: <usb>/maps/syncosm.log (rotated to
 * syncosm.log.1 at 4 MB). Thread safe: the render loop, the tile loader and
 * the HTTP thread all write to it. Off by default: navlog_set_enabled(1)
 * after reading "log = 1" from syncosm.cfg; until then lines are kept in
 * memory.
 *
 * Set SYNCOSM_STDERR=1 to copy log lines to stderr.
 */

int  navlog_enabled(void);
const char *navlog_path(void);
long long navlog_now_ms(void);

void navlog_init(const char *tag);
void navlog_set_enabled(int on);
void navlog_refresh(void);
void navlog(const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;

#endif /* NAVLOG_H */
