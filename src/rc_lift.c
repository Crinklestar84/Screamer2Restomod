/* Lifted functions (rc_lift_gen.c) in place of the generated ones, env S2LIFT:
 *   S2LIFT=1         every lifted function runs instead of its generated version
 *   S2LIFT=cmp[:LE]  comparison at the root LE (default 264c0, the per-car dynamics): each call runs the generated code,
 *                    then again from the same state with the lifted functions; the data object (0x130000..0x1a4ee0, the
 *                    car records, globals and the game stack) and the registers are compared, then the generated
 *                    results are kept (the game goes on as the original: differences never accumulate).
 * Report in the log every 1000 root calls: calls equal / close (floats within 1e-4 relative) / different, and the
 * first different dwords. */
#include "rc_lift.h"
#include <stdlib.h>
#include <stdio.h>

int rc_lift_on;
static int mode, suspend, inroot, each, hand_off, last_hand;
static int scene_test;   /* env S2SCENETEST=N (1..4): the first Options Room shows the class-completed screen 0x43bc8 for class N-1 instead */
static uint32_t hskip[512]; static int nhskip;
static uint32_t skeep[16]; static int nskeep;   /* env S2SUSPKEEP=le,...: those hand functions run even while suspended (one C function amid original code) */   /* env S2HANDSKIP=le,le,...: those hand functions stay original (full-run A/B checks) */
static struct { uint32_t calls, equal, close, diff, regd, first, seen; } per[512];
static uint32_t per_le[512]; static int nper;   /* LE of each per[] entry (lifted or hand) */
static int x87_exact;   /* env S2LIFTX87=exact: x87 stacks compared to the bit */
int rc_lift_suspend(int s) { int o = suspend; suspend = s; return o; }
static uint32_t root = 0x264c0;
static uint32_t set[64]; static int nset;   /* env S2LIFTSET=le,le,...: in compare mode only these run lifted under the root */
static int in_set(uint32_t le) { if (!nset || le == root) return 1; for (int k = 0; k < nset; k++) if (set[k] == le) return 1; return 0; }
#define D_LO 0x130000u
#define D_HI 0x1a4ee0u
#define ND ((D_HI - D_LO) / 4)
static uint32_t *bufA, *bufB;
static uint32_t x_los[4], x_ns[4], nx; static uint8_t *xAs[4], *xBs[4];   /* env S2LIFTX=lo,hi[,lo,hi...] (hex guest addresses, up to 4 ranges): extra ranges saved, restored and compared too */
static uint32_t n_calls, n_equal, n_close, n_diff, n_regdiff, n_logged;
static struct { uint32_t le, n, maxrel_bits, fn; float maxrel; } spots[256]; static int nspots; static uint32_t spot_fn;

