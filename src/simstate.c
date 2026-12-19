/* Render-time interpolation of the simulation state (see apply_sim_patch).
 *
 * Before every 0.02 s simulation step the interpolated part of the game's data
 * is copied to `prev`; the step then produces `cur` in place. When a frame is
 * rendered between steps, `cur` is saved, the data is overwritten with
 * prev + (cur - prev) * alpha, the game renders, and `cur` is put back, so the
 * simulation itself never sees interpolated values.
 *
 * Which dwords are interpolated, and how, is decided per dword from the two
 * states: a float that moved by a small relative amount, or an integer
 * (fixed-point position) that moved by a small amount, is blended; anything
 * else (flags, counters, pointers, big jumps such as a reset) is taken from
 * `cur`. S2SIMDIFF=1 logs which dwords change, for tuning the regions. */
#include "runtime.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdio.h>

uint32_t va_to_lin_pub(uint32_t va);

typedef struct { uint32_t va, len; } Region;
/* car records (8 x 0xcc0 at 0x1396d8) and the view/camera block */
static Region regions[] = {
    { 0x1396d8, 8 * 0xcc0 },
    { 0x146f00, 0x900 },     /* particles (smoke, dust) */
};
#define NREG (sizeof regions / sizeof regions[0])
#define MAXDW 32768

static uint32_t prev[MAXDW], cur[MAXDW], lin_of[MAXDW], written[MAXDW];
static uint8_t touched[MAXDW];
static int ndw_static, ndw, have_prev, applied, inited, disabled, no_int, no_float;

extern uint32_t rt_heap_base;
int simstate_off;
static void init(void)
{
    inited = 1;
    if (getenv("S2NOINTERP")) { disabled = 1; return; }
    no_int = getenv("S2NOINTI") != 0; no_float = getenv("S2NOINTF") != 0;
    for (size_t r = 0; r < NREG; r++)
        for (uint32_t o = 0; o < regions[r].len && ndw < MAXDW; o += 4) lin_of[ndw++] = va_to_lin_pub(regions[r].va + o);
    /* view/camera blocks, allocated first on the DPMI heap */
    static const Region heapreg[] = { { 0x800, 0x400 }, { 0x8000, 0x400 } };
    for (size_t r = 0; r < sizeof heapreg / sizeof heapreg[0]; r++)
        for (uint32_t o = 0; o < heapreg[r].len && ndw < MAXDW; o += 4) lin_of[ndw++] = rt_heap_base + heapreg[r].va + o;
    ndw_static = ndw;
    if (!lin_of[0]) disabled = 1;
}

/* ---- analysis (S2SIMDIFF): which dwords of the whole data object change per step */
#define AN_LO 0x130000
#define AN_HI 0x1a4ee0
static uint32_t *an_snap; static uint16_t *an_cnt, *an_fl; static int an_steps = -1;
static void analysis_before(void)
{
    if (an_steps < 0) { if (!getenv("S2SIMDIFF")) { an_steps = -2; return; }
        an_snap = malloc(AN_HI - AN_LO); an_cnt = calloc((AN_HI - AN_LO) / 4, 2); an_fl = calloc((AN_HI - AN_LO) / 4, 2); an_steps = 0; }
    if (an_steps < -1) return;
    uint32_t *m = LIN(va_to_lin_pub(AN_LO));
    int n = (AN_HI - AN_LO) / 4;
    if (an_steps > 0) for (int i = 0; i < n; i++) if (m[i] != an_snap[i]) {
        an_cnt[i]++;
        float a, b; memcpy(&a, &an_snap[i], 4); memcpy(&b, &m[i], 4);
        if (a == a && b == b && fabsf(a) < 1e30f && fabsf(b) < 1e30f && fabsf(b - a) <= 0.25f * (fabsf(a) + fabsf(b)) + 1e-3f && fabsf(a) > 1e-6f && fabsf(a) < 1e7f) an_fl[i]++;
    }
    memcpy(an_snap, m, AN_HI - AN_LO);
    if (++an_steps == 300) {
        LOG("simdiff: dwords changing in >=50%% of 300 steps (va: changes, float-like)");
        int run0 = -1;
        for (int i = 0; i <= n; i++) {
            int hot = i < n && an_cnt[i] >= 150;
            if (hot && run0 < 0) run0 = i;
            if (!hot && run0 >= 0) {
                char buf[400]; int k = 0;
                for (int j = run0; j < i && k < 360; j++) k += snprintf(buf + k, sizeof buf - k, " %d/%d", an_cnt[j], an_fl[j]);
                LOG("simdiff: %06x..%06x (%d dw):%s", AN_LO + run0 * 4, AN_LO + i * 4, i - run0, buf);
                run0 = -1;
            }
        }
        an_steps = -2;
    }
}

