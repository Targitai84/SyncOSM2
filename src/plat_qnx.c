/*
 * plat_qnx.c -- QNX Screen window + EGL (SGX) for the Sync 3 head unit.
 *
 * The window is a separate Screen window UNDER the HMI window (the HMI has
 * z-order 100), exactly like the stock navigation map and the rear camera:
 * the QML page makes the HMI transparent above the map area. It is opaque
 * (RGBX8888 / transparency NONE in the framebuffer, RGBA8888 / SOURCE on a
 * hardware pipeline), so it must be hidden whenever something else, above
 * all the rear camera, has to show through the HMI - see SyncOSM.qml.
 */

#include "plat.h"
#include "navlog.h"
#include "qnx_screen.h"
#include "gl_inc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

static screen_context_t g_sctx;
static screen_window_t  g_win;
static screen_event_t   g_ev;
static screen_display_t *g_displays;
static int              g_ndisplays;
static int              g_disp_w = 800, g_disp_h = 480;

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLConfig  g_cfg;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_surf = EGL_NO_SURFACE;
static int        g_stencil;
static int        g_swap_interval = 1;

static int g_x = -1, g_y = -1, g_w = 0, g_h = 0;
static int g_zorder_want = 10, g_zorder_seen = 10;
static int g_last_vis = -100, g_last_z = -100000, g_last_px = -100000, g_last_py = -100000;
static int g_fights;
static int g_child;                  /* window joined the HMI window group */
static char g_group[128];
static int g_parent_x, g_parent_y;   /* parent window position (child coords are relative) */

/*
 * List every window on the display through a short-lived window-manager
 * context (read only), log them, and return the group name of the HMI's
 * full-screen window: the visible application window of another process
 * that covers most of the display, highest z-order first.
 */
static int scan_windows(int want_group, char *group, size_t cap)
{
    screen_context_t wm = NULL;
    screen_window_t *wins = NULL;
    int n = 0, i, best_z = -1000000, found = -1;
    int me = (int)getpid();

    if (screen_create_context(&wm, SCREEN_WINDOW_MANAGER_CONTEXT) != 0) {
        navlog("screen: window-manager context not available, errno %d (%s)", errno, strerror(errno));
        return -1;
    }
    if (screen_get_context_property_iv(wm, SCREEN_PROPERTY_WINDOW_COUNT, &n) != 0 || n <= 0) {
        navlog("screen: no windows listed (count %d, errno %d)", n, errno);
        screen_destroy_context(wm);
        return -1;
    }
    wins = (screen_window_t *)calloc((size_t)n, sizeof(screen_window_t));
    if (!wins || screen_get_context_property_pv(wm, SCREEN_PROPERTY_WINDOWS, (void **)wins) != 0) {
        navlog("screen: cannot list windows, errno %d", errno);
        free(wins);
        screen_destroy_context(wm);
        return -1;
    }
    navlog("screen: %d window(s) on the system:", n);
    for (i = 0; i < n; i++) {
        char id[96] = "", grp[128] = "";
        int pid = -1, type = -1, z = 0, vis = 0, pos[2] = { 0, 0 }, sz[2] = { 0, 0 }, pipe = -1;
        screen_get_window_property_cv(wins[i], SCREEN_PROPERTY_ID_STRING, sizeof(id) - 1, id);
        screen_get_window_property_cv(wins[i], SCREEN_PROPERTY_GROUP, sizeof(grp) - 1, grp);
        screen_get_window_property_iv(wins[i], SCREEN_PROPERTY_OWNER_PID, &pid);
        screen_get_window_property_iv(wins[i], SCREEN_PROPERTY_TYPE, &type);
        screen_get_window_property_iv(wins[i], SCREEN_PROPERTY_ZORDER, &z);
        screen_get_window_property_iv(wins[i], SCREEN_PROPERTY_VISIBLE, &vis);
        screen_get_window_property_iv(wins[i], SCREEN_PROPERTY_POSITION, pos);
        screen_get_window_property_iv(wins[i], SCREEN_PROPERTY_SIZE, sz);
        screen_get_window_property_iv(wins[i], SCREEN_PROPERTY_PIPELINE, &pipe);
        navlog("screen:   [%d] id '%s' pid %d%s type %d zorder %d visible %d at %d,%d size %dx%d pipeline %d group '%s'",
               i, id, pid, pid == me ? " (syncosm)" : "", type, z, vis, pos[0], pos[1], sz[0], sz[1], pipe, grp);
        if (want_group && pid != me && type == SCREEN_APPLICATION_WINDOW && vis && grp[0] &&
            sz[0] >= g_disp_w * 8 / 10 && sz[1] >= g_disp_h * 8 / 10 && z > best_z) {
            best_z = z;
            found = i;
            snprintf(group, cap, "%s", grp);
            g_parent_x = pos[0];
            g_parent_y = pos[1];
        }
    }
    free(wins);
    screen_destroy_context(wm);
    if (want_group) {
        if (found >= 0) navlog("screen: HMI window is [%d], group '%s', at %d,%d", found, group, g_parent_x, g_parent_y);
        else navlog("screen: no full-screen application window with a group found");
    }
    return found >= 0 ? 0 : -1;
}

