/* Physics map probe (env S2PHYSPROBE=<frames>, test builds; for the PS1 port study of the original physics).
 *
 * The simulation functions listed in watch[] are subtree roots (the race step 0x34c3c and the per-car update 0x34d18
 * three levels down). On entry to one of them, everything the data object (0x130000 .. 0x1a4ee0) changed since the
 * previous watched entry is charged to the previously entered watched function (approximate: writes of the caller
 * between two calls count for the earlier callee), and the guest memory reads in between are counted per 4 KB page.
 * After <frames> race steps (entries of 0x34d18) the table goes to the log: per function, calls, the dwords changed
 * (car records as field offsets 0..0xcbf, the rest as LE ranges), the pages read. */
#include "runtime.h"
#include "rc_runtime.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

int rc_probe_on;
static const uint32_t watch[] = {
    0x36570, 0x50dd6, 0x52280, 0x34d18, 0x34fc4, 0x35354, 0x35700, 0x35cac, 0x35e84, 0x33cf0, 0x34a98, 0x3a0a0,
    0x264c0, 0x265e0, 0x265f4, 0x26608, 0x2a464, 0x2a99c, 0x2f4d8, 0x30384, 0x367e4, 0x3a280, 0x3a448, 0x503c8,
    0x28d6c, 0x2d188, 0x27164, 0x20f70, 0x21238, 0x293d8, 0x2b43c, 0x2bdb8, 0x2dc0c, 0x33b0c, 0xbbad0, 0x290e4,
    0x2ad08, 0x2b1ac, 0x2c3e4, 0x2e03c, 0x2923c, 0x2f8f4, 0x34288, 0xbb934, 0x32c3c, 0x330f0, 0x2cd68, 0x2ddfc,
    0x3a65c, 0x3a800, 0x25590, 0x27278, 0xbcdaa, 0xbc048, 0xda5ed,
};
#define NW (sizeof watch / sizeof watch[0])
#define D_LO 0x130000u
#define D_HI 0x1a4ee0u
#define ND ((D_HI - D_LO) / 4)
#define CAR0 0x1396d8u
#define CARSZ 0xcc0u
#define NPG 0x400   /* pages of the first 4 MB (LE) */

static uint32_t *snap;
static uint16_t (*chg)[ND];            /* per watched function: times each dword changed */
static uint32_t (*rdpg)[NPG];          /* per watched function: reads per page */
static uint32_t calls_[NW], rd_other;
#define NHP 1024                       /* heap reads per 64 KB from the DPMI heap base (64 MB) */
static uint32_t (*rdheap)[NHP];
extern uint32_t rt_heap_base;
/* active watched functions: (index, guest esp at entry = its return slot); a function has returned once a later entry
 * sees an esp at or above its slot */
static struct { int w; uint32_t esp; } stk[64]; static int nstk;
static int cur = -1, frames, limit, done;

static int widx(uint32_t le)
{
    int l = 0, h = NW - 1;
    static uint32_t sorted[NW]; static int idx[NW], init;
    if (!init) {
        for (int i = 0; i < (int)NW; i++) { sorted[i] = watch[i]; idx[i] = i; }
        for (int i = 1; i < (int)NW; i++) for (int j = i; j > 0 && sorted[j - 1] > sorted[j]; j--) {
            uint32_t t = sorted[j]; sorted[j] = sorted[j - 1]; sorted[j - 1] = t; int u = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = u; }
        init = 1;
    }
    while (l <= h) { int m = (l + h) / 2; if (sorted[m] == le) return idx[m]; if (sorted[m] < le) l = m + 1; else h = m - 1; }
    return -1;
}

