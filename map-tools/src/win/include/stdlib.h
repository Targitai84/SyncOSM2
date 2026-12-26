#ifndef MM_STDLIB_H
#define MM_STDLIB_H
#include "_mm_crt.h"
MM_IMP void *malloc(size_t);
MM_IMP void *calloc(size_t, size_t);
MM_IMP void *realloc(void *, size_t);
MM_IMP void free(void *);
MM_IMP void exit(int);
MM_IMP void abort(void);
MM_IMP int atoi(const char *);
MM_IMP long atol(const char *);
MM_IMP double atof(const char *);
MM_IMP double strtod(const char *, char **);
MM_IMP long strtol(const char *, char **, int);
MM_IMP unsigned long strtoul(const char *, char **, int);
MM_IMP void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
MM_IMP char *getenv(const char *);
MM_IMP int abs(int);
MM_IMP long labs(long);
#endif
