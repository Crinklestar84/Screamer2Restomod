#pragma once
#include "_crt.h"
typedef struct _iobuf { char *_ptr; int _cnt; char *_base; int _flag; int _file; int _charbuf; int _bufsiz; char *_tmpfname; } FILE;
_CRTIMP FILE *__cdecl __iob_func(void);
#define stdin  (&__iob_func()[0])
#define stdout (&__iob_func()[1])
#define stderr (&__iob_func()[2])
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define EOF (-1)
_CRTIMP FILE *__cdecl fopen(const char *, const char *);
_CRTIMP size_t __cdecl fread(void *, size_t, size_t, FILE *);
_CRTIMP size_t __cdecl fwrite(const void *, size_t, size_t, FILE *);
_CRTIMP int __cdecl fseek(FILE *, long, int);
_CRTIMP long __cdecl ftell(FILE *);
_CRTIMP int __cdecl fclose(FILE *);
_CRTIMP int __cdecl fflush(FILE *);
_CRTIMP int __cdecl fprintf(FILE *, const char *, ...);
_CRTIMP int __cdecl vfprintf(FILE *, const char *, va_list);
_CRTIMP int __cdecl fputc(int, FILE *);
_CRTIMP int __cdecl putchar(int);
_CRTIMP int __cdecl printf(const char *, ...);
_CRTIMP int __cdecl sprintf(char *, const char *, ...);
_CRTIMP int __cdecl sscanf(const char *, const char *, ...);
_CRTIMP char *__cdecl fgets(char *, int, FILE *);
_CRTIMP int __cdecl remove(const char *);
_CRTIMP int __cdecl rename(const char *, const char *);
_CRTIMP int __cdecl _vsnprintf(char *, size_t, const char *, va_list);
int __cdecl s2_snprintf(char *, size_t, const char *, ...);
int __cdecl s2_vsnprintf(char *, size_t, const char *, va_list);
#define snprintf s2_snprintf
#define vsnprintf s2_vsnprintf
#define perror(s) ((void)0)
