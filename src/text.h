#ifndef TEXT_H
#define TEXT_H

/*
 * Map labels from a signed-distance-field glyph atlas (syncosm_font.bin, made
 * by tools/make_font.py). Glyph quads are collected per frame into a few
 * size classes and drawn in two passes: a halo, then the text.
 */

#include <stdint.h>

enum { TC_HOUSE, TC_ARROW, TC_STREET, TC_RIVER, TC_TOWN_S, TC_TOWN_M, TC_TOWN_L, TC_COUNT };

typedef struct {
    float    px;            /* text size in screen pixels */
    float    halo_px;       /* halo width */
    float    weight;        /* edge shift: >0 bolder */
    uint32_t fill, halo;    /* 0xAARRGGBB */
} text_class_t;

/* active label classes; style.c fills them from the current theme */
extern text_class_t g_text_classes[TC_COUNT];

int   text_init(const char *const *paths, int npaths);   /* 0: font loaded */
int   text_ready(void);
void  text_shutdown(void);

/* UTF-8 helpers */
int   text_decode(const char **s);                        /* next codepoint, 0 at end */

/* advance width of a string at size px */
float text_width(const char *utf8, float px);

/* Frame building. Positions are screen pixels, y down. */
void  text_begin(void);
/* glyph centred at (cx, cy) on the baseline-centre line, rotated by angle
 * (radians, screen space, clockwise positive because y is down) */
void  text_glyph(int cls, int cp, float cx, float cy, float angle);
/* straight string with its centre at (cx, cy) */
void  text_string(int cls, const char *utf8, float cx, float cy);
void  text_draw(int screen_w, int screen_h);
/* draw the last text_draw batch again through a pixel affine transform
 * m = { a, b, c, d, e, f }: x' = a x + b y + c, y' = d x + e y + f */
void  text_redraw(int screen_w, int screen_h, const float *m);

/* glyph advance for one codepoint at size px */
float text_advance(int cp, float px);

#endif
