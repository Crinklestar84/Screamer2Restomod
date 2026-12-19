#pragma once
#include "_crt.h"
_CRTIMP double __cdecl pow(double, double);
_CRTIMP double __cdecl exp(double);
_CRTIMP double __cdecl floor(double);
_CRTIMP double __cdecl ceil(double);
_CRTIMP double __cdecl fabs(double);
_CRTIMP double __cdecl log(double);
_CRTIMP double __cdecl sqrt(double);
static inline float powf(float a, float b) { return (float)pow(a, b); }
static inline float expf(float a) { return (float)exp(a); }
static inline float floorf(float a) { return (float)floor(a); }
static inline float ceilf(float a) { return (float)ceil(a); }
static inline float fabsf(float a) { return a < 0 ? -a : a; }
static inline float fminf(float a, float b) { return a < b ? a : b; }
static inline float fmaxf(float a, float b) { return a > b ? a : b; }
static inline float log2f(float a) { return (float)(log(a) / 0.6931471805599453); }
