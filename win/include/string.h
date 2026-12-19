#pragma once
#include "_crt.h"
_CRTIMP void *__cdecl memcpy(void *, const void *, size_t);
_CRTIMP void *__cdecl memmove(void *, const void *, size_t);
_CRTIMP void *__cdecl memset(void *, int, size_t);
_CRTIMP int __cdecl memcmp(const void *, const void *, size_t);
_CRTIMP size_t __cdecl strlen(const char *);
_CRTIMP char *__cdecl strcpy(char *, const char *);
_CRTIMP char *__cdecl strcat(char *, const char *);
_CRTIMP char *__cdecl strncat(char *, const char *, size_t);
_CRTIMP char *__cdecl strncpy(char *, const char *, size_t);
_CRTIMP char *__cdecl strchr(const char *, int);
_CRTIMP char *__cdecl strrchr(const char *, int);
_CRTIMP char *__cdecl strstr(const char *, const char *);
_CRTIMP int __cdecl strcmp(const char *, const char *);
_CRTIMP int __cdecl strncmp(const char *, const char *, size_t);
_CRTIMP int __cdecl _stricmp(const char *, const char *);
_CRTIMP int __cdecl _strnicmp(const char *, const char *, size_t);
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
char *strtok_r(char *, const char *, char **);
_CRTIMP size_t __cdecl strcspn(const char *, const char *);
char *strcasestr(const char *, const char *);