void rc_lift_init(void)
{
    const char *e = getenv("S2LIFT");
    { void aiexp_init(void); extern int aiexp_on; aiexp_init(); if (aiexp_on) rc_lift_on = 1; }
    { const char *t = getenv("S2SCENETEST"); if (t && *t >= '1' && *t <= '4') { scene_test = *t - '0'; rc_lift_on = 1; LOG("lift: scene test, class %d", scene_test - 1); } }
    if (!e || !*e) return;
    if (!strncmp(e, "cmp", 3)) { mode = 2; if (e[3] == ':') { root = 0; for (const char *q = e + 4; *q; q++) root = root * 16 + (uint32_t)(*q <= 0x39 ? *q - 0x30 : (*q | 0x20) - 0x57); } bufA = malloc(ND * 4); bufB = malloc(ND * 4); }
    else if (!strcmp(e, "each")) { mode = 2; each = 1; bufA = malloc(ND * 4); bufB = malloc(ND * 4); }
    else mode = 1;
    rc_lift_on = 1;
    { const char *h = getenv("S2HAND"); hand_off = h && *h == '0'; }
    { const char *q = getenv("S2SUSPKEEP"); uint32_t v = 0; if (q) for (;; q++) { if (*q == ',' || !*q) { if (v && nskeep < 16) { skeep[nskeep++] = v; LOG("lift: hand %x kept while suspended", v); } v = 0; if (!*q) break; } else v = v * 16 + (uint32_t)(*q <= 0x39 ? *q - 0x30 : (*q | 0x20) - 0x57); } }
    { const char *q = getenv("S2HANDSKIP"); uint32_t v = 0; if (q) for (;; q++) { if (*q == ',' || !*q) { if (v && nhskip < 512) { hskip[nhskip++] = v; LOG("lift: hand %x skipped", v); } v = 0; if (!*q) break; } else v = v * 16 + (uint32_t)(*q <= 0x39 ? *q - 0x30 : (*q | 0x20) - 0x57); } }
    { const char *x = getenv("S2LIFTX"); if (x) { uint32_t v[8] = { 0 }; int k = 0; for (; *x && k < 8; x++) { char ch = *x | 0x20; if (ch >= '0' && ch <= '9') v[k] = v[k] * 16 + (uint32_t)(ch - '0'); else if (ch >= 'a' && ch <= 'f') v[k] = v[k] * 16 + (uint32_t)(ch - 'a' + 10); else k++; }
        for (int r = 0; r + 1 <= k && r < 8; r += 2) { uint32_t lo = v[r], hi = v[r + 1];
            if (hi > lo && hi - lo <= 0x400000) { x_los[nx] = lo; x_ns[nx] = hi - lo; xAs[nx] = malloc(hi - lo); xBs[nx] = malloc(hi - lo); nx++; LOG("lift: extra range %x..%x compared", lo, hi); } } } }
    { const char *e8 = getenv("S2LIFTX87"); x87_exact = e8 && !strcmp(e8, "exact"); }
    const char *q = getenv("S2LIFTSET");
    if (q) { uint32_t v = 0; for (;; q++) { if (*q == ',' || !*q) { if (nset < 64) set[nset++] = v; v = 0; if (!*q) break; } else v = v * 16 + (uint32_t)(*q <= 0x39 ? *q - 0x30 : (*q | 0x20) - 0x57); } }
    LOG("lift: %d lifted functions, mode %s, root %x", rc_nlifts, mode == 1 ? "run" : "compare", root);
}

/* hand-written readable versions (phys_c.c) first, unless S2HAND=0 */
extern const RcLift rc_hand[]; extern const int rc_nhand;

