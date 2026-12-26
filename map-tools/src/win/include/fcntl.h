#ifndef MM_FCNTL_H
#define MM_FCNTL_H
#include "_mm_crt.h"
#define O_RDONLY 0x0000
#define O_BINARY 0x8000
MM_IMP int _open(const char *, int, ...);
#define open(p, f) _open((p), (f) | O_BINARY)
#endif
