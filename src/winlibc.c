/* Small libc helpers missing from msvcrt.dll (Windows build only). */
#ifdef _WIN32
#include <stdio.h>
#include <string.h>
#include <ctype.h>
int __cdecl s2_vsnprintf(char *b, size_t n, const char *f, va_list ap)
{
    if (!n) return 0;
    int r = _vsnprintf(b, n, f, ap);
    if (r < 0 || (size_t)r >= n) { b[n - 1] = 0; if (r < 0) r = (int)n - 1; }
    return r;
}
int __cdecl s2_snprintf(char *b, size_t n, const char *f, ...)
{
    va_list ap; va_start(ap, f); int r = s2_vsnprintf(b, n, f, ap); va_end(ap); return r;
}
char *strtok_r(char *s, const char *delim, char **save)
{
    if (!s) s = *save;
    while (*s && strchr(delim, *s)) s++;
    if (!*s) { *save = s; return NULL; }
    char *e = s; while (*e && !strchr(delim, *e)) e++;
    if (*e) *e++ = 0;
    *save = e; return s;
}
char *strcasestr(const char *h, const char *n)
{
    size_t l = strlen(n);
    for (; *h; h++) if (!_strnicmp(h, n, l)) return (char *)h;
    return NULL;
}
#endif