static void report(void)
{
    FILE *f = fopen("physprobe.txt", "w");
    if (!f) return;
    fprintf(f, "physics probe: %d race steps; reads outside the image and the heap: %u; heap base %08x (LE %08x)\n", frames, rd_other, rt_heap_base, rt_heap_base - rc_delta);
    for (unsigned w = 0; w < NW; w++) {
        if (!calls_[w]) { fprintf(f, "\n%05x: not called\n", watch[w]); continue; }
        fprintf(f, "\n%05x: %u calls\n  car fields written:", watch[w], calls_[w]);
        /* car record fields: union over the 8 cars, as offset ranges */
        static uint8_t fld[CARSZ / 4];
        memset(fld, 0, sizeof fld);
        for (uint32_t c = 0; c < 8; c++) for (uint32_t o = 0; o < CARSZ / 4; o++) if (chg[w][(CAR0 - D_LO) / 4 + c * CARSZ / 4 + o]) fld[o] |= 1u << (c & 7 ? 1 : 0);
        for (uint32_t o = 0; o < CARSZ / 4; o++) if (fld[o]) {
            uint32_t e = o; while (e + 1 < CARSZ / 4 && fld[e + 1]) e++;
            fprintf(f, " %x-%x%s", o * 4, e * 4 + 3, fld[o] == 1 ? "(car0)" : fld[o] == 2 ? "(others)" : "");
            o = e;
        }
        fprintf(f, "\n  other data written:");
        for (uint32_t i = 0; i < ND; i++) {
            uint32_t a = D_LO + 4 * i;
            if (a >= CAR0 && a < CAR0 + 8 * CARSZ) { i = (CAR0 + 8 * CARSZ - D_LO) / 4 - 1; continue; }
            if (a >= 0x1a4000) break;   /* the game stack */
            if (!chg[w][i]) continue;
            uint32_t e = i; while (e + 1 < ND && chg[w][e + 1] && !(D_LO + 4 * (e + 1) >= CAR0 && D_LO + 4 * (e + 1) < CAR0 + 8 * CARSZ)) e++;
            fprintf(f, " %x-%x", a, D_LO + 4 * e + 3);
            i = e;
        }
        fprintf(f, "\n  pages read (LE page: count):");
        for (int p = 0; p < NPG; p++) if (rdpg[w][p] && p != 0x1a4) fprintf(f, " %x:%u", p << 12, rdpg[w][p]);
        fprintf(f, "\n  heap read (offset from the DPMI heap base, 64 KB: count):");
        for (int p = 0; p < NHP; p++) if (rdheap[w][p]) fprintf(f, " %x:%u", p << 16, rdheap[w][p]);
        fprintf(f, "\n");
    }
    fclose(f);
    LOG("physprobe: report written (physprobe.txt), %d race steps", frames);
}

static void charge(void)
{
    uint32_t *d = (uint32_t *)MP(RA(D_LO));
    if (cur >= 0) for (uint32_t i = 0; i < ND; i++) if (d[i] != snap[i]) { if (chg[cur][i] < 65535) chg[cur][i]++; }
    memcpy(snap, d, ND * 4);
}

void rc_probe_enter(uint32_t le, uint32_t esp)
{
    if (done) return;
    if (!snap) {
        const char *e = getenv("S2PHYSPROBE");
        limit = e ? atoi(e) : 0;
        if (limit <= 0) { rc_probe_on = 0; return; }
        snap = calloc(ND, 4); chg = calloc(NW, sizeof *chg); rdpg = calloc(NW, sizeof *rdpg); rdheap = calloc(NW, sizeof *rdheap);
        memcpy(snap, MP(RA(D_LO)), ND * 4);
        LOG("physprobe: on, %d race steps, %d functions watched", limit, (int)NW);
    }
    int w = widx(le);
    if (w < 0) return;
    /* the writes since the last event: to the innermost function still active, or the last one that returned */
    int ret = -1;
    while (nstk && stk[nstk - 1].esp <= esp) ret = stk[--nstk].w;
    cur = ret >= 0 ? ret : nstk ? stk[nstk - 1].w : -1;
    charge();
    if (nstk < 64) { stk[nstk].w = w; stk[nstk].esp = esp; nstk++; }
    cur = w; calls_[w]++;
    if (le == 0x34d18 && ++frames >= limit) { done = 1; rc_probe_on = 0; report(); }
}

void rc_probe_rd(uint32_t a)
{
    if (cur < 0) return;
    uint32_t le = a - rc_delta;
    if (le < (uint32_t)NPG << 12) rdpg[cur][le >> 12]++;
    else { uint32_t h = a - rt_heap_base; if (h < (uint32_t)NHP << 16) rdheap[cur][h >> 16]++; else rd_other++; }
}

/* called once at start (main): the probe costs a test per read, so it is off unless asked */
void physprobe_init(void) { if (getenv("S2PHYSPROBE")) rc_probe_on = 1; }