static void heap_analysis(void)
{
    static int step, on = -1; static uint32_t *snap; const uint32_t N = 0x2000000 / 4;
    if (on < 0) on = getenv("S2HEAPDIFF") != 0;
    if (!on) return;
    step++;
    uint32_t *h = LIN(rt_heap_base);
    if (step == 700) { snap = malloc(N * 4); memcpy(snap, h, N * 4); }
    if (step == 701) {
        int nl = 0;
        uint32_t run0 = 0, cnt = 0, last = 0;
        for (uint32_t i = 0; i <= N; i++) {
            int ch = i < N && h[i] != snap[i];
            if (ch) { if (!cnt || i - last > 16) { if (cnt) { LOG("heapdiff run %08x..%08x changed %u", rt_heap_base + run0 * 4, rt_heap_base + last * 4 + 4, cnt); nl++; } run0 = i; cnt = 0; } cnt++; last = i; }
            if (i == N && cnt) LOG("heapdiff run %08x..%08x changed %u", rt_heap_base + run0 * 4, rt_heap_base + last * 4 + 4, cnt);
        }
        for (int c = 0; c < 4; c++) LOG("heapdiff carptr %d = %08x", c, *(uint32_t *)LIN(va_to_lin_pub(0x13978c + c * 0xcc0)));
        on = 0;
    }
}
void simstate_before_step(void)
{
    heap_analysis();
    if (!inited) init();
    analysis_before();
    { static int was; if (simstate_off != was) { was = simstate_off; have_prev = 0; } }
    if (disabled || simstate_off) return;
    /* 3D object instances (cars, scenery props): table of 0x1c-byte entries at
     * 0x13ee64 whose first dword points to the instance's transform block */
    ndw = ndw_static;
    for (int k = 0; k < 96; k++) {
        uint32_t ptr = *(uint32_t *)LIN(va_to_lin_pub(0x13ee64 + k * 0x1c));
        if (ptr < rt_heap_base || ptr >= rt_heap_base + 0x8000000u || (ptr & 0x3f)) break;
        for (uint32_t o = 0; o < 0x180 && ndw < MAXDW; o += 4) lin_of[ndw++] = ptr + o;
    }
    { static int lastn = -1; int nobj = (ndw - ndw_static) / (0x180 / 4); if (nobj != lastn) { lastn = nobj; LOG("interp: %d object instances", nobj); } }
    for (int i = 0; i < ndw; i++) prev[i] = *(uint32_t *)LIN(lin_of[i]);
    have_prev = 1;
}

extern uint32_t rt_heap_base;
static int is_ptr(uint32_t v)
{
    return (v >= rt.img.lo && v < rt.img.hi + 0x100000) || (v >= rt_heap_base && v < rt_heap_base + 0x10000000u) ||
           (v >= rt.dos_lo && v < 0x110000) || (v >= THUNK_BASE && v < THUNK_BASE + 0x1000000);
}
static uint32_t blend(uint32_t p, uint32_t c, float t)
{
    if (p == c) return c;
    float fp, fc; memcpy(&fp, &p, 4); memcpy(&fc, &c, 4);
    uint32_t ep = p >> 23 & 0xff, ec = c >> 23 & 0xff;
    /* float: both normal, same sign, exponents close, plausible magnitude */
    if (!no_float && ep > 0x60 && ep < 0xa0 && ec > 0x60 && ec < 0xa0 && (int)ep - (int)ec <= 2 && (int)ec - (int)ep <= 2 &&
        fabsf(fc - fp) <= 0.5f * (fabsf(fp) + fabsf(fc))) {
        float r = fp + (fc - fp) * t; uint32_t u; memcpy(&u, &r, 4); return u;
    }
    /* never blend anything that looks like a pointer */
    if (is_ptr(p) || is_ptr(c)) return c;
    /* integer (fixed-point coordinates): small signed delta */
    int32_t ip = (int32_t)p, ic = (int32_t)c, d = ic - ip;
    /* coordinates can be small (near the origin): blend any int of some size
     * whose change is small relative to it; tiny values (flags, counters,
     * indices) snap */
    int32_t mp = ip < 0 ? -ip : ip, mc = ic < 0 ? -ic : ic, ad = d < 0 ? -d : d;
    if (!no_int && ad < 0x40000 && mp >= 1024 && mc >= 1024 && ad * 2 <= (mp > mc ? mp : mc))
        return (uint32_t)(ip + (int32_t)(d * t));
    return c;
}

void simstate_apply_interp(float alpha)
{
    if (!inited) init();
    applied = 0;
    if (disabled || simstate_off || !have_prev) return;
    for (int i = 0; i < ndw; i++) {
        uint32_t *m = LIN(lin_of[i]);
        cur[i] = *m;
        uint32_t v = blend(prev[i], cur[i], alpha);
        touched[i] = v != cur[i];
        if (touched[i]) { *m = v; written[i] = v; }
    }
    applied = 1;
}

void simstate_restore(void)
{
    if (!applied) return;
    /* put back only what we changed, and only where the render left our value */
    for (int i = 0; i < ndw; i++) if (touched[i]) { uint32_t *m = LIN(lin_of[i]); if (*m == written[i]) *m = cur[i]; }
    applied = 0;
}

void simstate_reset(void) { have_prev = 0; applied = 0; }