void plat_log_windows(void)
{
    char dummy[8];
    scan_windows(0, dummy, sizeof(dummy));
}

int plat_is_child(void) { return g_child; }

static int g_visible, g_show_pending;

static const char *egl_err(void)
{
    static char b[32];
    snprintf(b, sizeof(b), "0x%04x", (unsigned)eglGetError());
    return b;
}

static int set_iv(int prop, int v, const char *name)
{
    int r = screen_set_window_property_iv(g_win, prop, &v);
    if (r != 0) navlog("screen: set %s=%d failed, errno %d (%s)", name, v, errno, strerror(errno));
    return r;
}

static int choose_config(int msaa)
{
    struct { int stencil, samples; } tries[4];
    int nt = 0, i;
    if (msaa > 0) { tries[nt].stencil = 8; tries[nt].samples = msaa; nt++; }
    tries[nt].stencil = 8; tries[nt].samples = 0; nt++;
    tries[nt].stencil = 0; tries[nt].samples = 0; nt++;

    for (i = 0; i < nt; i++) {
        EGLint attr[32];
        EGLint n = 0, k = 0;
        attr[k++] = EGL_SURFACE_TYPE;    attr[k++] = EGL_WINDOW_BIT;
        attr[k++] = EGL_RENDERABLE_TYPE; attr[k++] = EGL_OPENGL_ES2_BIT;
        attr[k++] = EGL_RED_SIZE;        attr[k++] = 8;
        attr[k++] = EGL_GREEN_SIZE;      attr[k++] = 8;
        attr[k++] = EGL_BLUE_SIZE;       attr[k++] = 8;
        attr[k++] = EGL_STENCIL_SIZE;    attr[k++] = tries[i].stencil;
        if (tries[i].samples) {
            attr[k++] = EGL_SAMPLE_BUFFERS; attr[k++] = 1;
            attr[k++] = EGL_SAMPLES;        attr[k++] = tries[i].samples;
        }
        attr[k++] = EGL_NONE;
        if (eglChooseConfig(g_dpy, attr, &g_cfg, 1, &n) && n > 0) {
            EGLint r, g, b, a, s, ms;
            eglGetConfigAttrib(g_dpy, g_cfg, EGL_RED_SIZE, &r);
            eglGetConfigAttrib(g_dpy, g_cfg, EGL_GREEN_SIZE, &g);
            eglGetConfigAttrib(g_dpy, g_cfg, EGL_BLUE_SIZE, &b);
            eglGetConfigAttrib(g_dpy, g_cfg, EGL_ALPHA_SIZE, &a);
            eglGetConfigAttrib(g_dpy, g_cfg, EGL_STENCIL_SIZE, &s);
            eglGetConfigAttrib(g_dpy, g_cfg, EGL_SAMPLES, &ms);
            navlog("EGL: config R%dG%dB%dA%d stencil %d samples %d", r, g, b, a, s, ms);
            g_stencil = s > 0;
            return 0;
        }
        navlog("EGL: no config with stencil %d samples %d", tries[i].stencil, tries[i].samples);
    }
    return -1;
}

static int create_surface(int w, int h)
{
    int sz[2];
    sz[0] = w; sz[1] = h;
    navlog("screen: buffers %dx%d + eglCreateWindowSurface", w, h);
    if (screen_set_window_property_iv(g_win, SCREEN_PROPERTY_BUFFER_SIZE, sz) != 0)
        navlog("screen: set BUFFER_SIZE %dx%d failed, errno %d", w, h, errno);
    if (screen_set_window_property_iv(g_win, SCREEN_PROPERTY_SIZE, sz) != 0)
        navlog("screen: set SIZE %dx%d failed, errno %d", w, h, errno);
    if (screen_create_window_buffers(g_win, 2) != 0) {
        navlog("screen: create_window_buffers %dx%d failed, errno %d (%s)", w, h, errno, strerror(errno));
        return -1;
    }
    g_surf = eglCreateWindowSurface(g_dpy, g_cfg, (EGLNativeWindowType)g_win, NULL);
    if (g_surf == EGL_NO_SURFACE) {
        navlog("EGL: eglCreateWindowSurface failed %s", egl_err());
        return -1;
    }
    if (!eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
        navlog("EGL: eglMakeCurrent failed %s", egl_err());
        return -1;
    }
    eglSwapInterval(g_dpy, g_swap_interval);
    g_w = w;
    g_h = h;
    return 0;
}