static RcFn find(uint32_t le)
{
    last_hand = 0;
    /* sorted copies of rc_hand (first entry wins, as the old linear scan) and of the skip list: binary search on
     * every entry into a generated function (the linear scan over ~600 hands cost 1 s of loading, 2026-12-17) */
    static uint32_t *hle; static RcFn *hfn; static int nh = -1; static int nsk = -1;
    if (nh < 0) {
        hle = malloc(sizeof *hle * (rc_nhand + 1)); hfn = malloc(sizeof *hfn * (rc_nhand + 1)); nh = 0;
        for (int k = 0; k < rc_nhand; k++) {
            uint32_t v = rc_hand[k].le; int at = nh;
            while (at > 0 && hle[at - 1] > v) at--;
            if (at > 0 && hle[at - 1] == v) continue;   /* duplicate: the first one stays */
            memmove(hle + at + 1, hle + at, sizeof *hle * (nh - at)); memmove(hfn + at + 1, hfn + at, sizeof *hfn * (nh - at));
            hle[at] = v; hfn[at] = rc_hand[k].fn; nh++;
        }
    }
    if (nsk != nhskip) { nsk = nhskip; for (int a = 1; a < nsk; a++) { uint32_t v = hskip[a]; int b = a; while (b > 0 && hskip[b - 1] > v) { hskip[b] = hskip[b - 1]; b--; } hskip[b] = v; } }
    int skip = 0;
    { int l = 0, h = nsk - 1; while (l <= h) { int m = (l + h) / 2; if (hskip[m] == le) { skip = 1; break; } if (hskip[m] < le) l = m + 1; else h = m - 1; } }
    /* env S2HANDRANGE=lo-hi (hex, inclusive): every hand / lifted function in the range stays original (bisection) */
    { static uint32_t lo = 1, hi = 0; static int init;
      if (!init) { init = 1; const char *e = getenv("S2HANDRANGE"); unsigned a_, b_; if (e && sscanf(e, "%x-%x", &a_, &b_) == 2) { lo = a_; hi = b_; LOG("lift: functions %x..%x stay original", lo, hi); } }
      if (le >= lo && le <= hi) skip = 1; }
    if (skip) return 0;   /* skipped: neither hand nor lifted */
    /* env S2HANDKEEP=fn (hex): only this hand runs, every other function is the generated code (test: the public build under the race step's step log) */
    { static uint32_t keep; static int keep_init; if (!keep_init) { keep_init = 1; const char *k = getenv("S2HANDKEEP"); keep = 0; if (k) for (; *k; k++) keep = keep * 16 + (uint32_t)(*k <= 0x39 ? *k - 0x30 : (*k | 0x20) - 0x57); if (keep) LOG("lift: hand %x kept", keep); }
      if (keep && le != keep) return 0;   /* everything else: generated code only (neither hand nor lifted), as the public build */
      if (keep) { int l = 0, h = nh - 1; while (l <= h) { int m = (l + h) / 2; if (hle[m] == le) { last_hand = 1; return hfn[m]; } if (hle[m] < le) l = m + 1; else h = m - 1; } } }
    if (!hand_off) { int l = 0, h = nh - 1; while (l <= h) { int m = (l + h) / 2; if (hle[m] == le) { last_hand = 1; return hfn[m]; } if (hle[m] < le) l = m + 1; else h = m - 1; } }
    int l = 0, h = rc_nlifts - 1;
    while (l <= h) { int m = (l + h) / 2; if (rc_lifts[m].le == le) return rc_lifts[m].fn; if (rc_lifts[m].le < le) l = m + 1; else h = m - 1; }
    return 0;
}

static void spot(uint32_t le, float rel)
{
    int k; for (k = 0; k < nspots; k++) if (spots[k].le == le && spots[k].fn == spot_fn) break;
    if (k == nspots) { if (nspots == 256) return; spots[nspots].le = le; spots[nspots].fn = spot_fn; spots[nspots].n = 0; spots[nspots].maxrel = 0; nspots++; }
    spots[k].n++; if (rel > spots[k].maxrel) spots[k].maxrel = rel;
}

static void report(void)
{
    LOG("lift: %u root calls: %u equal, %u close, %u different (%u with register differences)", n_calls, n_equal, n_close, n_diff, n_regdiff);
    char line[1024]; int len = 0;
    for (int k = 0; k < nspots && len < 900; k++) len += snprintf(line + len, sizeof line - len, " %x:%u/%.1e", spots[k].le, spots[k].n, spots[k].maxrel);
    if (nspots && !each) LOG("lift: differing dwords (LE:count/max relative):%s", line);
    if (each) for (int k = 0; k < nspots; k++) LOG("lift: spot fn %05x: [%x] %u times, max relative %.1e", spots[k].fn, spots[k].le, spots[k].n, spots[k].maxrel);
    if (each) for (int k = 0; k < nper; k++) if (per[k].calls)
        LOG("lift: %05x: %u calls: %u equal, %u close, %u different (%u registers), first at %x", per_le[k], per[k].calls, per[k].equal, per[k].close, per[k].diff, per[k].regd, per[k].first);
}

