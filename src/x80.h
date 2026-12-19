/* Exact x87 extended arithmetic for the hand-written physics: each X holds an 80-bit value; every operation runs on the
 * hardware x87 under the current control word (the game's: 64-bit precision, round to nearest), so a chain of X
 * operations gives the bits the original's register code gives. Operands that are floats, doubles or int32 load exactly. */
#ifndef X80_H
#define X80_H
typedef struct { unsigned char b[10]; } X;
static inline X xd(double v) { X r; __asm__ volatile("fldl %1\n\tfstpt %0" : "=m"(r) : "m"(v)); return r; }
static inline X xi(int v) { X r; __asm__ volatile("fildl %1\n\tfstpt %0" : "=m"(r) : "m"(v)); return r; }
#define X2(name, op) static inline X name(X a, X b) { X r; \
    __asm__ volatile("fldt %2\n\tfldt %1\n\t" op " %%st(1), %%st\n\tfstpt %0\n\tfstp %%st(0)" : "=m"(r) : "m"(a), "m"(b)); return r; }
X2(xadd, "fadd") X2(xsub, "fsub") X2(xmul, "fmul") X2(xdiv, "fdiv")   /* a op b */
#undef X2
static inline X xabs(X a) { a.b[9] &= 0x7f; return a; }
static inline X xneg(X a) { a.b[9] ^= 0x80; return a; }
static inline X xsqrt(X a) { X r; __asm__ volatile("fldt %1\n\tfsqrt\n\tfstpt %0" : "=m"(r) : "m"(a)); return r; }
static inline X xsin(X a) { X r; __asm__ volatile("fldt %1\n\tfsin\n\tfstpt %0" : "=m"(r) : "m"(a)); return r; }
static inline X xcos(X a) { X r; __asm__ volatile("fldt %1\n\tfcos\n\tfstpt %0" : "=m"(r) : "m"(a)); return r; }
static inline float xf32(X a) { float r; __asm__ volatile("fldt %1\n\tfstps %0" : "=m"(r) : "m"(a)); return r; }
static inline double xf64(X a) { double r; __asm__ volatile("fldt %1\n\tfstpl %0" : "=m"(r) : "m"(a)); return r; }
/* compare: -1 a < b, 0 equal, 1 a > b, 2 unordered */
static inline int xcmp(X a, X b)
{
    unsigned short sw;
    __asm__ volatile("fldt %2\n\tfldt %1\n\tfucompp\n\tfnstsw %0" : "=m"(sw) : "m"(a), "m"(b));
    if ((sw & 0x4500) == 0x4500) return 2;
    if (sw & 0x4000) return 0;
    return (sw & 0x0100) ? -1 : 1;
}
#define XLE(a, b) (xcmp((a), (b)) == -1 || xcmp((a), (b)) == 0)
#define XGE(a, b) (xcmp((a), (b)) == 1 || xcmp((a), (b)) == 0)
#endif
