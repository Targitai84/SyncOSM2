#ifndef PLAT_H
#define PLAT_H

/*
 * Window + EGL + input. plat_qnx.c: QNX Screen on the head unit.
 */

typedef struct {
    int zorder;
    int display;        /* -1: system default */
    int pipeline;       /* -1: system default */
    int msaa;           /* 0, 2, 4 */
    int touch;          /* 1: window takes touches, 0: insensitive */
    int swap_interval;
    char join_group[128];   /* "auto" (default), "off" or a Screen group name */
} plat_cfg_t;

enum { TOUCH_DOWN = 0, TOUCH_MOVE = 1, TOUCH_UP = 2 };

typedef struct {
    int type;
    int id;
    int x, y;           /* window pixels, origin top-left */
} plat_touch_t;

typedef void (*plat_touch_fn)(const plat_touch_t *ev, void *arg);

int  plat_init(const plat_cfg_t *cfg);
void plat_shutdown(void);

int  plat_has_stencil(void);
void plat_display_size(int *w, int *h);

/* place/resize the window (display pixels); recreates the surface if the
 * size changed. Returns 0 on success. */
int  plat_set_rect(int x, int y, int w, int h);
/* visible==1 takes effect after the next plat_swap (no garbage on screen) */
void plat_set_visible(int visible);
int  plat_is_visible(void);

/* wait up to timeout_ms for input; touch events go to fn */
void plat_wait_events(int timeout_ms, plat_touch_fn fn, void *arg);

void plat_swap(void);

/* change the z-order of the window at run time */
void plat_set_zorder(int z);
/* read the real window properties back; logs when someone else changed
 * them and re-applies the z-order we want. Call about once a second. */
void plat_check_window(void);
int  plat_get_zorder(void);         /* the value read back last (or wanted) */
/* move the window to a hardware pipeline (-1: default); recreates the surface */
int  plat_set_pipeline(int pipeline);
int  plat_get_pipeline(void);
/* log every window on the display (diagnostics) */
void plat_log_windows(void);
/* 1 when the window is a child of the HMI's window group */
int  plat_is_child(void);

#endif
