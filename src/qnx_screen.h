/*
 * qnx_screen.h -- the part of the QNX Screen API that syncosm uses.
 *
 * QNX SDP 6.5.0 ships EGL/GLES2 headers but not <screen/screen.h>; the
 * library itself (libscreen.so.1) is on the head unit. The declarations
 * below are written from the public QNX Screen reference
 * (qnx.com/developers/docs, 6.6.0 and 7.1 give identical numbers), and only
 * contain what this program calls. If a real screen.h is available, build
 * with -DSYNCOSM_SYSTEM_SCREEN_H and it is used instead.
 */
#ifndef SYNCOSM_QNX_SCREEN_H
#define SYNCOSM_QNX_SCREEN_H

#ifdef SYNCOSM_SYSTEM_SCREEN_H
#include <screen/screen.h>
#else

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _screen_context *screen_context_t;
typedef struct _screen_window  *screen_window_t;
typedef struct _screen_display *screen_display_t;
typedef struct _screen_event   *screen_event_t;

/* context types */
#define SCREEN_APPLICATION_CONTEXT      0
#define SCREEN_WINDOW_MANAGER_CONTEXT   (1 << 0)

/* window types */
#define SCREEN_APPLICATION_WINDOW       0
#define SCREEN_CHILD_WINDOW             1

/* properties (Screen property types) */
#define SCREEN_PROPERTY_BUFFER_SIZE     5
#define SCREEN_PROPERTY_BUTTONS         6
#define SCREEN_PROPERTY_DISPLAY         11
#define SCREEN_PROPERTY_FORMAT          14
#define SCREEN_PROPERTY_PIPELINE        17
#define SCREEN_PROPERTY_GROUP           18
#define SCREEN_PROPERTY_ID_STRING       20
#define SCREEN_PROPERTY_OWNER_PID       31
#define SCREEN_PROPERTY_POSITION        35
#define SCREEN_PROPERTY_SIZE            40
#define SCREEN_PROPERTY_SOURCE_POSITION 41
#define SCREEN_PROPERTY_SWAP_INTERVAL   45
#define SCREEN_PROPERTY_TRANSPARENCY    46
#define SCREEN_PROPERTY_TYPE            47
#define SCREEN_PROPERTY_USAGE           48
#define SCREEN_PROPERTY_VISIBLE         51
#define SCREEN_PROPERTY_ZORDER          54
#define SCREEN_PROPERTY_SENSITIVITY     57
#define SCREEN_PROPERTY_DISPLAY_COUNT   59
#define SCREEN_PROPERTY_DISPLAYS        60
#define SCREEN_PROPERTY_ATTACHED        64
#define SCREEN_PROPERTY_TOUCH_ID        73
#define SCREEN_PROPERTY_WINDOW_COUNT    108
#define SCREEN_PROPERTY_WINDOWS         109

/* pixel formats */
#define SCREEN_FORMAT_RGBA8888          8
#define SCREEN_FORMAT_RGBX8888          9

/* usage flags */
#define SCREEN_USAGE_OPENGL_ES2         (1 << 5)
#define SCREEN_USAGE_OVERLAY            (1 << 10)

/* transparency */
#define SCREEN_TRANSPARENCY_SOURCE      0
#define SCREEN_TRANSPARENCY_NONE        4

/* sensitivity */
#define SCREEN_SENSITIVITY_TEST         0
#define SCREEN_SENSITIVITY_ALWAYS       1
#define SCREEN_SENSITIVITY_NEVER        2
#define SCREEN_SENSITIVITY_NO_FOCUS     3

/* event types */
#define SCREEN_EVENT_NONE               0
#define SCREEN_EVENT_CLOSE              3
#define SCREEN_EVENT_POINTER            6
#define SCREEN_EVENT_MTOUCH_TOUCH       100
#define SCREEN_EVENT_MTOUCH_MOVE        101
#define SCREEN_EVENT_MTOUCH_RELEASE     102

int screen_create_context(screen_context_t *pctx, int flags);
int screen_destroy_context(screen_context_t ctx);
int screen_flush_context(screen_context_t ctx, int flags);
int screen_get_context_property_iv(screen_context_t ctx, int pname, int *param);
int screen_get_context_property_pv(screen_context_t ctx, int pname, void **param);

int screen_get_display_property_iv(screen_display_t disp, int pname, int *param);
int screen_get_display_property_cv(screen_display_t disp, int pname, int len, char *param);

int screen_create_window(screen_window_t *pwin, screen_context_t ctx);
int screen_create_window_type(screen_window_t *pwin, screen_context_t ctx, int type);
int screen_join_window_group(screen_window_t win, const char *name);
int screen_destroy_window(screen_window_t win);
int screen_create_window_buffers(screen_window_t win, int count);
int screen_destroy_window_buffers(screen_window_t win);
int screen_set_window_property_iv(screen_window_t win, int pname, const int *param);
int screen_set_window_property_cv(screen_window_t win, int pname, int len, const char *param);
int screen_set_window_property_pv(screen_window_t win, int pname, void **param);
int screen_get_window_property_iv(screen_window_t win, int pname, int *param);
int screen_get_window_property_cv(screen_window_t win, int pname, int len, char *param);

int screen_create_event(screen_event_t *pev);
int screen_destroy_event(screen_event_t ev);
int screen_get_event(screen_context_t ctx, screen_event_t ev, unsigned long long timeout_ns);
int screen_get_event_property_iv(screen_event_t ev, int pname, int *param);

#ifdef __cplusplus
}
#endif

#endif /* SYNCOSM_SYSTEM_SCREEN_H */
#endif /* SYNCOSM_QNX_SCREEN_H */
