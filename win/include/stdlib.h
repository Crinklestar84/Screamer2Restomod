#pragma once
#include "_crt.h"
_CRTIMP void *__cdecl malloc(size_t);
_CRTIMP void *__cdecl calloc(size_t, size_t);
_CRTIMP void *__cdecl realloc(void *, size_t);
_CRTIMP void __cdecl free(void *);
_CRTIMP int __cdecl atoi(const char *);
_CRTIMP char *__cdecl getenv(const char *);
_CRTIMP int __cdecl _putenv(const char *);
_CRTIMP double __cdecl atof(const char *);
_CRTIMP void __cdecl exit(int);
_CRTIMP void __cdecl _exit(int);
_CRTIMP int __cdecl abs(int);
