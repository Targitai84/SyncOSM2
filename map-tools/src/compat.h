#ifndef MAPTOOLS_COMPAT_H
#define MAPTOOLS_COMPAT_H
/* Linux (testing) and Windows (msvcrt.dll, built with clang) differences */
#ifndef _WIN32
#  define _FILE_OFFSET_BITS 64
#endif
#include <stdio.h>
#include <time.h>
#if defined(_WIN32) && defined(MAPMAKER_MINGW)
#  define xfseek64(f, o, w) _fseeki64((f), (o), (w))
#  define xftell64(f)       _ftelli64((f))
#  define strdup            _strdup
#elif defined(_WIN32)
#  define xfseek64(f, o, w) mm_fseek64((f), (o), (w))
#  define xftell64(f)       mm_ftell64(f)
#  define strdup            _strdup
#else
#  define xfseek64(f, o, w) fseeko((f), (off_t)(o), (w))
#  define xftell64(f)       ((long long)ftello(f))
#endif
static inline double clock_s(void) { return (double)time(NULL); }

/* ---- threading ---- */
#ifdef MM_NO_THREADS
#  define MM_TLS
typedef int mm_thread_t;
typedef int mm_mutex_t;
#else
#  ifdef _MSC_VER
#    define MM_TLS __declspec(thread)
#  else
#    define MM_TLS __thread
#  endif
#  ifdef _WIN32
typedef void *mm_thread_t;
typedef void *mm_mutex_t;
#  else
#    include <pthread.h>
typedef pthread_t mm_thread_t;
typedef pthread_mutex_t mm_mutex_t;
#  endif
#endif

int  mm_thread_create(mm_thread_t *t, void *(*func)(void *), void *arg);
void mm_thread_join(mm_thread_t t);
void mm_mutex_init(mm_mutex_t *m);
void mm_mutex_lock(mm_mutex_t *m);
void mm_mutex_unlock(mm_mutex_t *m);
void mm_mutex_destroy(mm_mutex_t *m);
int  mm_cpu_count(void);
#endif
