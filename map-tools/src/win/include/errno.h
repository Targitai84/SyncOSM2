#ifndef MM_ERRNO_H
#define MM_ERRNO_H
__declspec(dllimport) int *_errno(void);
#define errno (*_errno())
#define EINTR 4
#define EAGAIN 11
#endif
