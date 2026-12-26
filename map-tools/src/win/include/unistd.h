#ifndef MM_UNISTD_H
#define MM_UNISTD_H
#include "_mm_crt.h"
typedef long long ssize_t;
typedef long long off_t;
MM_IMP int _read(int, void *, unsigned int);
MM_IMP int _close(int);
MM_IMP long long _lseeki64(int, long long, int);
#define read(fd, b, n) ((ssize_t)_read((fd), (b), (unsigned int)(n)))
#define close(fd) _close(fd)
#define lseek(fd, o, w) _lseeki64((fd), (long long)(o), (w))
#endif
