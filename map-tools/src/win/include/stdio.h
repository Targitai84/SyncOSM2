#ifndef MM_STDIO_H
#define MM_STDIO_H
#include "_mm_crt.h"
typedef struct _iobuf { char *_ptr; int _cnt; char *_base; int _flag; int _file; int _charbuf; int _bufsiz; char *_tmpfname; } FILE;
MM_IMP FILE *__iob_func(void);
#define stdin  (&__iob_func()[0])
#define stdout (&__iob_func()[1])
#define stderr (&__iob_func()[2])
#define EOF (-1)
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define _IOFBF 0x0000
#define _IOLBF 0x0040
#define _IONBF 0x0004
MM_IMP FILE *fopen(const char *, const char *);
MM_IMP int fclose(FILE *);
MM_IMP size_t fread(void *, size_t, size_t, FILE *);
MM_IMP size_t fwrite(const void *, size_t, size_t, FILE *);
MM_IMP int fseek(FILE *, long, int);
MM_IMP long ftell(FILE *);
typedef long long fpos_t;
MM_IMP int fgetpos(FILE *, fpos_t *);
MM_IMP int fsetpos(FILE *, const fpos_t *);
/* 64-bit seek/tell through calls every msvcrt.dll has (crt.c) */
int mm_fseek64(FILE *, long long, int);
long long mm_ftell64(FILE *);
MM_IMP int fflush(FILE *);
MM_IMP int fputc(int, FILE *);
MM_IMP int fputs(const char *, FILE *);
MM_IMP char *fgets(char *, int, FILE *);
MM_IMP int setvbuf(FILE *, char *, int, size_t);
MM_IMP int printf(const char *, ...);
MM_IMP int fprintf(FILE *, const char *, ...);
MM_IMP int vprintf(const char *, va_list);
MM_IMP int vfprintf(FILE *, const char *, va_list);
MM_IMP int sprintf(char *, const char *, ...);
MM_IMP int sscanf(const char *, const char *, ...);
MM_IMP int remove(const char *);
MM_IMP int rename(const char *, const char *);
int snprintf(char *, size_t, const char *, ...);      /* crt.c */
int vsnprintf(char *, size_t, const char *, va_list); /* crt.c */
#endif