static void destroy_surface(void)
{
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_surf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_surf);
    g_surf = EGL_NO_SURFACE;
    screen_destroy_window_buffers(g_win);
}

static plat_cfg_t g_pcfg;
static int rebuild_window(int pipeline, int w, int h);
static int g_want_child;
static int g_pipeline = -1;

/*
 * Create the Screen window with every property that must be set before its
 * buffers exist. pipeline < 0: an ordinary window, composited into the
 * framebuffer below the HMI. pipeline >= 0: a hardware layer, with the same
 * properties the stock navigation uses for its map window (usage
 * GLES2|OVERLAY, RGBA8888, transparency SOURCE).
 *
 * A window cannot be taken off a pipeline again once PIPELINE was set, so a
 * pipeline change destroys the window and calls this again.
 */
static int make_window(int pipeline)
{
    int pos[2] = { 0, 0 };

    g_win = NULL;
    g_child = 0;
    if (g_want_child) {
        navlog("screen: create child window, join group '%s'", g_group);
        if (screen_create_window_type(&g_win, g_sctx, SCREEN_CHILD_WINDOW) != 0) {
            navlog("screen: create_window_type(CHILD) failed, errno %d (%s)", errno, strerror(errno));
            g_win = NULL;
        } else {
            int z = g_zorder_want > 0 ? g_zorder_want : 1;
            screen_set_window_property_iv(g_win, SCREEN_PROPERTY_ZORDER, &z);
            if (screen_join_window_group(g_win, g_group) != 0) {
                navlog("screen: join_window_group failed, errno %d (%s)", errno, strerror(errno));
                screen_destroy_window(g_win);
                g_win = NULL;
            } else {
                g_child = 1;
            }
        }
    }
    if (!g_child) {
        g_parent_x = g_parent_y = 0;
        navlog("screen: create_window (application window, %s)",
               pipeline >= 0 ? "hardware pipeline" : "framebuffer");
        if (screen_create_window(&g_win, g_sctx) != 0) {
            navlog("screen: create_window failed, errno %d (%s)", errno, strerror(errno));
            g_win = NULL;
            return -1;
        }
    }
    if (g_pcfg.display >= 0 && g_pcfg.display < g_ndisplays && g_displays)
        if (screen_set_window_property_pv(g_win, SCREEN_PROPERTY_DISPLAY, (void **)&g_displays[g_pcfg.display]) != 0)
            navlog("screen: set DISPLAY %d failed, errno %d", g_pcfg.display, errno);
    screen_set_window_property_cv(g_win, SCREEN_PROPERTY_ID_STRING, 5, "syncosm");
    set_iv(SCREEN_PROPERTY_VISIBLE, 0, "VISIBLE");
    if (g_child && g_zorder_want <= 0) g_zorder_want = 1;
    set_iv(SCREEN_PROPERTY_ZORDER, g_zorder_want, "ZORDER");
    if (pipeline >= 0) {
        set_iv(SCREEN_PROPERTY_FORMAT, SCREEN_FORMAT_RGBA8888, "FORMAT");
        set_iv(SCREEN_PROPERTY_USAGE, SCREEN_USAGE_OPENGL_ES2 | SCREEN_USAGE_OVERLAY, "USAGE");
        set_iv(SCREEN_PROPERTY_TRANSPARENCY, SCREEN_TRANSPARENCY_SOURCE, "TRANSPARENCY");
    } else {
        set_iv(SCREEN_PROPERTY_FORMAT, SCREEN_FORMAT_RGBX8888, "FORMAT");
        set_iv(SCREEN_PROPERTY_USAGE, SCREEN_USAGE_OPENGL_ES2, "USAGE");
        set_iv(SCREEN_PROPERTY_TRANSPARENCY, SCREEN_TRANSPARENCY_NONE, "TRANSPARENCY");
    }
    set_iv(SCREEN_PROPERTY_SENSITIVITY, g_pcfg.touch ? SCREEN_SENSITIVITY_NO_FOCUS : SCREEN_SENSITIVITY_NEVER,
           "SENSITIVITY");
    set_iv(SCREEN_PROPERTY_SWAP_INTERVAL, g_pcfg.swap_interval, "SWAP_INTERVAL");
    if (pipeline >= 0) set_iv(SCREEN_PROPERTY_PIPELINE, pipeline, "PIPELINE");
    screen_set_window_property_iv(g_win, SCREEN_PROPERTY_POSITION, pos);
    g_pipeline = pipeline;
    g_last_vis = -100; g_last_z = -100000; g_last_px = g_last_py = -100000;
    g_fights = 0;
    return 0;
}

