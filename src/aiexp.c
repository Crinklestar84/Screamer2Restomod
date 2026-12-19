/* AI / physics experiments (2026-12-11): why do AI cars crash more at 50 fps (dt 0.02) than at 25 fps?
 * Off unless one of these env variables is set (they turn on the rc_lift_enter hook, see rc_lift.c):
 *   S2AICRASH=1        crash counter: once per simulation step (entry of 0x50dd6) every car's ground speed is measured
 *                      from its position ints (+0x4d8 x, +0x4e0 z) over game time (dt_raw 0x153d8c); a crash = speed
 *                      below 45 % of the car's maximum of the last second while that maximum was above 6000 units/s;
 *                      the car is then ignored for 3 s. Each event is logged ("aiexp: crash car N at T s, A -> B"),
 *                      and a total every 20 s of game time plus at exit.
 *   S2AIDT=le:f[,le:f] while the function at LE runs (callees included), the smoothed dt [0x153d88] is multiplied by f
 *                      (e.g. 27278:2 = the AI driver of the non-player cars sees a 25 fps dt while the rest runs at 50).
 *   S2AIFPS=n          after 0x50dd6 picked the per-frame-rate table [0x144ad8] from 1/dt, force the table of n fps
 *                      (n = 0: keep the game's choice; the game uses 0x13fcb8 + 400 * fps, fixed table 0x144948 at >= 50).
 * Crash counts are compared run against run on the deterministic demo race (S2MAP=4 California). */
#include "rc_lift.h"
#include <stdlib.h>
#include <stdio.h>

int aiexp_on;
static uint32_t w_off[4], w_last[4][8]; static int w_n, w_init, w_logged; static uint32_t w_prev;   /* S2WATCH */
static void watch_report(void);
extern int tyre_dz_hits, tyre_dz_player; extern float tyre_dz_scale;   /* phys_c.c tyre() */
static int crash_on, in_hook;
static struct { uint32_t le; float f; } dtx[8]; static int ndtx;
static int force_fps = -1, pos_round;

#define CARS 0x1396d8u
#define CAR_SZ 0xcc0u
#define NCARS 0x151680u
#define DT 0x153d88u
#define DT_RAW 0x153d8cu
static double game_t, next_rep = 20.0;
static struct { int32_t x, z; int have; float hist[64]; double ht[64]; int hn; double quiet_until; uint32_t crashes; } car[8];
static uint32_t total;

static inline uint32_t g32(uint32_t a) { uint32_t v; memcpy(&v, MP(RA(a)), 4); return v; }
static inline float gf(uint32_t a) { float v; memcpy(&v, MP(RA(a)), 4); return v; }
static inline void sf(uint32_t a, float v) { memcpy(MP(RA(a)), &v, 4); }

void aiexp_init(void)
{
    const char *e = getenv("S2AICRASH"); crash_on = e && *e && *e != '0';
    e = getenv("S2AIDT");
    if (e) for (const char *q = e; *q && ndtx < 8; ) {
        uint32_t le = 0; for (; (*q >= 0x30 && *q <= 0x39) || ((*q | 0x20) >= 0x61 && (*q | 0x20) <= 0x66); q++) le = le * 16 + (uint32_t)(*q <= 0x39 ? *q - 0x30 : (*q | 0x20) - 0x57); float f = 1;
        if (*q == ':') f = (float)atof(++q);
        while (*q && *q != ',') q++;
        if (*q == ',') q++;
        dtx[ndtx].le = le; dtx[ndtx].f = f; ndtx++;
    }
    e = getenv("S2AIFPS"); if (e) force_fps = atoi(e);
    e = getenv("S2AIPOS"); if (e) pos_round = atoi(e);
    e = getenv("S2WATCH"); if (e) for (const char *q = e; *q && w_n < 4; ) { uint32_t v = 0; for (; (*q >= 0x30 && *q <= 0x39) || ((*q | 0x20) >= 0x61 && (*q | 0x20) <= 0x66); q++) v = v * 16 + (uint32_t)(*q <= 0x39 ? *q - 0x30 : (*q | 0x20) - 0x57); w_off[w_n++] = v; while (*q && *q != 0x2c) q++; if (*q) q++; }
    e = getenv("S2AIDZ"); if (e) tyre_dz_scale = (float)atof(e);   /* tyre dead zone threshold scale (hand tyre: needs S2LIFT=1) */
    aiexp_on = crash_on || ndtx || force_fps > 0 || pos_round || w_n;
    if (aiexp_on) {
        char l[200]; int n = snprintf(l, sizeof l, "aiexp: crash counter %d, fps table %d, position rounding %d, dt scaled in", crash_on, force_fps, pos_round);
        for (int k = 0; k < ndtx; k++) n += snprintf(l + n, sizeof l - n, " %x x%g", dtx[k].le, dtx[k].f);
        LOG("%s", l);
    }
}

