/* Startup and the few C functions msvcrt.dll lacks (Windows build of the
 * map tools, see build_win.sh). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>

int _fltused = 0x9875;

__declspec(dllimport) int __getmainargs(int *, char ***, char ***, int, int *);
__declspec(dllimport) int _vsnprintf(char *, size_t, const char *, va_list);
__declspec(dllimport) int _vscprintf(const char *, va_list);

int main(int, char **);

int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    int need, r;
    va_list ap2;
    va_copy(ap2, ap);
    need = _vscprintf(fmt, ap2);
    va_end(ap2);
    if (n > 0) {
        r = _vsnprintf(buf, n, fmt, ap);
        if (r < 0 || (size_t)r >= n) buf[n - 1] = 0;
    }
    return need;
}

int snprintf(char *buf, size_t n, const char *fmt, ...)
{
    int r;
    va_list ap;
    va_start(ap, fmt);
    r = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int stat(const char *path, struct stat *st)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    st->st_size = mm_ftell64(f);
    fclose(f);
    return 0;
}

double hypot(double a, double b) { return sqrt(a * a + b * b); }

/* _fseeki64/_ftelli64 are missing from older msvcrt.dll; fpos_t is a
   64-bit byte offset in every msvcrt, so fgetpos/fsetpos do the job */
long long mm_ftell64(FILE *f)
{
    fpos_t p;
    return fgetpos(f, &p) == 0 ? (long long)p : -1;
}

int mm_fseek64(FILE *f, long long off, int whence)
{
    fpos_t p;
    if (whence == SEEK_SET) { p = off; return fsetpos(f, &p); }
    if (whence == SEEK_END && off == 0) return fseek(f, 0, SEEK_END);
    if (fgetpos(f, &p) != 0) return -1;
    if (whence == SEEK_END) {
        if (fseek(f, 0, SEEK_END) != 0 || fgetpos(f, &p) != 0) return -1;
    }
    p += off;
    return fsetpos(f, &p);
}

char *strtok_r(char *s, const char *d, char **save)
{
    char *e;
    if (!s) s = *save;
    s += strspn(s, d);
    if (!*s) { *save = s; return NULL; }
    e = s + strcspn(s, d);
    if (*e) *e++ = '\0';
    *save = e;
    return s;
}

void mainCRTStartup(void)
{
    int argc = 0, si = 0;
    char **argv = 0, **env = 0;
    __getmainargs(&argc, &argv, &env, 0, &si);
    exit(main(argc, argv));
}