int plat_init(const plat_cfg_t *cfg)
{
    EGLint major = 0, minor = 0;
    static const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    int i;

    g_swap_interval = cfg->swap_interval;

    navlog("screen: create_context");
    if (screen_create_context(&g_sctx, SCREEN_APPLICATION_CONTEXT) != 0) {
        navlog("screen: create_context failed, errno %d (%s)", errno, strerror(errno));
        return -1;
    }
    navlog("screen: query displays");
    if (screen_get_context_property_iv(g_sctx, SCREEN_PROPERTY_DISPLAY_COUNT, &g_ndisplays) == 0 && g_ndisplays > 0) {
        g_displays = (screen_display_t *)calloc((size_t)g_ndisplays, sizeof(screen_display_t));
        if (g_displays && screen_get_context_property_pv(g_sctx, SCREEN_PROPERTY_DISPLAYS, (void **)g_displays) == 0) {
            for (i = 0; i < g_ndisplays; i++) {
                int sz[2] = { 0, 0 }, att = -1;
                char id[64] = "";
                screen_get_display_property_iv(g_displays[i], SCREEN_PROPERTY_SIZE, sz);
                screen_get_display_property_iv(g_displays[i], SCREEN_PROPERTY_ATTACHED, &att);
                screen_get_display_property_cv(g_displays[i], SCREEN_PROPERTY_ID_STRING, sizeof(id), id);
                navlog("screen: display %d id '%s' %dx%d attached %d", i, id, sz[0], sz[1], att);
                if (i == (cfg->display >= 0 ? cfg->display : 0) && sz[0] > 0) { g_disp_w = sz[0]; g_disp_h = sz[1]; }
            }
        }
    }
    navlog("screen: %d display(s), using %dx%d", g_ndisplays, g_disp_w, g_disp_h);

    /* Sync 3 stacking (from the stock binaries): the HMI window sits at
     * z-order 100 in the framebuffer (pipeline 4); the stock map window
     * "Navi_app" is on hardware pipeline 2 with z-order 10, and the HMI makes
     * itself transparent above it. So this window is always UNDER the HMI;
     * the QML page lets it show through. Joining the HMI's window group is
     * only tried when asked for (this Screen build does not list windows). */
    g_pcfg = *cfg;
    g_want_child = 0;
    if (strcmp(cfg->join_group, "off") != 0) {
        if (cfg->join_group[0] && strcmp(cfg->join_group, "auto") != 0) {
            snprintf(g_group, sizeof(g_group), "%s", cfg->join_group);
            g_want_child = 1;
        } else {
            g_want_child = scan_windows(1, g_group, sizeof(g_group)) == 0;
        }
    }
    g_zorder_want = g_zorder_seen = cfg->zorder;
    if (make_window(cfg->pipeline) != 0) return -1;

    navlog("EGL: eglGetDisplay/eglInitialize");
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_dpy == EGL_NO_DISPLAY || !eglInitialize(g_dpy, &major, &minor)) {
        navlog("EGL: init failed %s", egl_err());
        return -1;
    }
    navlog("EGL: %d.%d vendor '%s'", major, minor, eglQueryString(g_dpy, EGL_VENDOR));
    eglBindAPI(EGL_OPENGL_ES_API);
    if (choose_config(cfg->msaa) != 0) return -1;
    navlog("EGL: eglCreateContext");
    g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_ctx == EGL_NO_CONTEXT) { navlog("EGL: eglCreateContext failed %s", egl_err()); return -1; }

    if (screen_create_event(&g_ev) != 0) { navlog("screen: create_event failed"); return -1; }

    /* a small hidden surface so that GL is usable before the first rect */
    if (create_surface(64, 64) != 0) return -1;
    screen_flush_context(g_sctx, 0);
    navlog("screen: window ready (%s, zorder %d, touch %s)", g_child ? "child of the HMI group" : "application window",
           g_zorder_want, cfg->touch ? "on" : "off");
    return 0;
}