/* x87 stacks after the two passes: same depth, same values (within 1e-9 relative: the lifted code passes doubles) */
static double ld80(const uint8_t *p) { double v; __asm__ volatile("fldt (%1)\n\tfstpl %0" : "=m"(v) : "r"(p) : "memory"); return v; }
static int x87_differs(const uint8_t *a, const uint8_t *b, uint32_t le)
{
    uint16_t swa, swb; memcpy(&swa, a + 2, 2); memcpy(&swb, b + 2, 2);
    int ta = (swa >> 11) & 7, tb = (swb >> 11) & 7;
    if (ta != tb || a[4] != b[4]) { if (le) LOG("lift: %x: x87 depth differs (TOP %d/%d tags %02x/%02x)", le, ta, tb, a[4], b[4]); return 1; }
    for (int i = 0; i < 8; i++) {
        if (!(a[4] & (1 << ((ta + i) & 7)))) continue;
        if (x87_exact && memcmp(a + 32 + 16 * i, b + 32 + 16 * i, 10)) { if (le) LOG("lift: %x: st(%d) bits differ", le, i); return 1; }
        double x = ld80(a + 32 + 16 * i), y = ld80(b + 32 + 16 * i);
        double m = __builtin_fabs(x) > __builtin_fabs(y) ? __builtin_fabs(x) : __builtin_fabs(y);
        if (x != y && !(m > 0 && __builtin_fabs(x - y) <= 1e-9 * m)) { if (le) LOG("lift: %x: st(%d) %.17g / %.17g", le, i, x, y); return 1; }
    }
    return 0;
}

