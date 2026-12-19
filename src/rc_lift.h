/* Support of the lifted functions (src/rc_lift_gen.c, made by tools/s2lift.py): the x87 code of generated functions as
 * C on doubles. Memory operands go through rc_fp (test-mode checks, physics probe) as in the generated code.
 * The transcendental instructions run on the hardware x87 (same results as the original); +, -, *, /, sqrt in SSE double
 * (the original computes in x87 extended precision: results can differ in the last bits). */
#ifndef RC_LIFT_H
#define RC_LIFT_H
#include "runtime.h"
#include "rc_runtime.h"
#include <string.h>

typedef struct { uint32_t le; RcFn fn; } RcLift;
extern const RcLift rc_lifts[];
extern const int rc_nlifts;

static inline double x87_pop(void) { double v; __asm__ volatile("fstpl %0" : "=m"(v) :: "memory"); return v; }
static inline void x87_push(double v) { __asm__ volatile("fldl %0" :: "m"(v) : "memory"); }
static inline uint16_t x87_getcw(void) { uint16_t w; __asm__ volatile("fnstcw %0" : "=m"(w)); return w; }
static inline void x87_setcw(uint16_t w) { __asm__ volatile("fldcw %0" :: "m"(w)); }

static inline double LDF32(uint32_t a) { float f; memcpy(&f, rc_fp(a, 4, 0), 4); return f; }
static inline double LDF64(uint32_t a) { double f; memcpy(&f, rc_fp(a, 8, 0), 8); return f; }
static inline double LDI16(uint32_t a) { int16_t v; memcpy(&v, rc_fp(a, 2, 0), 2); return v; }
static inline double LDI32(uint32_t a) { int32_t v; memcpy(&v, rc_fp(a, 4, 0), 4); return v; }
static inline double LDI64(uint32_t a) { int64_t v; memcpy(&v, rc_fp(a, 8, 0), 8); return (double)v; }
static inline double LDF80(uint32_t a) { double v; uint8_t *p = rc_fp(a, 10, 0); __asm__ volatile("fldt (%1)\n\tfstpl %0" : "=m"(v) : "r"(p) : "memory"); return v; }
static inline void STF32(uint32_t a, double x) { float f = (float)x; memcpy(rc_fp(a, 4, 1), &f, 4); }
static inline void STF64(uint32_t a, double x) { memcpy(rc_fp(a, 8, 1), &x, 8); }
static inline void STF80(uint32_t a, double x) { uint8_t *p = rc_fp(a, 10, 1); __asm__ volatile("fldl %1\n\tfstpt (%0)" :: "r"(p), "m"(x) : "memory"); }
/* rounding without libm (the build has no trunc / rint): exact for |x| < 2^52, larger values are integers already */
static inline double l_trunc(double x) { return __builtin_fabs(x) < 4503599627370496.0 ? (double)(int64_t)x : x; }
static inline double l_floor(double x) { double t = l_trunc(x); return t > x ? t - 1.0 : t; }
static inline double l_ceil(double x) { double t = l_trunc(x); return t < x ? t + 1.0 : t; }
static inline double l_rint(double x)
{
    if (!(__builtin_fabs(x) < 4503599627370496.0)) return x;
    volatile double big = x < 0 ? -4503599627370496.0 : 4503599627370496.0;
    volatile double y = x + big; return y - big;   /* nearest even, the SSE default */
}
/* integer conversion by the rounding field of the control word; out of range: the integer indefinite value */
static inline int64_t x87_round(double x, uint16_t cw)
{
    double r;
    switch ((cw >> 10) & 3) {
    case 0: r = l_rint(x); break;   /* SSE default: nearest even */
    case 1: r = l_floor(x); break;
    case 2: r = l_ceil(x); break;
    default: r = l_trunc(x); break;
    }
    if (!(r >= -9.2233720368547758e18 && r < 9.2233720368547758e18)) return INT64_MIN;
    return (int64_t)r;
}
static inline void sti(uint32_t a, double x, uint16_t cw, int n)
{
    int64_t v = x87_round(x, cw);
    if (n == 2) { int16_t w = (v >= -32768 && v <= 32767) ? (int16_t)v : (int16_t)0x8000; memcpy(rc_fp(a, 2, 1), &w, 2); }
    else if (n == 4) { int32_t w = (v >= INT32_MIN && v <= INT32_MAX) ? (int32_t)v : INT32_MIN; memcpy(rc_fp(a, 4, 1), &w, 4); }
    else memcpy(rc_fp(a, 8, 1), &v, 8);
}
#define STI16(a, x) sti((a), (x), fcw, 2)
#define STI32(a, x) sti((a), (x), fcw, 4)
#define STI64(a, x) sti((a), (x), fcw, 8)
static inline uint16_t ldcw(uint32_t a) { uint16_t w; memcpy(&w, rc_fp(a, 2, 0), 2); x87_setcw(w); return w; }
#define LDCW(a) ldcw(a)
static inline void STCW(uint32_t a, uint16_t w) { memcpy(rc_fp(a, 2, 1), &w, 2); }
static inline void STSW(uint32_t a, uint32_t sw) { uint16_t w = (uint16_t)sw; memcpy(rc_fp(a, 2, 1), &w, 2); }
/* FCOM status bits: C0 = below, C3 = equal, all three = unordered */
static inline uint32_t FCMP(double a, double b) { return a > b ? 0 : a < b ? 0x100 : a == b ? 0x4000 : 0x4500; }
static inline double FRND(double x, uint16_t cw)
{
    switch ((cw >> 10) & 3) { case 0: return l_rint(x); case 1: return l_floor(x); case 2: return l_ceil(x); default: return l_trunc(x); }
}
#define SQRT(x) __builtin_sqrt(x)
#define FABS(x) __builtin_fabs(x)
/* sin / cos / tan / one partial remainder step on the hardware, status word (C0..C3) returned as the original sees it */
static inline uint16_t x87_hwsw(void) { uint16_t w; __asm__ volatile("fnstsw %0" : "=m"(w)); return w; }
/* condition bits of the hardware status word (FLDENV: the only way to write them) */
static inline void x87_setsw(uint32_t sw)
{
    uint8_t env[28]; uint16_t w;
    __asm__ volatile("fnstenv %0" : "=m"(env));
    memcpy(&w, env + 4, 2); w = (uint16_t)((w & ~0x4700u) | (sw & 0x4700u)); memcpy(env + 4, &w, 2);
    __asm__ volatile("fldenv %0" :: "m"(env));
}
static inline uint32_t x87_top(void) { return (x87_hwsw() >> 11) & 7; }
static inline double x87_1(double x, int op, uint32_t *sw)
{
    double r; uint16_t w;
    switch (op) {
    case 0: __asm__ volatile("fldl %2\n\tfsin\n\tfnstsw %1\n\tfstpl %0" : "=m"(r), "=m"(w) : "m"(x)); break;
    case 1: __asm__ volatile("fldl %2\n\tfcos\n\tfnstsw %1\n\tfstpl %0" : "=m"(r), "=m"(w) : "m"(x)); break;
    default: __asm__ volatile("fldl %2\n\tfptan\n\tfnstsw %1\n\tfstp %%st(0)\n\tfstpl %0" : "=m"(r), "=m"(w) : "m"(x)); break;
    }
    *sw = w & 0x4700u;
    return r;
}
#define x87_sin(x, sw) x87_1((x), 0, (sw))
#define x87_cos(x, sw) x87_1((x), 1, (sw))
#define x87_tan(x, sw) x87_1((x), 2, (sw))
static inline double x87_f2xm1(double x) { double r; __asm__ volatile("fldl %1\n\tf2xm1\n\tfstpl %0" : "=m"(r) : "m"(x)); return r; }
static inline double x87_fprem(double x, double y, uint32_t *sw)
{
    double r; uint16_t w;
    __asm__ volatile("fldl %3\n\tfldl %2\n\tfprem\n\tfnstsw %1\n\tfstp %%st(1)\n\tfstpl %0" : "=m"(r), "=m"(w) : "m"(x), "m"(y));
    *sw = w & 0x4700u;
    return r;
}
/* status word as stored by FNSTSW: condition bits, TOP from the depth of the lifted stack, precision flag set (sticky) */
#define FSWV(sw, depth) ((uint16_t)(((sw) & 0x4700u) | exf | (((top0 - (depth)) & 7u) << 11)))
static inline double x87_atan2(double y, double x) { double r; __asm__ volatile("fldl %1\n\tfldl %2\n\tfpatan\n\tfstpl %0" : "=m"(r) : "m"(y), "m"(x)); return r; }
static inline double x87_yl2x(double y, double x) { double r; __asm__ volatile("fldl %1\n\tfldl %2\n\tfyl2x\n\tfstpl %0" : "=m"(r) : "m"(y), "m"(x)); return r; }
static inline double FSCALE(double x, double y) { double r; __asm__ volatile("fldl %2\n\tfldl %1\n\tfscale\n\tfstp %%st(1)\n\tfstpl %0" : "=m"(r) : "m"(x), "m"(y)); return r; }
#define X87_PI  3.14159265358979323846
#define X87_LG2 0.30102999566398119521
#define X87_LN2 0.69314718055994530942
#define X87_L2T 3.32192809488736234787
#define X87_L2E 1.44269504088896340736
#endif