void plat_shutdown(void)
{
    if (g_dpy != EGL_NO_DISPLAY) {
        destroy_surface();
        if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
        eglTerminate(g_dpy);
    }
    if (g_ev) screen_destroy_event(g_ev);
    if (g_win) screen_destroy_window(g_win);
    if (g_sctx) screen_destroy_context(g_sctx);
    free(g_displays);
    g_dpy = EGL_NO_DISPLAY; g_ev = NULL; g_win = NULL; g_sctx = NULL; g_displays = NULL;
}

int  plat_has_stencil(void) { return g_stencil; }
void plat_display_size(int *w, int *h) { *w = g_disp_w; *h = g_disp_h; }
int  plat_is_visible(void) { return g_visible || g_show_pending; }

int plat_set_rect(int x, int y, int w, int h)
{
    int pos[2];
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    if (w != g_w || h != g_h) {
        navlog("screen: size %dx%d -> %dx%d: new window (pipeline %d)", g_w, g_h, w, h, g_pipeline);
        g_x = x; g_y = y;                   /* rebuild_window places it there */
        if (rebuild_window(g_pipeline, w, h) == -2) return -1;
        return 0;
    }
    if (x != g_x || y != g_y) {
        pos[0] = x - g_parent_x; pos[1] = y - g_parent_y;   /* child: relative to the HMI window */
        if (screen_set_window_property_iv(g_win, SCREEN_PROPERTY_POSITION, pos) != 0)
            navlog("screen: set POSITION %d,%d failed, errno %d", x, y, errno);
        g_x = x; g_y = y;
        screen_flush_context(g_sctx, 0);
    }
    return 0;
}

void plat_set_visible(int visible)
{
    if (visible) {
        if (!g_visible) g_show_pending = 1;
        return;
    }
    g_show_pending = 0;
    if (g_visible) {
        set_iv(SCREEN_PROPERTY_VISIBLE, 0, "VISIBLE");
        screen_flush_context(g_sctx, 0);
        g_visible = 0;
    }
}

void plat_swap(void)
{
    if (!eglSwapBuffers(g_dpy, g_surf)) navlog("EGL: eglSwapBuffers failed %s", egl_err());
    if (g_show_pending) {
        g_show_pending = 0;
        g_visible = 1;
        set_iv(SCREEN_PROPERTY_VISIBLE, 1, "VISIBLE");
        screen_flush_context(g_sctx, 0);
    }
}

void plat_wait_events(int timeout_ms, plat_touch_fn fn, void *arg)
{
    unsigned long long tmo = (unsigned long long)(timeout_ms < 0 ? 0 : timeout_ms) * 1000000ULL;
    int first = 1;

    for (;;) {
        int type = SCREEN_EVENT_NONE;
        if (screen_get_event(g_sctx, g_ev, first ? tmo : 0) != 0) {
            navlog("screen: get_event failed, errno %d", errno);
            return;
        }
        first = 0;
        screen_get_event_property_iv(g_ev, SCREEN_PROPERTY_TYPE, &type);
        if (type == SCREEN_EVENT_NONE) return;

        if (type == SCREEN_EVENT_MTOUCH_TOUCH || type == SCREEN_EVENT_MTOUCH_MOVE ||
            type == SCREEN_EVENT_MTOUCH_RELEASE) {
            plat_touch_t t;
            int pos[2] = { 0, 0 }, id = 0;
            screen_get_event_property_iv(g_ev, SCREEN_PROPERTY_TOUCH_ID, &id);
            screen_get_event_property_iv(g_ev, SCREEN_PROPERTY_SOURCE_POSITION, pos);
            t.type = type == SCREEN_EVENT_MTOUCH_TOUCH ? TOUCH_DOWN :
                     type == SCREEN_EVENT_MTOUCH_MOVE ? TOUCH_MOVE : TOUCH_UP;
            t.id = id; t.x = pos[0]; t.y = pos[1];
            if (fn) fn(&t, arg);
        } else if (type == SCREEN_EVENT_POINTER) {
            static int down;
            plat_touch_t t;
            int pos[2] = { 0, 0 }, buttons = 0;
            screen_get_event_property_iv(g_ev, SCREEN_PROPERTY_BUTTONS, &buttons);
            screen_get_event_property_iv(g_ev, SCREEN_PROPERTY_SOURCE_POSITION, pos);
            t.id = 1000; t.x = pos[0]; t.y = pos[1];
            if (buttons & 1) { t.type = down ? TOUCH_MOVE : TOUCH_DOWN; down = 1; }
            else if (down) { t.type = TOUCH_UP; down = 0; }
            else continue;
            if (fn) fn(&t, arg);
        } else if (type == SCREEN_EVENT_CLOSE) {
            navlog("screen: CLOSE event");
        }
    }
}

