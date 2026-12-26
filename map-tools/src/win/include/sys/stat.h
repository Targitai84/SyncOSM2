#ifndef MM_SYS_STAT_H
#define MM_SYS_STAT_H
#include "../_mm_crt.h"
struct stat { long long st_size; };
int stat(const char *, struct stat *);   /* crt.c: size only */
#endif