static uint32_t cuts;

static void report(const char *why)
{
    char l[256]; int n = snprintf(l, sizeof l, "aiexp: %s t=%.1f s: %u crashes (%u demo cuts left out), per car", why, game_t, total, cuts);
    for (int k = 0; k < 8; k++) n += snprintf(l + n, sizeof l - n, " %u", car[k].crashes);
    n += snprintf(l + n, sizeof l - n, "; tyre dead zone hits %d (player car %d)", tyre_dz_hits, tyre_dz_player);
    LOG("%s", l);
    if (w_n) watch_report();
}
void aiexp_exit(void) { if (crash_on) report("end"); }

/* events wait 0.15 s: 3 or more cars dropping within 0.15 s of each other = a cut of the attract demo (the cars are
 * put somewhere else or frozen together), not crashes: dropped, counted as cuts */
static struct { double t, mx, v, nd; uint32_t car; float dt; } pend[32]; static int npend;
static void flush_events(int all)
{
    while (npend && (all || game_t - pend[0].t > 0.15)) {
        int near = 0; uint32_t seen = 0;
        for (int k = 0; k < npend; k++) if (pend[k].t - pend[0].t <= 0.15 && !(seen & (1u << pend[k].car))) { seen |= 1u << pend[k].car; near++; }
        if (near >= 3) {
            cuts++; LOG("aiexp: group at %.2f s (%d cars together, nearest car %.0f units)", pend[0].t, near, pend[0].nd);
            int k2 = 0; double t0 = pend[0].t;
            for (int k = 0; k < npend; k++) if (pend[k].t - t0 > 0.15) pend[k2++] = pend[k];
            npend = k2; continue;
        }
        uint32_t i = pend[0].car; car[i].crashes++; total++;
        LOG("aiexp: crash car %u at %.2f s, %.0f -> %.0f units/s (dt %.4f), nearest car %.0f units", i, pend[0].t, pend[0].mx, pend[0].v, pend[0].dt, pend[0].nd);
        for (int k = 1; k < npend; k++) pend[k - 1] = pend[k];
        npend--;
    }
}