void plat_set_zorder(int z)
{
    g_zorder_want = z;
    navlog("screen: zorder -> %d", z);
    set_iv(SCREEN_PROPERTY_ZORDER, z, "ZORDER");
    screen_flush_context(g_sctx, 0);
    g_fights = 0;
}

int plat_get_zorder(void) { return g_zorder_seen; }

void plat_check_window(void)
{
    int z = 0, vis = 0, pos[2] = { 0, 0 }, sz[2] = { 0, 0 };
    if (!g_win) return;
    screen_get_window_property_iv(g_win, SCREEN_PROPERTY_ZORDER, &z);
    screen_get_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &vis);
    screen_get_window_property_iv(g_win, SCREEN_PROPERTY_POSITION, pos);
    screen_get_window_property_iv(g_win, SCREEN_PROPERTY_SIZE, sz);
    g_zorder_seen = z;
    if (z != g_last_z || vis != g_last_vis || pos[0] != g_last_px || pos[1] != g_last_py) {
        navlog("screen: window now zorder %d visible %d at %d,%d size %dx%d (wanted zorder %d visible %d)",
               z, vis, pos[0], pos[1], sz[0], sz[1], g_zorder_want, g_visible);
        g_last_z = z; g_last_vis = vis; g_last_px = pos[0]; g_last_py = pos[1];
    }
    if (g_child) return;    /* the HMI stacks its group: do not fight it */
    if (z != g_zorder_want && !g_fights) {
        /* This Screen build reads 0 back whatever was set. It does not
         * matter: every value below the HMI's 100 leaves the window under
         * the HMI, which is where the stock map window is too. */
        navlog("screen: zorder reads back %d, wanted %d (informational)", z, g_zorder_want);
        g_fights = 1;
    }
    if (g_visible && !vis) {
        navlog("screen: window was hidden by someone else - showing again");
        set_iv(SCREEN_PROPERTY_VISIBLE, 1, "VISIBLE");
        screen_flush_context(g_sctx, 0);
    }
}

int plat_get_pipeline(void) { return g_pipeline; }

/*
 * Destroy the window and make a new one with buffers of the final size.
 * Resizing the buffers of an existing window is not enough on this system:
 * Screen keeps showing the old source area (64x64 from start-up) stretched
 * over the window, which gave the blurry, zoomed-in map after a cold boot.
 */
static int rebuild_window(int pipeline, int w, int h)
{
    int pos[2], rc = 0;
    int was_visible = g_visible || g_show_pending;
    destroy_surface();
    if (g_win) screen_destroy_window(g_win);
    g_win = NULL;
    g_visible = 0;
    g_show_pending = 0;
    g_w = g_h = 0;

    if (make_window(pipeline) != 0 || create_surface(w, h) != 0) {
        navlog("screen: window on pipeline %d failed - back to the framebuffer", pipeline);
        rc = -1;
        if (g_win) { destroy_surface(); screen_destroy_window(g_win); g_win = NULL; }
        g_w = g_h = 0;
        if (make_window(-1) != 0 || create_surface(w, h) != 0) return -2;
    }
    {
        int got = -1;
        screen_get_window_property_iv(g_win, SCREEN_PROPERTY_PIPELINE, &got);
        navlog("screen: window pipeline now %d", got);
    }
    if (g_x >= 0 || g_y >= 0) {
        pos[0] = g_x - g_parent_x; pos[1] = g_y - g_parent_y;
        screen_set_window_property_iv(g_win, SCREEN_PROPERTY_POSITION, pos);
    }
    screen_flush_context(g_sctx, 0);
    /* shown again by the next plat_swap, once a frame is in the new buffers */
    g_show_pending = was_visible;
    return rc;
}

int plat_set_pipeline(int pipeline)
{
    int w = g_w > 0 ? g_w : 64, h = g_h > 0 ? g_h : 64;
    navlog("screen: pipeline %d -> %d: new window, surface %dx%d", g_pipeline, pipeline, w, h);
    return rebuild_window(pipeline, w, h);
}
