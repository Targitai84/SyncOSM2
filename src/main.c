/*
 * syncosm -- vector OpenStreetMap renderer for Ford Sync 3 (QNX 6.5, SGX GLES2).
 * Draws SyncOSM 2.0 maps from USB into a Screen window that the
 * SyncOSM QML app positions over its map area.
 */

#include "app.h"
#include "navlog.h"
#include "gps.h"

#include <signal.h>
#include <unistd.h>

/* run.sh stop / slay / system shutdown: leave through the normal path,
 * which unsubscribes from NAV and frees the window */
static void on_term(int sig)
{
    (void)sig;
    app_request_quit();
}

static void on_fatal(int sig)
{
    /* last resort: tell the broker to stop sending to our queue */
    gps_emergency_stop();
    /* not async-signal-safe, but the process is going down anyway and the
     * line in syncosm.log is worth more than the risk */
    navlog("FATAL: signal %d (%s) - crashed", sig,
           sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" :
           sig == SIGFPE ? "SIGFPE" : sig == SIGABRT ? "SIGABRT" : "?");
    _exit(128 + sig);
}

int main(int argc, char **argv)
{
    int rc;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGHUP, on_term);
    signal(SIGSEGV, on_fatal);
    signal(SIGBUS, on_fatal);
    signal(SIGILL, on_fatal);
    signal(SIGFPE, on_fatal);
    signal(SIGABRT, on_fatal);
    rc = app_init(argc, argv);
    if (rc == 2) return rc;             /* HTTP startup failed */
    if (rc != 0) {
        app_wait_quit();                /* keep /api/status up with the error */
        return rc;
    }
    app_run();
    app_shutdown();
    return 0;
}
