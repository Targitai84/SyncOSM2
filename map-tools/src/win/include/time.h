#ifndef MM_TIME_H
#define MM_TIME_H
#include "_mm_crt.h"
typedef long long time_t;
MM_IMP time_t _time64(time_t *);
#define time(t) _time64(t)
#endif
