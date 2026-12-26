#ifndef LABELS_H
#define LABELS_H

#include "render.h"

/*
 * Per-frame label layout: town names, street names along the street,
 * one-way arrows, river names and house numbers. Labels are placed by
 * priority (towns first, house numbers last) and never overlap.
 * Call after render_frame() with the same cell list.
 */
void labels_frame(const camera_t *cam, tile_t **tiles, int n, int *placed);

/* the POI icons placed by the last labels_frame(): screen points (y down)
 * and their SC_POI_* classes; drawn with render_pois() */
int labels_pois(const float **sxy, const unsigned char **cls);

/* free the label buffers (call at shutdown) */
void labels_shutdown(void);

#endif