static void step(void)
{
    float dtr = gf(DT_RAW);
    if (!(dtr > 0 && dtr < 1)) return;
    game_t += dtr;
    flush_events(0);
    uint32_t n = g32(NCARS); if (n > 8) n = 8;
    int32_t X[8], Z[8]; int still = 0, jump = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t b = CARS + i * CAR_SZ;
        X[i] = (int32_t)g32(b + 0x4d8); Z[i] = (int32_t)g32(b + 0x4e0);
        if (car[i].have) {
            if (X[i] == car[i].x && Z[i] == car[i].z) still++;
            double dx = (double)X[i] - car[i].x, dz = (double)Z[i] - car[i].z;
            if (__builtin_sqrt(dx * dx + dz * dz) / dtr > 200000) jump++;
        }
    }
    int cut = n && (jump || still >= (int)n - 1);
    for (uint32_t i = 0; i < n; i++) {
        if (car[i].have && cut) car[i].hn = 0;
        else if (car[i].have) {
            double dx = (double)X[i] - car[i].x, dz = (double)Z[i] - car[i].z, v = __builtin_sqrt(dx * dx + dz * dz) / dtr;
            double mx = 0; int k2 = 0;
            for (int k = 0; k < car[i].hn; k++) if (game_t - car[i].ht[k] <= 1.0) { car[i].hist[k2] = car[i].hist[k]; car[i].ht[k2] = car[i].ht[k]; if (car[i].hist[k2] > mx) mx = car[i].hist[k2]; k2++; }
            car[i].hn = k2;
            if (mx > 6000 && v < 0.45 * mx && game_t >= car[i].quiet_until && npend < 32) {
                car[i].quiet_until = game_t + 3.0;
                { double nd = 1e9; for (uint32_t j = 0; j < n; j++) if (j != i) { double ex = (double)X[j] - X[i], ez = (double)Z[j] - Z[i], d = __builtin_sqrt(ex * ex + ez * ez); if (d < nd) nd = d; } pend[npend].nd = nd; }
                pend[npend].t = game_t; pend[npend].mx = mx; pend[npend].v = v; pend[npend].car = i; pend[npend].dt = gf(DT); npend++;
            }
            if (car[i].hn < 64) { car[i].hist[car[i].hn] = (float)v; car[i].ht[car[i].hn] = game_t; car[i].hn++; }
        }
        car[i].x = X[i]; car[i].z = Z[i]; car[i].have = 1;
    }
    if (game_t >= next_rep) { flush_events(1); report("so far"); next_rep += 20.0; }
    {   /* env S2CARLOG=1 (with S2AICRASH=1): every second of game time, each car's state (other games' tracks) */
        static int on = -1; static double next_log;
        if (on < 0) { const char *e = getenv("S2CARLOG"); on = e && *e == '1'; }
        if (on && game_t >= next_log) {
            next_log = game_t + 1.0;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t b = CARS + i * CAR_SZ;
                LOG("carlog t %.0f car %u: pos %d %d %d mph %.1f gear %d seg %d trkpos %.2f side %.0f dir %.3f lap %d ground %.2f surf %d %d %d %d",
                    game_t, i, (int32_t)g32(b + 0x4d8), (int32_t)g32(b + 0x4dc), (int32_t)g32(b + 0x4e0), gf(b + 0x4fc), (int32_t)g32(b + 0xc7c),
                    (int32_t)g32(b + 0xc8), gf(b + 0x4b8), gf(b + 0x4c0), gf(b + 0x4c4), (int32_t)g32(b + 0x4a8), gf(b + 0x510),
                    (int32_t)g32(b + 0x5d0), (int32_t)g32(b + 0x640), (int32_t)g32(b + 0x6b0), (int32_t)g32(b + 0x720));
            }
        }
    }
}

/* called by rc_lift_enter before anything else; returns 1 when it ran the function itself */
/* env S2WATCH=off[,off...] (hex car-record offsets, up to 4): at every function entry the dword at that offset of every
 * car is compared with its last value; a change was written after the previous entry (prev) and before this one (le).
 * Tallied by (offset, prev, le) and logged at each report; the first 12 changes are logged with the values. */
static struct { uint32_t off, prev, le, n; } w_tab[64]; static int w_ntab;
static void watch_check(uint32_t le)
{
    for (int i = 0; i < w_n; i++) for (int k = 0; k < 8; k++) {
        uint32_t v = RD32(RA(CARS) + CAR_SZ * k + w_off[i]);
        if (v == w_last[i][k]) continue;
        if (w_init) {
            int t; for (t = 0; t < w_ntab; t++) if (w_tab[t].off == w_off[i] && w_tab[t].prev == w_prev && w_tab[t].le == le) break;
            if (t == w_ntab && w_ntab < 64) { w_tab[t].off = w_off[i]; w_tab[t].prev = w_prev; w_tab[t].le = le; w_tab[t].n = 0; w_ntab++; }
            if (t < 64) w_tab[t].n++;
            if (w_logged < 12) { w_logged++; float a, b; memcpy(&a, &w_last[i][k], 4); memcpy(&b, &v, 4);
                LOG("watch: car %d +%x %08x (%g) -> %08x (%g) between %x and %x", k, w_off[i], w_last[i][k], a, v, b, w_prev, le); }
        }
        w_last[i][k] = v;
    }
    w_init = 1; w_prev = le;
}
static void watch_report(void)
{
    for (int t = 0; t < w_ntab; t++) LOG("watch: +%x written between %x and %x: %u times", w_tab[t].off, w_tab[t].prev, w_tab[t].le, w_tab[t].n);
}
/* crash diagnosis (2026-12-11): 0x33b0c (nearest track point to the position in [0x13d1a4] x / [0x13d1ac] z, via the
 * 8192-unit cell grid at [0x133710]) sometimes reads a garbage pointer (also seen with the original code on 2026-12-08).
 * Ring of the last calls, dumped by the crash logger (host_win32.c); positions outside the grid are logged at once. */