/* freeze watchdog: the last 256 functions entered; the host logs them once the frames stop (host_win32.c perf) */
static volatile uint32_t wd_ring[256]; static volatile uint32_t wd_pos;
void rc_lift_watch_dump(void)
{
    uint32_t le[256], n[256]; int k = 0; uint32_t p = wd_pos;
    for (int i = 0; i < 256; i++) { uint32_t v = wd_ring[(p + (uint32_t)i) & 255]; if (!v) continue; int j = 0; while (j < k && le[j] != v) j++; if (j == k) { le[k] = v; n[k] = 0; k++; } n[j]++; }
    char b[1200]; int o = 0; for (int j = 0; j < k && o < 1150; j++) o += snprintf(b + o, sizeof b - (size_t)o, " %x:%u", le[j], n[j]);
    LOG("watchdog: no frame for 4 s; last 256 function entries (function:count, oldest first):%s", b);
    char t[200]; o = 0; for (int i = 240; i < 256 && o < 180; i++) o += snprintf(t + o, sizeof t - (size_t)o, " %x", wd_ring[(p + (uint32_t)i) & 255]);
    LOG("watchdog: the last 16:%s", t);
}
int rc_lift_enter(RcCpu *c, uint32_t le)
{
    wd_ring[wd_pos++ & 255] = le;
    { static int all = -1; static uint8_t seen[0x100000 / 8];   /* env S2TRACEALL=1: log each function the first time it is entered */
      if (all < 0) all = getenv("S2TRACEALL") != NULL;
      if (all && le < 0x100000u && !(seen[le >> 3] & (1u << (le & 7)))) { seen[le >> 3] |= (uint8_t)(1u << (le & 7)); LOG("seen: %x", le); } }
    { static uint32_t tr[32], trn[32]; static int ntr = -1;   /* env S2TRACE=le,le,...: log the first 3 entries of each */
      if (ntr < 0) { ntr = 0; const char *e = getenv("S2TRACE"); while (e && *e && ntr < 32) { unsigned v_; int n_ = 0; if (sscanf(e, "%x%n", &v_, &n_) != 1) break; tr[ntr++] = v_; e += n_; if (*e == 0x2c) e++; else break; } }
      for (int k = 0; k < ntr; k++) if (tr[k] == le && trn[k] < 3) { trn[k]++; LOG("trace: %x entered (eax %x edx %x)", le, c->eax, c->edx); } }
    if (le == 0x34fc4u) { static int once; if (!once) { once = 1; LOG("replay step 34fc4 entered"); } }
    if (suspend) {
        for (int k = 0; k < nskeep; k++) if (skeep[k] == le) for (int h = 0; h < rc_nhand; h++) if (rc_hand[h].le == le) { rc_hand[h].fn(c); return 1; }
        return 0;
    }
    { int aiexp_enter(RcCpu *, uint32_t); extern int aiexp_on; if (aiexp_on && aiexp_enter(c, le)) return 1; }
    if (scene_test && le == 0x4151cu) {   /* test: the class-completed scene in place of the Options Room (once) */
        WR32(RA(0x149448), (uint32_t)(scene_test - 1)); scene_test = 0; LOG("lift: scene test: 0x43bc8 instead of the Options Room");
        rc_lookup(RA(0x43bc8))(c); return 1;
    }
    if (!mode) return 0;
    RcFn f = find(le);
    if (!f) return 0;
    int hand = last_hand;
    if (mode == 1) { f(c); return 1; }
    if (inroot) { if (each || !in_set(le)) return 0; f(c); return 1; }
    /* functions that run for a whole race or the whole program: never two passes (they are checked by full-run A/B
     * with S2HANDSKIP); their callees are still compared */
    if (each && (le == 0x34768u || le == 0x36ebcu || le == 0x34560u || le == 0x37774u || le == 0x37990u || le == 0x36b4cu || le == 0x36af0u || le == 0x36dfcu || le == 0x34470u || le == 0x34a98u ||
        le == 0x20000u || le == 0x20058u || le == 0x20070u || le == 0x200fcu || le == 0x20320u || le == 0x204ecu || le == 0x20620u || le == 0x20800u || le == 0x20914u || le == 0x20e1cu || le == 0x20e50u || le == 0x22608u || le == 0x226ecu || le == 0x22dacu || le == 0x22fccu || le == 0x21f60u || le == 0x250c0u ||
        /* the sound voices: their lists live outside the compared memory (a second run links a voice twice: endless loop) */
        le == 0xd9fc0u || le == 0xda2a6u || le == 0xda418u || le == 0xda5edu || le == 0xda76bu ||
        /* resource loaders (0x20620 inside: the heap and the open list are not restored between the two runs) */
        le == 0x3805cu || le == 0x39d50u || le == 0x3da4cu || le == 0x3b3acu || le == 0x3aeb4u || le == 0x3ab90u || le == 0x39614u || le == 0x3a940u || le == 0x3be08u || le == 0x399f4u || le == 0x39828u || le == 0x398c8u || le == 0x4bd5cu || le == 0x4b528u ||
        /* library: allocator, Glide init, file reads, timer waits (IRQs are off in the passes), file loaders */
        le == 0x4dc18u || le == 0x3dc54u || le == 0x3ada4u || le == 0x4e40cu || le == 0x469bcu || le == 0x41bf8u || le == 0x4aac0u || le == 0x4fad4u || le == 0x568f0u || le == 0x52300u || le == 0x51df8u || le == 0x4ed40u ||
        le == 0x509f2u || le == 0x536c1u || le == 0x55576u || le == 0x518ecu ||
        le == 0x5501au || le == 0x535ecu || le == 0x53638u || le == 0x53a78u || le == 0x54345u || le == 0x54829u || le == 0x54e3au ||
        le == 0x53b07u || le == 0x5382eu || le == 0x56a30u || le == 0x53c08u || le == 0x5549fu || le == 0x519b4u || le == 0x51903u || le == 0x50bb8u || le == 0x50c5au || le == 0x5033cu ||
        le == 0x55a06u || le == 0x545bau || le == 0x54e6bu || le == 0x5499fu || le == 0x56449u || le == 0x5488cu || le == 0x54515u || le == 0x55964u || le == 0x502c0u || le == 0x552f5u ||
        /* the screens: a loop until the screen ends (input, timing): not comparable by two runs */
        le == 0x43f30u || le == 0x41efcu || le == 0x42bacu || le == 0x48f40u || le == 0x483b0u || le == 0x4151cu || le == 0x49684u || le == 0x49ac8u || le == 0x436e4u || le == 0x4a464u || le == 0x47148u || le == 0x44880u || le == 0x4787cu || le == 0x44a1cu || le == 0x45e64u || le == 0x43bc8u || le == 0x40ca4u || le == 0x4ffb0u || le == 0x4dc18u || le == 0x4e40cu || le == 0x469bcu || le == 0x41bf8u || le == 0x4aac0u || le == 0x4fad4u || le == 0x4ed40u)) { f(c); return 1; }
    /* library functions never run twice (each mode): file / DOS calls, allocation, list links (a second pass links a
     * node twice: endless walk), timer waits; checked by full-run A/B instead */
    static const uint32_t no2[] = { 0xdced0u, 0xe04b7u, 0xcb59cu, 0xe1ea0u, 0xbb7f0u, 0xbc964u, 0xc0ed9u, 0xc19e5u, 0xc5354u, 0xc55e3u,
        0xc5996u, 0xcb620u, 0xcba1bu, 0xdf847u, 0xdf995u, 0xca3fcu };
    if (each) for (unsigned k = 0; k < sizeof no2 / sizeof no2[0]; k++) if (no2[k] == le) { f(c); return 1; }
    static uint32_t only[512]; static int nonly = -1;   /* env S2EACHONLY=le,...: in each mode only these are compared (every call), the rest just runs */
    if (nonly < 0) { nonly = 0; const char *e = getenv("S2EACHONLY"); while (e && *e && nonly < 512) { unsigned v_; int n_ = 0; if (sscanf(e, "%x%n", &v_, &n_) != 1) break; only[nonly++] = v_; e += n_; if (*e == 0x2c) e++; else break; } }
    int is_only = 0; for (int k = 0; k < nonly; k++) if (only[k] == le) is_only = 1;
    if (each && nonly && !is_only) { f(c); return 1; }
    if (!each && le != root) return 0;
    int pi = 0; while (pi < nper && per_le[pi] != le) pi++;
    if (pi == nper) { if (nper == 511) return 0; per_le[nper++] = le; }
    static uint32_t rnd = 12345; rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5;
    if (each && !is_only && (rnd & 3)) return 0;   /* 3 calls in 4 (at random) run as generated: the callees get compared too */
    static uint8_t fx0[512] __attribute__((aligned(16))), fx1[512] __attribute__((aligned(16)));
    uint32_t *d = (uint32_t *)MP(RA(D_LO));
    RcCpu c0 = *c, c1;
    /* no interrupt inside the two passes (it would run in one only): pending ones run at the next poll after */
    { static int el = -1; if (el < 0) el = getenv("S2EACHLOG") != NULL; if (el) LOG("each: %x", le); }   /* env S2EACHLOG=1: each compared call logged first (the last one before a stall is the culprit) */
    static volatile int no_irq; volatile int *irqp = rc_irqp; rc_irqp = &no_irq;
    memcpy(bufA, d, ND * 4);
    for (uint32_t r = 0; r < nx; r++) memcpy(xAs[r], MP(x_los[r]), x_ns[r]);
    __asm__ volatile("fxsave (%0)" :: "r"(fx0) : "memory");
    suspend = 1; rc_lookup(RA(le))(c); suspend = 0;
    if (rc_fault) { rc_irqp = irqp; return 1; }
    uint32_t ret1 = rc_ret; c1 = *c;
    uint32_t sp_le = c1.esp - rc_delta;   /* below it after the return: dead stack, not compared */
    memcpy(bufB, d, ND * 4);
    for (uint32_t r = 0; r < nx; r++) { memcpy(xBs[r], MP(x_los[r]), x_ns[r]); memcpy(MP(x_los[r]), xAs[r], x_ns[r]); }
    __asm__ volatile("fxsave (%0)" :: "r"(fx1) : "memory");
    memcpy(d, bufA, ND * 4); *c = c0;
    __asm__ volatile("fxrstor (%0)" :: "r"(fx0) : "memory");
    inroot = 1; f(c); inroot = 0;
    /* compare */
    int diff = 0, close = 0;
    for (uint32_t i = 0; i < ND; i++) {
        uint32_t a = bufB[i], b = d[i];
        if (a == b) continue;
        if (D_LO + 4 * i < sp_le && D_LO + 4 * i >= sp_le - 0x10000) continue;
        float fa, fb; memcpy(&fa, &a, 4); memcpy(&fb, &b, 4);
        int isf = ((a >> 23) & 0xff) != 0 && ((b >> 23) & 0xff) != 0 && ((a >> 23) & 0xff) != 0xff;
        float m = __builtin_fabsf(fa) > __builtin_fabsf(fb) ? __builtin_fabsf(fa) : __builtin_fabsf(fb);
        float rel = isf && m > 0 ? __builtin_fabsf(fa - fb) / m : 1.0f;
        uint32_t at = D_LO + 4 * i;
        spot_fn = rc_lifts[pi].le; spot(at, rel);
        if (isf && rel <= 1e-4f) close = 1;
        else {
            diff = 1;
            if (each ? (per[pi].diff < 3 && diff++ < 6) : n_logged < 40) { n_logged++; LOG("lift: %x call %u: [%x] generated %08x (%g) lifted %08x (%g)", le, n_calls, at, a, fa, b, fb); }
        }
    }
    for (uint32_t r = 0; r < nx; r++) if (memcmp(xBs[r], MP(x_los[r]), x_ns[r])) {
        diff = 1;
        if (each ? per[pi].diff < 3 : n_logged < 40) { const uint8_t *m = MP(x_los[r]); for (uint32_t i = 0; i < x_ns[r]; i += 4) if (memcmp(xBs[r] + i, m + i, 4)) { n_logged++; LOG("lift: %x call %u: extra [%x] generated %08x lifted %08x", le, n_calls, x_los[r] + i, *(uint32_t *)(xBs[r] + i), *(const uint32_t *)(m + i)); break; } }
    }
    for (uint32_t r = 0; r < nx; r++) memcpy(MP(x_los[r]), xBs[r], x_ns[r]);
    static uint8_t fx2[512] __attribute__((aligned(16)));
    __asm__ volatile("fxsave (%0)" :: "r"(fx2) : "memory");
    static uint32_t n_x87log;
    int x87d = x87_differs(fx1, fx2, n_x87log < 30 ? le : 0);
    if (x87d) { n_x87log++; diff = 1; }
    /* eax: status word bits C1 / TOP (rounding direction, hardware depth) are not reproduced */
    int regd = (!hand && ((c->eax ^ c1.eax) & ~0x3a003a00u)) || c->ebx != c1.ebx || c->ecx != c1.ecx || c->edx != c1.edx || c->esi != c1.esi || c->edi != c1.edi ||
               c->ebp != c1.ebp || c->esp != c1.esp || rc_ret != ret1;
    if (regd) { n_regdiff++; diff = 1; if (each ? per[pi].regd < 3 : n_logged < 40) { n_logged++; LOG("lift: %x call %u: registers differ: esp %x/%x ret %x/%x eax %x/%x ebx %x/%x ecx %x/%x edx %x/%x esi %x/%x edi %x/%x ebp %x/%x", le, n_calls, c1.esp, c->esp, ret1, rc_ret, c1.eax, c->eax, c1.ebx, c->ebx, c1.ecx, c->ecx, c1.edx, c->edx, c1.esi, c->esi, c1.edi, c->edi, c1.ebp, c->ebp); } }
    n_calls++; if (diff) n_diff++; else if (close) n_close++; else n_equal++;
    per[pi].calls++; if (diff) per[pi].diff++; else if (close) per[pi].close++; else per[pi].equal++; if (regd) per[pi].regd++;
    if (diff && !per[pi].first) { for (uint32_t i = 0; i < ND; i++) if (bufB[i] != d[i]) { per[pi].first = D_LO + 4 * i; break; } }
    /* keep the generated results */
    memcpy(d, bufB, ND * 4); *c = c1; rc_ret = ret1;
    __asm__ volatile("fxrstor (%0)" :: "r"(fx1) : "memory");
    rc_irqp = irqp;
    { static uint32_t every; if (!every) { const char *e = getenv("S2LIFTREPORT"); every = e && atoi(e) > 0 ? (uint32_t)atoi(e) : each ? 20000 : 1000; }   /* env S2LIFTREPORT=N: report every N compared calls */
      if (n_calls % every == 0) report(); }
    return 1;
}
