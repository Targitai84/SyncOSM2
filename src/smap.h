#ifndef SMAP_H
#define SMAP_H
/*
 * SyncOSM 2.0 maps (docs/FORMAT.md): every folder with an index.smi under
 * the maps folder is a map. index.smi is read at start (header, map info,
 * region list: kilobytes); a region file is opened when one of its blocks
 * is needed, and at most SMAP_MAX_OPEN regions stay open, the least recently
 * used one is closed first.
 *
 * Directories are NOT loaded into RAM: a block is found by binary search of
 * the directory directly in the file (header + 4 cached 4 KB pages of the
 * directory per open file). Blocks are read with pread (no mmap: QNX reads a
 * mapped file on a USB stick completely) and inflated into a malloc'ed
 * buffer. Thread safe.
 */

#include <stddef.h>
#include <stdint.h>
#include "smformat.h"

#define SMAP_MAX_MAPS 16
#define SMAP_MAX_OPEN 24

/* scans <root>/<folder>/index.smi for each root; returns the number of maps */
int  smap_init(const char *const *roots, int nroots);
void smap_shutdown(void);

int  smap_count(void);
const sm_info_t *smap_info(int m);
void smap_bbox(int m, int32_t *bb);          /* x0,y0,x1,y1 */
int  smap_lang_part(int m, const char *lang); /* name part for a UI language: 0 main, 1.. extra */
/* one part of a 0x1F name: UI language, then the main (native) name, then
 * English, then the first non-empty part; *out_len = 0 when s is empty */
const char *smap_name_pick(const char *s, size_t len, int m, const char *lang, size_t *out_len);
/* 1: an unofficial map whose extent overlaps an official map */
int  smap_overlaps_official(int m);

/* version.txt next to index.smi: when and from what the map was built */
const char *smap_ver_created(int m);         /* "YYYY-MM-DD HH:MM:SS" or "" */
const char *smap_ver_origin(int m);          /* "official", "unofficial", "mixed" or "" */
const char *smap_ver_name(int m);            /* e.g. "Moldova Geofabrik", "" */

/* the block (uncompressed, caller frees). NULL and *len = 0: not in the map;
 * NULL and *len = 1: read error */
uint8_t *smap_read(int m, int kind, uint64_t key, size_t *len);

/* a block of a given region (streets of a town, POIs, cameras) */
uint8_t *smap_read_region(int m, int r, int kind, uint64_t key, size_t *len);
int  smap_nregions(int m);

/* the region file that holds a point / a quadtree square (-1: none) */
int  smap_region_of(int m, int32_t x, int32_t y);
const sm_region_t *smap_region(int m, int r);

/* the mg projection (navit's spherical Mercator) */
void bm_geo_to_mg(double lat, double lon, double *x, double *y);
void bm_mg_to_geo(double x, double y, double *lat, double *lon);

typedef struct { int open_regions; size_t dir_bytes; unsigned long reads, read_kb; } smap_stats_t;
void smap_stats(smap_stats_t *s);

#endif