static struct { double t; uint32_t ret, flag; int32_t x, z; } r33[16]; static unsigned r33n; static double r33_warn = -1;
static void ring_33b0c(RcCpu *c)
{
    int32_t x = (int32_t)RD32(RA(0x13d1a4u)), z = (int32_t)RD32(RA(0x13d1acu));
    unsigned i = r33n++ & 15;
    r33[i].t = game_t; r33[i].ret = RD32(c->esp); r33[i].flag = c->eax; r33[i].x = x; r33[i].z = z;
    if ((x < -0xfe000 || x > 0xfe000 || z < -0xfe000 || z > 0xfe000) && game_t > r33_warn) {
        r33_warn = game_t + 1.0;
        LOG("aiexp: 0x33b0c called with a position outside the grid: x %d z %d at %.2f s (caller %08x)", x, z, game_t, r33[i].ret);
        for (int k = 0; k < (int)RD32(RA(NCARS)) && k < 8; k++) {
            uint32_t b = RA(CARS) + CAR_SZ * k;
            LOG("aiexp:   car %d: x %d y %d z %d", k, (int32_t)RD32(b + 0x4d8), (int32_t)RD32(b + 0x4dc), (int32_t)RD32(b + 0x4e0));
        }
    }
}
void aiexp_crash_dump(void)
{
    if (!aiexp_on) return;
    LOG("aiexp: last 0x33b0c calls (oldest first; caller = guest return address):");
    for (unsigned k = 0; k < 16; k++) { unsigned i = (r33n + k) & 15; if (r33n <= k && r33n < 16) continue;
        LOG("aiexp:   t %.2f caller %08x flag %u x %d z %d", r33[i].t, r33[i].ret, r33[i].flag, r33[i].x, r33[i].z); }
    for (int k = 0; k < (int)RD32(RA(NCARS)) && k < 8; k++) {
        uint32_t b = RA(CARS) + CAR_SZ * k;
        LOG("aiexp:   car %d: x %d y %d z %d speed %.1f", k, (int32_t)RD32(b + 0x4d8), (int32_t)RD32(b + 0x4dc), (int32_t)RD32(b + 0x4e0), gf(CARS + CAR_SZ * k + 0x500));
    }
}
int aiexp_enter(RcCpu *c, uint32_t le)
{
    if (w_n) watch_check(le);
    if (le == 0x33b0cu) ring_33b0c(c);
    if (in_hook) return 0;
    /* S2AIPOS=1: the per-step car position store of 0x2b43c (chop calls returning to 2bd1a / 2bd31) rounds to nearest
     * instead of truncating toward zero; 2 = also the contact push of 0x2c3e4 (2cb29 / 2cb30) */
    if (pos_round && le == 0x56dd8u) {
        uint32_t r = RD32(c->esp);
        if (r == RA(0x2bd1au) || r == RA(0x2bd31u) || (pos_round > 1 && (r == RA(0x2cb29u) || r == RA(0x2cb30u)))) {
            __asm__ volatile("frndint" ::: "memory");   /* game control word: round to nearest */
            rc_ret = r; c->esp += 4; return 1;
        }
        return 0;
    }
    if (le == 0x50dd6u) {
        if (crash_on) step();
        if (force_fps <= 0) return 0;
        in_hook = 1; rc_lookup(RA(le))(c); in_hook = 0;
        if (!rc_fault) { uint32_t t = RA(0x13fcb8u) + 400u * (uint32_t)force_fps; memcpy(MP(RA(0x144ad8u)), &t, 4); }
        return 1;
    }
    for (int k = 0; k < ndtx; k++) if (dtx[k].le == le) {
        float d0 = gf(DT);
        sf(DT, d0 * dtx[k].f);
        in_hook = 1; rc_lookup(RA(le))(c); in_hook = 0;
        sf(DT, d0);
        return 1;
    }
    return 0;
}
