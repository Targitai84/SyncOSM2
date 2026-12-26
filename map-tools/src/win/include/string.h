#ifndef MM_STRING_H
#define MM_STRING_H
#include "_mm_crt.h"
MM_IMP void *memcpy(void *, const void *, size_t);
MM_IMP void *memmove(void *, const void *, size_t);
MM_IMP void *memset(void *, int, size_t);
MM_IMP int memcmp(const void *, const void *, size_t);
MM_IMP void *memchr(const void *, int, size_t);
MM_IMP size_t strlen(const char *);
MM_IMP int strcmp(const char *, const char *);
MM_IMP int strncmp(const char *, const char *, size_t);
MM_IMP char *strcpy(char *, const char *);
MM_IMP char *strncpy(char *, const char *, size_t);
MM_IMP char *strcat(char *, const char *);
MM_IMP char *strncat(char *, const char *, size_t);
MM_IMP char *strchr(const char *, int);
MM_IMP char *strrchr(const char *, int);
MM_IMP char *strstr(const char *, const char *);
MM_IMP size_t strcspn(const char *, const char *);
MM_IMP size_t strspn(const char *, const char *);
char *strtok_r(char *, const char *, char **);   /* crt.c */
MM_IMP char *_strdup(const char *);
MM_IMP char *strerror(int);
#endif
