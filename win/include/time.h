#pragma once
#include "_crt.h"
#ifdef _WIN64
typedef long long time_t;   /* msvcrt x64: time() is 64-bit */
#else
typedef long time_t;
#endif
struct tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; };
_CRTIMP time_t __cdecl time(time_t *);
_CRTIMP struct tm *__cdecl localtime(const time_t *);
