/* Binary patches applied to the loaded game image. Addresses are original
 * LE virtual addresses (as in the unmodified executable); every patch checks
 * the original bytes first so a different game build is never corrupted. */
#include "runtime.h"
#include "portmenu.h"
#include <string.h>
#include <stdio.h>
#include <strings.h>
#include <stdlib.h>
void rc_patch_handled(uint32_t lin, uint32_t len);   /* rc_runtime.c: patched bytes the generated code handles itself */
static int pad_ok;
#include "patch_funcs.h"

typedef struct { const char *exe; uint32_t va; uint8_t orig[8]; int olen; uint8_t repl[8]; int rlen; const char *what; } Patch;

static const Patch patches[] = {
    /* frame limiter: wait for 1 timer tick (100 Hz) instead of 2 (50 fps cap); vsync paces at 60 */
    /* Frame timing. The game derives its per-frame dt from a 100 Hz tick count
     * (0x519ea * 0.01 s) and clamps dt to >= 0.02 s, i.e. it was built for at
     * most 50 fps: above that the simulation runs too fast. Replace the tick
     * wait with a host call that stores the real elapsed time in 100 us units,
     * scale the tick constant to match and lower the dt floor to 2 ms. */
    { "S2_3DFX.EXE", 0x50bc6, { 0xe8, 0xe9, 0x0d, 0, 0 }, 5, { 0xcd, 0xf6, 0x90, 0x90, 0x90 }, 5, "frame timer (menus)" },
    { "S2_3DFX.EXE", 0x50c68, { 0xe8, 0x47, 0x0d, 0, 0 }, 5, { 0xcd, 0xf6, 0x90, 0x90, 0x90 }, 5, "frame timer (race)" },
    { "S2_3DFX.EXE", 0x131c38, { 0x7b,0x14,0xae,0x47,0xe1,0x7a,0x84,0x3f }, 8, { 0x2d,0x43,0x1c,0xeb,0xe2,0x36,0x1a,0x3f }, 8, "tick = 100 us (menus)" },
    { "S2_3DFX.EXE", 0x131c58, { 0x7b,0x14,0xae,0x47,0xe1,0x7a,0x84,0x3f }, 8, { 0x2d,0x43,0x1c,0xeb,0xe2,0x36,0x1a,0x3f }, 8, "tick = 100 us (race)" },
    { "S2_3DFX.EXE", 0x131c50, { 0x7b,0x14,0xae,0x47,0xe1,0x7a,0x94,0x3f }, 8, { 0xfc,0xa9,0xf1,0xd2,0x4d,0x62,0x60,0x3f }, 8, "dt floor 2 ms (menus)" },
    { "S2_3DFX.EXE", 0x131c8c, { 0x7b,0x14,0xae,0x47,0xe1,0x7a,0x94,0x3f }, 8, { 0xfc,0xa9,0xf1,0xd2,0x4d,0x62,0x60,0x3f }, 8, "dt floor 2 ms (race)" },
    { "S2_3DFX.EXE", 0x50c48, { 0x0a,0xd7,0xa3,0x3c }, 4, { 0x6f,0x12,0x03,0x3b }, 4, "dt floor value (menus)" },
    { "S2_3DFX.EXE", 0x50d30, { 0x0a,0xd7,0xa3,0x3c }, 4, { 0x6f,0x12,0x03,0x3b }, 4, "dt floor value (race)" },
};

static uint32_t va_to_lin(uint32_t va);
uint32_t va_to_lin_pub(uint32_t va) { return va_to_lin(va); }
static uint32_t va_to_lin(uint32_t va)
{
    for (uint32_t i = 0; i < rt.img.nobj; i++) {
        LEObj *o = &rt.img.obj[i];
        if (va >= o->orig_base && va < o->orig_base + o->vsize) return o->base + (va - o->orig_base);
    }
    return 0;
}

static int is_s2_3dfx;
void frame_ticks_set(int n);
void code_dump(const char *name);
/* the original race loop (no frame-timer patches, no fixed-step sim). Always in the 64-bit build: those
 * patches run x86 code made at run time, which that build cannot execute. */
static int orig_loop(void)
{
#ifdef _WIN64
    return 1;
#else
    return getenv("S2ORIG") != 0;
#endif
}
void apply_patches(const char *exe_name)
{
    is_s2_3dfx = !strcasecmp(exe_name, "S2_3DFX.EXE");
    for (size_t i = 0; i < sizeof patches / sizeof patches[0]; i++) {
        const Patch *p = &patches[i];
        if (strcasecmp(p->exe, exe_name)) continue;
        if ((orig_loop() || getenv("S2NOFT")) && (strstr(p->what, "timer") || strstr(p->what, "tick") || strstr(p->what, "dt floor"))) continue;   /* S2NOFT: fixed-step sim without the frame-timer patches */
        uint32_t lin = va_to_lin(p->va);
        if (!lin) continue;
        if (p->olen && memcmp(LIN(lin), p->orig, p->olen)) { LOG("patch '%s' skipped: bytes differ", p->what); continue; }
        memcpy(LIN(lin), p->repl, p->rlen);
        LOG("patch: %s at %08x", p->what, lin);
    }
    /* function replacements (patch_funcs.h): tools/s2rc.c translates the patched bytes, so the C
     * versions of these functions are the patched code */
    if (is_s2_3dfx) for (size_t i = 0; i < sizeof func_patches / sizeof func_patches[0]; i++) {
        const FuncPatch *p = &func_patches[i];
        uint32_t lin = va_to_lin(p->va);
        if (!lin) continue;
        if (getenv("S2NOFAR") && strstr(p->what, "far plane")) { LOG("patch '%s' skipped (S2NOFAR)", p->what); continue; }   /* 32-bit original code only */
        if (p->olen && memcmp(LIN(lin), p->orig, p->olen)) { LOG("patch '%s' skipped: bytes differ", p->what); continue; }
        memcpy(LIN(lin), p->repl, p->rlen); rc_patch_handled(lin, p->rlen);
        LOG("patch: %s at %08x", p->what, lin);
    }
    if (!strcasecmp(exe_name, "S2_3DFX.EXE") && !getenv("S2NOSEGP")) { void apply_seg_patches(void); apply_seg_patches(); }
    if (!strcasecmp(exe_name, "S2_3DFX.EXE") && !getenv("S2NOSIM") && !orig_loop()) { void apply_sim_patch(void); apply_sim_patch(); }
    /* (the far-plane routine 849d4 is now in patch_funcs.h) */
    if (!strcasecmp(exe_name, "S2_3DFX.EXE") && !getenv("S2NOPAD")) { void apply_pad_patch(void); apply_pad_patch(); }
    if (!strcasecmp(exe_name, "S2_3DFX.EXE") && !getenv("S2NOSUBPIX")) { void apply_subpix_patch(void); apply_subpix_patch(); }
    if (is_s2_3dfx && getenv("S2TICKS")) frame_ticks_set(atoi(getenv("S2TICKS")));
    if (is_s2_3dfx) {   /* frame dt cap (user 2026-12-08: physics / game logic bugs, then a crash, when frames run late): the 100 Hz counter the
                           game turns into its frame dt stops at N ticks (default 2 = 0.02 s, the 50 fps step): a late frame slows game time
                           a little instead of feeding the physics a big step. env S2DTCAP=0 = off (original) */
        extern volatile uint32_t rc_dt_cap, rc_frame_ticks; const char *e = getenv("S2DTCAP"); int cap = e ? atoi(e) : 2;
        rc_dt_cap = cap > 0 && (uint32_t)cap < rc_frame_ticks ? rc_frame_ticks : (uint32_t)(cap < 0 ? 0 : cap);
        LOG("frame dt cap: %u ticks (S2DTCAP)", rc_dt_cap); }
    /* test switch S2MAP=N: every race (the intro demo too) loads data\mapN.dat. The table at 133218
     * turns the race number (0..6) into the map number - 1 (0 2 3 4 5 1 6); fill it with N - 1. Data only. */
    if (is_s2_3dfx && getenv("S2MAP")) {
        int m = atoi(getenv("S2MAP")); uint32_t lin = va_to_lin(0x133218);
        static const int32_t orig[7] = { 0, 2, 3, 4, 5, 1, 6 };
        if (m >= 1 && m <= 7 && lin && !memcmp(LIN(lin), orig, sizeof orig)) {
            for (int i = 0; i < 7; i++) ((int32_t *)LIN(lin))[i] = m - 1;
            LOG("test: S2MAP=%d, every race uses map%d", m, m);
        } else LOG("test: S2MAP=%s ignored", getenv("S2MAP"));
    }
    if (is_s2_3dfx && getenv("S2CODEDUMP")) code_dump("code_load.bin");
}

/* test S2CODEDUMP=1: write the game code object (LE 20000..f0ae0) at load and during the race, to find
 * code bytes the game rewrites that the recompiler does not read from memory (unhandled SMC) */
void code_dump(const char *name)
{
    uint32_t lin = va_to_lin(0x20000); FILE *f = lin ? fopen(name, "wb") : NULL;
    if (f) { fwrite(LIN(lin), 1, 0xd0ae0, f); fclose(f); LOG("test: code dump %s", name); }
}

/* ---------------------------------------------------------------------------
 * Renderer FS:/GS: accesses. The 3D pipeline (cull/clip/setup, 0x7a000-0x7d600
 * and 0xcb000-0xd8000) addresses two static vertex arrays through DPMI
 * selectors with non-zero bases (FS <- [0x1546d8] = va 0x6aa00, GS <-
 * [0x1546d4] = va 0x6a9f8). Neither host can install such descriptors, and
 * on Windows the hardware FS/GS silently stay TEB/flat, so every access read
 * or wrote the wrong memory. The accesses are rewritten as flat ones with the
 * base folded into a disp32: in place when the instruction already has a
 * disp32, otherwise a short run of whole instructions is moved to a stub in
 * the thunk area (see tools/segsites.py, which generated segpatch_tab.h). */
#include "segpatch_tab.h"

#define SEGSTUB_BASE (THUNK_BASE + 0x8000)
#define SEGSTUB_END  RC_AREA

typedef struct { int seg, pre, oi, mi, mod, rm, sibi, di, dlen, special; } Insn;

static int insn_parse(const uint8_t *b, Insn *d)
{
    int i = 0; d->seg = 0;
    while (b[i] == 0x66 || b[i] == 0xf2 || b[i] == 0xf3 || b[i] == 0x64 || b[i] == 0x65 ||
           b[i] == 0x26 || b[i] == 0x2e || b[i] == 0x36 || b[i] == 0x3e) {
        if (b[i] == 0x64 || b[i] == 0x65) d->seg = b[i];
        i++;
    }
    d->pre = i; d->oi = i;
    i += b[i] == 0x0f ? 2 : 1;
    d->mi = i;
    uint8_t m = b[i]; d->mod = m >> 6; d->rm = m & 7;
    if (d->mod == 3) return 0;
    int j = i + 1; d->sibi = -1;
    if (d->rm == 4) { d->sibi = j; j++; }
    d->di = j;
    d->special = d->mod == 0 && (d->rm == 5 || (d->rm == 4 && (b[d->sibi] & 7) == 5));
    d->dlen = d->special || d->mod == 2 ? 4 : d->mod == 1 ? 1 : 0;
    return 1;
}

static uint32_t seg_fs_base, seg_gs_base;

/* emit one instruction from the original window into the stub; returns bytes written */
static int seg_emit(uint8_t *out, uint32_t out_lin, const uint8_t *b, int len, uint32_t orig_lin)
{
    Insn d;
    int i = 0; while (b[i] == 0x66 || b[i] == 0xf2 || b[i] == 0xf3) i++;
    if ((b[i] == 0x64 || b[i] == 0x65) && insn_parse(b, &d)) {
        uint32_t base = d.seg == 0x64 ? seg_fs_base : seg_gs_base;
        int n = 0;
        for (int k = 0; k < d.pre; k++) if (b[k] != 0x64 && b[k] != 0x65) out[n++] = b[k];
        for (int k = d.oi; k < d.mi; k++) out[n++] = b[k];
        int32_t disp = d.dlen == 4 ? (int32_t)(b[d.di] | b[d.di+1] << 8 | b[d.di+2] << 16 | (uint32_t)b[d.di+3] << 24)
                     : d.dlen == 1 ? (int8_t)b[d.di] : 0;
        disp += (int32_t)base;
        out[n++] = d.special ? b[d.mi] : (uint8_t)((b[d.mi] & 0x3f) | 0x80);
        if (d.sibi >= 0) out[n++] = b[d.sibi];
        memcpy(out + n, &disp, 4); n += 4;
        for (int k = d.di + d.dlen; k < len; k++) out[n++] = b[k];   /* immediate */
        return n;
    }
    int32_t rel; uint32_t tgt;
    if (b[0] == 0xeb || (b[0] >= 0x70 && b[0] <= 0x7f)) {
        tgt = orig_lin + len + (int8_t)b[1];
        if (b[0] == 0xeb) { out[0] = 0xe9; rel = tgt - (out_lin + 5); memcpy(out + 1, &rel, 4); return 5; }
        out[0] = 0x0f; out[1] = 0x80 | (b[0] & 0xf); rel = tgt - (out_lin + 6); memcpy(out + 2, &rel, 4); return 6;
    }
    if (b[0] == 0xe9 || b[0] == 0xe8) {
        memcpy(&rel, b + 1, 4); tgt = orig_lin + 5 + rel;
        out[0] = b[0]; rel = tgt - (out_lin + 5); memcpy(out + 1, &rel, 4); return 5;
    }
    if (b[0] == 0x0f && (b[1] & 0xf0) == 0x80) {
        memcpy(&rel, b + 2, 4); tgt = orig_lin + 6 + rel;
        out[0] = 0x0f; out[1] = b[1]; rel = tgt - (out_lin + 6); memcpy(out + 2, &rel, 4); return 6;
    }
    memcpy(out, b, len);
    return len;
}

void apply_seg_patches(void)
{
    uint32_t fs_lin = va_to_lin(SEG_FS_BASE_VA), gs_lin = va_to_lin(SEG_GS_BASE_VA);
    uint32_t l740 = va_to_lin(0x7c740), l436 = va_to_lin(0x7c436);
    static const uint8_t ld_gs[] = { 0x8e, 0x2d, 0xd4, 0x46 }, ld_fs[] = { 0x8e, 0x25, 0xd8, 0x46 }, ld_es[] = { 0x66, 0x2e, 0x8e, 0x05 };
    if (!fs_lin || !l740 || memcmp(LIN(l740), ld_gs, 4) || memcmp(LIN(l740 + 6), ld_fs, 4) || memcmp(LIN(l436), ld_es, 4)) {
        LOG("seg patches: renderer not recognised, skipped"); return;
    }
    seg_fs_base = fs_lin; seg_gs_base = gs_lin;
    int ninp = 0, nwin = 0;
    for (size_t k = 0; k < sizeof seg_inplace / sizeof seg_inplace[0]; k++) {
        uint32_t lin = va_to_lin(seg_inplace[k]); uint8_t *b = LIN(lin); Insn d;
        if (!insn_parse(b, &d) || !d.seg || d.dlen != 4) { LOG("seg patch: in-place %x unexpected", seg_inplace[k]); continue; }
        uint32_t base = d.seg == 0x64 ? seg_fs_base : seg_gs_base, disp;
        for (int i = 0; i < d.pre; i++) if (b[i] == d.seg) b[i] = 0x3e;
        memcpy(&disp, b + d.di, 4); disp += base; memcpy(b + d.di, &disp, 4);
        rc_patch_handled(lin, d.di + 4);
        ninp++;
    }
    uint32_t stub = SEGSTUB_BASE;
    for (size_t k = 0; k < sizeof seg_windows / sizeof seg_windows[0]; k++) {
        const SegWindow *w = &seg_windows[k];
        uint32_t lin = va_to_lin(w->va); uint8_t *b = LIN(lin);
        if (memcmp(b, seg_orig[k], 3)) { LOG("seg patch: window %x bytes differ", w->va); continue; }
        if (stub + 128 > SEGSTUB_END) { LOG("seg patch: stub area full"); break; }
        uint8_t *out = LIN(stub); uint32_t o = 0, at = lin, total = 0;
        for (int i = 0; i < w->n; i++) { o += seg_emit(out + o, stub + o, LIN(at), w->len[i], at); at += w->len[i]; total += w->len[i]; }
        int32_t rel = (lin + total) - (stub + o + 5);
        out[o] = 0xe9; memcpy(out + o + 1, &rel, 4); o += 5;
        rel = stub - (lin + 5);
        b[0] = 0xe9; memcpy(b + 1, &rel, 4); memset(b + 5, 0xcc, total - 5);
        rc_patch_handled(lin, total);
        stub += (o + 15) & ~15u; nwin++;
    }
    /* the selector loads are now dead weight (and each one trapped) */
    memset(LIN(l740), 0x90, 12);
    memset(LIN(l436), 0x90, 8);
    rc_patch_handled(l740, 12); rc_patch_handled(l436, 8);
    LOG("seg patches: %d in place, %d windows (%u stub bytes), FS base %08x GS base %08x",
        ninp, nwin, stub - SEGSTUB_BASE, seg_fs_base, seg_gs_base);
}

/* int F6, patched over the game's "wait for a timer tick" call before it
 * computes the frame dt: store the real elapsed time since the previous frame
 * in 0x519ea, in 100 us units (the tick constant was patched to match). An
 * cap (S2FPS, default 60) also sets the dt floor: the physics breaks below ~1/60 s. */
volatile int fps_request;
void cardbg_log(const char *tag)
{
    static int on = -1, n; if (on < 0) on = getenv("S2CARDBG") != 0;
    if (!on || n > 4000) return; n++;
    char b[1200]; int k = 0;
    for (int car = 0; car < 4; car++) {
        int32_t *r = LIN(va_to_lin(0x1396d8 + car * 0xcc0 + 0x4d4));
        float *m = LIN(va_to_lin(0x1396d8 + car * 0xcc0 + 0x514));
        k += snprintf(b + k, sizeof b - k, " | %d %d %d %d %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f", r[0], r[1], r[2], r[3], m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8]);
    }
    float dt; memcpy(&dt, LIN(va_to_lin(0x153d88)), 4);
    LOG("car %s dt=%.4f fl=%08x mode=%08x rp=%d t=%.3f%s", tag, dt, *(uint32_t *)LIN(va_to_lin(0x13fac0)), *(uint32_t *)LIN(va_to_lin(0x151748)), *(uint32_t *)LIN(va_to_lin(0x153af0)), *(float *)LIN(va_to_lin(0x1398c8)), b);
    { static FILE *df; static int rows; const char *dn = getenv("S2CARDUMP");
      if (dn && rows < 400 && *(int32_t *)LIN(va_to_lin(0x1396d8 + 0x4d8)) != 0) {
        if (!df) df = fopen(dn, "wb");
        if (df) { fwrite(LIN(va_to_lin(0x130000)), 1, 0x1a4ee0 - 0x130000 - 0x2000, df); rows++; fflush(df); } } }
}
void frame_timer(CPU *c)
{
    cardbg_log("F");
    if (getenv("S2VIEWALT")) { static int t; void set_view_distance(float); t ^= 1; set_view_distance(t ? (float)atof(getenv("S2VIEWALT")) : 1.0f); }
    if (getenv("S2VIEWDBG")) { static int n, mx; static int k0; if (!k0) { k0 = 1; void set_view_distance(float); set_view_distance((float)atof(getenv("S2VIEWDBG"))); }
        int32_t v; memcpy(&v, LIN(va_to_lin(0x7a8dc)), 4); if (v > mx) mx = v; if (++n % 300 == 0) { LOG("view: max objects %d", mx); mx = 0; } }
    (void)c;
    static uint64_t last; static uint32_t frac, min_us = 1;
    static int init;
    extern volatile int fps_request;
    if (!init || fps_request) {
        const char *e = getenv("S2FPS"); int f = fps_request ? fps_request : !init && e ? atoi(e) : 250;
        init = 1; fps_request = 0;
        if (f < 30) f = 30; if (f > 500) f = 500;
        min_us = 1000000u / f;
        /* menus keep the game's own variable dt (with a 4 ms floor); the race
         * runs its simulation in fixed 0.02 s steps (apply_sim_patch) */
        double fl = getenv("S2FLOOR") ? atof(getenv("S2FLOOR")) : 0.004; float ff = (float)fl;
        memcpy(LIN(va_to_lin(0x131c50)), &fl, 8); memcpy(LIN(va_to_lin(0x131c8c)), &fl, 8);
        memcpy(LIN(va_to_lin(0x50c48)), &ff, 4); memcpy(LIN(va_to_lin(0x50d30)), &ff, 4);
        LOG("frame timer: cap %d fps", f);
    }
    uint64_t now = host_time_us();
    if (!last) last = now - 20000;
    while (now - last < min_us) {
        if (min_us - (now - last) > 2000) host_sleep_ms(1);
        now = host_time_us();
    }
    uint64_t el = now - last + frac;
    last = now;
    uint32_t units = (uint32_t)(el / 100); frac = (uint32_t)(el % 100);
    if (units > 3000) { units = 3000; frac = 0; }
    if (!units) units = 1;
    if (getenv("S2FIXDT")) units = 200;
    *(uint32_t *)LIN(va_to_lin(0x519ea)) = units;
}

/* ---------------------------------------------------------------------------
 * Fixed-step simulation. The race loop calls 0x34c3c once per frame: input,
 * then the simulation (physics, AI, race clock - all driven by the frame dt
 * and by per-fps lookup tables picked from 1/dt), then the 3D render. Its call
 * is redirected to a stub that runs the simulation in 0.02 s steps (the rate
 * the game was tuned for) from a time accumulator, and renders once per
 * displayed frame; between steps the render sees the cars and camera
 * interpolated between the last two simulation states (simstate.c). */
#define SIMSTUB (THUNK_BASE + 0x7000)
static double SIM_DT = 0.02;

static uint8_t *emit_call(uint8_t *p, uint32_t at_lin, uint32_t target_lin)
{ int32_t r = target_lin - (at_lin + 5); p[0] = 0xe8; memcpy(p + 1, &r, 4); return p + 5; }

int sim_decoupled;
/* copy original code [va_lo, va_hi) to p; relative jumps inside it (or to its
 * end) stay valid, calls to the listed functions are re-targeted */
static uint8_t *copy_block(uint8_t *p, uint32_t at_lin, uint32_t va_lo, uint32_t va_hi, const uint32_t *calls, int ncalls)
{
    uint32_t len = va_hi - va_lo, src = va_to_lin(va_lo);
    memcpy(p, LIN(src), len);
    for (uint32_t i = 0; i + 5 <= len; i++) if (p[i] == 0xe8) {
        int32_t r0; memcpy(&r0, (uint8_t *)LIN(src) + i + 1, 4);
        for (int k = 0; k < ncalls; k++) if (src + i + 5 + r0 == va_to_lin(calls[k])) { emit_call(p + i, at_lin + i, va_to_lin(calls[k])); break; }
    }
    return p + len;
}

void apply_sim_patch(void)
{
    if (getenv("S2SIMDT")) SIM_DT = atof(getenv("S2SIMDT"));
    static const uint8_t loop_head[] = { 0xe8 };              /* 347a5: call 0x51889 */
    uint32_t loop_lin = va_to_lin(0x347a5);
    uint8_t *lp = LIN(loop_lin);
    int32_t rel; memcpy(&rel, lp + 1, 4);
    if (lp[0] != loop_head[0] || loop_lin + 5 + rel != va_to_lin(0x51889) ||
        ((uint8_t *)LIN(va_to_lin(0x34805)))[0] != 0xe8 || ((uint8_t *)LIN(va_to_lin(0x34c97)))[1] != 0x0d) {
        LOG("sim patch: race loop not recognised"); return;
    }
    uint8_t *b = LIN(SIMSTUB), *p = b;
#define AT ((uint32_t)(SIMSTUB + (p - b)))
#define CALLVA(va) p = emit_call(p, AT, va_to_lin(va))
#define ABS32(va) do { uint32_t _a = va_to_lin(va); memcpy(p, &_a, 4); p += 4; } while (0)
#define JCC32(op) (*p++ = 0x0f, *p++ = (op), p += 4, p - 4)
#define FIX32(at, target) do { int32_t _r = (int32_t)((target) - ((at) + 4)); memcpy((at), &_r, 4); } while (0)

    /* ---- SIMPART: 0x34c3c minus the render ---- */
    uint8_t *simpart = p;
    *p++ = 0x60; *p++ = 0x55; *p++ = 0x89; *p++ = 0xe5;           /* pusha; push ebp; mov ebp,esp */
    *p++ = 0x83; *p++ = 0xec; *p++ = 0x04; *p++ = 0x83; *p++ = 0xe4; *p++ = 0xf8;
    /* the physics/AI tables are picked from 1/dt (0x50dd6); outside the race
     * (menus) dt differs, so re-pick them for the fixed 0.02 s step */
    if (!(getenv("S2SIMVAR") && (atoi(getenv("S2SIMVAR")) & 1))) CALLVA(0x50dd6);
    CALLVA(0x52280);
    *p++ = 0x8a; *p++ = 0x25; ABS32(0x13fac0); *p++ = 0xf6; *p++ = 0xc4; *p++ = 0x01;
    uint8_t *j_sp_done = JCC32(0x85);
    *p++ = 0x8a; *p++ = 0x25; ABS32(0x13fac0); *p++ = 0xf6; *p++ = 0xc4; *p++ = 0x08;
    uint8_t *j_cars = JCC32(0x85);
    *p++ = 0xf6; *p++ = 0x05; ABS32(0x151748); *p++ = 0x04; *p++ = 0x74; *p++ = 0x07;
    CALLVA(0x35354); *p++ = 0xeb; uint8_t *j_b1 = p++;
    *p++ = 0x83; *p++ = 0x3d; ABS32(0x153af0); *p++ = 0x00; *p++ = 0x74; *p++ = 0x07;
    CALLVA(0x34fc4); *p++ = 0xeb; uint8_t *j_b2 = p++;
    CALLVA(0x34d18);
    *j_b1 = (uint8_t)(p - (j_b1 + 1)); *j_b2 = (uint8_t)(p - (j_b2 + 1));
    CALLVA(0x35700); CALLVA(0x35cac); CALLVA(0x35e84);
    FIX32(j_cars, p);
    { static const uint32_t c[] = { 0x33cf0 }; p = copy_block(p, AT, 0x34c97, 0x34d05, c, 1); }
    FIX32(j_sp_done, p);
    *p++ = 0x89; *p++ = 0xec; *p++ = 0x5d; *p++ = 0x61; *p++ = 0xc3;   /* mov esp,ebp; pop ebp; popa; ret */

    /* ---- the race loop (replaces 0x347a5..0x348cc) ---- */
    uint8_t *loop = p;
    *p++ = 0xcd; *p++ = 0xf7;                                      /* int F7: one more step? */
    *p++ = 0x85; *p++ = 0xc0;
    uint8_t *j_render = JCC32(0x84);
    *p++ = 0xbe; *p++ = 4; *p++ = 0; *p++ = 0; *p++ = 0;           /* mov esi,4 (loop invariant) */
    CALLVA(0x51889);
    { static const uint32_t c[] = { 0x3a0a0 }; p = copy_block(p, AT, 0x347aa, 0x347fb, c, 1); }   /* player input */
    /* 0x50c5a (frame dt) is replaced by the fixed step */
    CALLVA(0x36570);
    p = emit_call(p, AT, SIMSTUB + (uint32_t)(simpart - b));
    p = copy_block(p, AT, 0x3480a, 0x34872, 0, 0);                 /* race-end checks */
    p = copy_block(p, AT, 0x34881, 0x348bf, 0, 0);                 /* countdown */
    *p++ = 0xf6; *p++ = 0x05; ABS32(0x13fac0); *p++ = 0x01;        /* test byte [13fac0],1: leaving? */
    uint8_t *j_leave = JCC32(0x85);
    { int32_t r = (int32_t)(loop - (p + 5)); *p++ = 0xe9; memcpy(p, &r, 4); p += 4; }
    FIX32(j_leave, p);
    *p++ = 0xcd; *p++ = 0xf9;                                      /* int F9: no more steps this frame */
    FIX32(j_render, p);
    *p++ = 0xcd; *p++ = 0xf6;                                      /* frame pacing (fps cap) */
    *p++ = 0xcd; *p++ = 0xfa;                                      /* int FA: apply interpolation */
    *p++ = 0xb8; *p++ = 1; *p++ = 0; *p++ = 0; *p++ = 0;
    CALLVA(0x34a98);                                               /* 3D render */
    *p++ = 0xcd; *p++ = 0xf8;                                      /* int F8: restore state */
    CALLVA(0x56578);                                               /* finish frame, swap */
    CALLVA(0x518e1);
    *p++ = 0xf6; *p++ = 0x05; ABS32(0x13fac0); *p++ = 0x01;
    { uint8_t *j = JCC32(0x84); FIX32(j, loop); }
    { int32_t r = (int32_t)(va_to_lin(0x348cc) - (AT + 5)); *p++ = 0xe9; memcpy(p, &r, 4); p += 4; }
#undef AT
#undef CALLVA
#undef ABS32
#undef JCC32
#undef FIX32
    /* enter the new loop from 0x347a5 */
    { int32_t r = (int32_t)(SIMSTUB + (uint32_t)(loop - b) - (loop_lin + 5)); lp[0] = 0xe9; memcpy(lp + 1, &r, 4); }
    sim_decoupled = 1;
    LOG("sim patch: race loop runs logic at fixed %.0f Hz, stub %u bytes", 1.0 / SIM_DT, (unsigned)(p - b));
}

/* int F7: run one more simulation step before this frame's render?
 * int F9: the race loop is being left; int FA: about to render (interpolate);
 * int F8: render done (restore the true state). */
static double sim_acc;
static uint64_t sim_last;
static int sim_frame_start = 1;
void simstate_before_step(void);
void simstate_apply_interp(float alpha);
void simstate_restore(void);
void simstate_reset(void);
void cardbg_log(const char *tag);
static int sim_pending;             /* a step ran; charge its dt at the next query */
static int rd_stepped;              /* S2RDIFF: a step ran since the last render */
static double sim_last_cost = 0.02;
/* dt the step that just ran actually simulated: replay playback loads the
 * recorded frame dt into 0x153d8c, so a replay advances at its own pace */
static void sim_charge(void)
{
    if (!sim_pending) return;
    sim_pending = 0;
    float raw; memcpy(&raw, LIN(va_to_lin(0x153d8c)), 4);
    double cost = SIM_DT;
    if (*(uint32_t *)LIN(va_to_lin(0x153af0)) && raw > 0.004f && raw < 0.31f) cost = raw;
    { static int n; if (*(uint32_t *)LIN(va_to_lin(0x153af0)) && n < 40 && (n++ % 2 == 0)) LOG("sim: replay step raw dt %.4f -> cost %.4f", raw, cost); }
    sim_acc -= cost; sim_last_cost = cost;
}
int sim_in_race(void) { return sim_last && host_time_us() - sim_last < 300000; }
void sim_step_query(CPU *c)
{
    if (getenv("S2CTLDBG")) { static int n; uint32_t tb; memcpy(&tb, LIN(va_to_lin(0x13978c)), 4);
        if (n == 0) LOG("ctl table ptr %08x", tb);
        if (tb && n++ % 50 == 0) { const int32_t *r = LIN(tb);
            if (n == 1) for (int k = 0; k < 6; k++) LOG("ctl rec %d: %d %d %d %d %d %d %d", k, r[k*7], r[k*7+1], r[k*7+2], r[k*7+3], r[k*7+4], r[k*7+5], r[k*7+6]);
            LOG("ctl val: %d %d %d %d %d %d", r[42], r[43], r[44], r[45], r[46], r[47]); } }

    sim_charge();
    if (sim_frame_start) {
        uint64_t now = host_time_us();
        if (!sim_last || now - sim_last > 250000) { sim_last = now - (uint64_t)(SIM_DT * 1e6); sim_acc = 0; simstate_reset(); }
        { static double slow = -1; if (slow < 0) { const char *e = getenv("S2SIMSLOW"); slow = e ? atof(e) : 1; }
          sim_acc += (now - sim_last) / 1e6 / slow; } sim_last = now;
        if (sim_acc > 0.1) sim_acc = 0.1;            /* hitch: drop time rather than spiral */
        sim_frame_start = 0;
    }
    if (sim_acc >= sim_last_cost * 0.999) {
        /* exactly what 0x50c5a does with a raw frame time of SIM_DT: the
         * physics dt is a smoothed value that settles at 1.1 x the raw time */
        float raw = (float)SIM_DT, old; memcpy(&old, LIN(va_to_lin(0x153d88)), 4);
        if (!(old > 0.0f && old < 1.0f)) old = raw * 1.1f;
        float sm = (float)(((double)old * 9.0f + (double)raw * 1.1) / 10.0);
        if (old * 2.0f < sm) sm = old * 2.0f;
        if (raw >= 0.3f) raw = 0.3f;
        if (sm >= 0.2) sm = 0.2f;
        if (sm <= 0.02) sm = 0.02f;
        memcpy(LIN(va_to_lin(0x153d88)), &sm, 4);    /* smoothed dt (physics) */
        memcpy(LIN(va_to_lin(0x153d8c)), &raw, 4);   /* raw dt (clocks) */
        simstate_before_step();
        cardbg_log("S");
        rd_stepped = 1;
        sim_pending = 1;
        c->eax = 1;
    } else c->eax = 0;
}
void sim_leave(CPU *c) { (void)c; sim_charge(); sim_last = 0; sim_last_cost = SIM_DT; simstate_reset(); }
void sim_interp(CPU *c);
static void rd_before(void);
void sim_interp(CPU *c) { (void)c; sim_charge(); rd_before(); double a = sim_acc / sim_last_cost; if (a < 0) a = 0; if (a > 1) a = 1; simstate_apply_interp((float)a);
    static int on = -1, n; if (on < 0) on = getenv("S2RDBG") != 0;
    if (on && n < 3000) { n++; extern uint32_t rt_heap_base; float *cam = LIN(rt_heap_base + 0x800);
        char b[300]; int k = 0;
        for (int car = 0; car < 4; car++) { int32_t *r = LIN(va_to_lin(0x1396d8 + car * 0xcc0 + 0x4d8)); k += snprintf(b + k, sizeof b - k, " %d %d %d", r[0], r[1], r[2]); }
        LOG("rend a=%.3f cam %.2f %.2f %.2f |%s", a, cam[0], cam[1], cam[2], b); } }
/* Extra renders. The game's render (0x34a98 .. swap) also advances game state: a per-car point
 * (car + 0xc24), the camera, the demo clock... The original loop renders once per simulation
 * step; with the fixed step several renders can follow one step, which pushed that state ahead
 * (AI cars crashing, the demo ending ~4x early). So an "extra" render (no step since the previous
 * render) runs on a snapshot of the game data and its changes are rolled back afterwards; IRQs are
 * held meanwhile so no tick / key handled by the game is lost. S2NORESTORE=1: old behaviour.
 * S2RDIFF=1: log which game data the extra renders changed. */
#define RD_LO 0x130000u
#define RD_HI 0x1a0000u   /* data object; the game stack is above */
static uint8_t *rd_snap; static uint32_t *rd_cnt, rd_old[(RD_HI - RD_LO) / 4], rd_new[(RD_HI - RD_LO) / 4]; static int rd_taken, rd_stepped, rd_n;
static int rd_restore = -1, rd_diag = -1;
static void rd_before(void)
{
    extern void host_irq_hold(int);
    if (rd_restore < 0) { rd_restore = !getenv("S2NORESTORE"); rd_diag = getenv("S2RDIFF") != 0; LOG("sim: extra renders %s", rd_restore ? "rolled back" : "keep their changes"); }
    rd_taken = 0;
    if ((rd_restore || rd_diag) && !rd_stepped) {
        if (!rd_snap) { rd_snap = malloc(RD_HI - RD_LO); if (rd_diag) rd_cnt = calloc((RD_HI - RD_LO) / 4, 4); }
        if (rd_snap) { if (rd_restore) host_irq_hold(1); memcpy(rd_snap, LIN(va_to_lin(RD_LO)), RD_HI - RD_LO); rd_taken = 1; }
    }
    rd_stepped = 0;
}
static void rd_after(void)
{
    extern void host_irq_hold(int);
    if (!rd_taken) return;
    rd_taken = 0;
    if (rd_diag && rd_cnt) {
        const uint32_t *a = (const uint32_t *)rd_snap, *b = (const uint32_t *)LIN(va_to_lin(RD_LO));
        for (uint32_t i = 0; i < (RD_HI - RD_LO) / 4; i++) if (a[i] != b[i]) { rd_cnt[i]++; rd_old[i] = a[i]; rd_new[i] = b[i]; }
        if (++rd_n % 400 == 0) {
            LOG("rdiff: %d extra renders; most changed dwords:", rd_n);
            for (int k = 0; k < 70; k++) { uint32_t best = 0, bi = 0; for (uint32_t i = 0; i < (RD_HI - RD_LO) / 4; i++) if (rd_cnt[i] > best) { best = rd_cnt[i]; bi = i; }
                if (!best) break; LOG("rdiff:   %06x x%u  %08x -> %08x", RD_LO + bi * 4, best, rd_old[bi], rd_new[bi]); rd_cnt[bi] = 0; }
            memset(rd_cnt, 0, (RD_HI - RD_LO) / 4 * 4);
        }
    }
    if (rd_restore) { memcpy(LIN(va_to_lin(RD_LO)), rd_snap, RD_HI - RD_LO); host_irq_hold(0); }
}
void sim_render_done(CPU *c)
{
    (void)c;
    simstate_restore();
    rd_after();
    sim_frame_start = 1;
}

/* ------------------------------------------------------------------------
 * Sub-pixel vertices. The engine projects every vertex to whole pixels
 * (0x7c470 / 0x7c574: screen x,y packed as two int16 in one dword), a
 * leftover of its software renderer. Neighbouring polygons that meet at
 * T-junctions then leave cracks up to a pixel wide, which at 3x resolution
 * show as lines and dashes of whatever was drawn behind. After each store
 * of a projected vertex a stub also logs the packed result and the camera
 * space x,y,z it came from; glide.c recomputes the exact projection and
 * moves the vertices it receives (looked up by their packed integer
 * position) to their true sub-pixel place. Every polygon sharing a vertex
 * gets the same position, so shared edges stay watertight. */
#define SUBPIX_STUB (THUNK_BASE + 0x6000)
uint32_t subpix_ok;
void apply_subpix_patch(void)
{
    static const uint8_t orig[] = { 0x89, 0x17, 0x83, 0xc5, 0x06, 0x83, 0xc7, 0x06 };
    const uint32_t site[2] = { 0x7c559, 0x7c65d };
    for (int k = 0; k < 2; k++) if (memcmp(LIN(va_to_lin(site[k])), orig, sizeof orig)) { LOG("subpix: projection not recognised"); return; }
    if (!host_map(SUBPIX_BUF, SUBPIX_SIZE)) { LOG("subpix: no buffer"); return; }
    uint32_t *hdr = LIN(SUBPIX_BUF); hdr[0] = SUBPIX_BUF + 16;
    uint8_t *b = LIN(SUBPIX_STUB), *p = b;
    for (int k = 0; k < 2; k++) {
        uint32_t stub = SUBPIX_STUB + (uint32_t)(p - b), v;
        *p++ = 0x89; *p++ = 0x17; *p++ = 0x83; *p++ = 0xc5; *p++ = 0x06;      /* the replaced instructions */
        *p++ = 0xa1; v = SUBPIX_BUF; memcpy(p, &v, 4); p += 4;                 /* mov eax,[ptr] */
        *p++ = 0x3d; v = SUBPIX_BUF + SUBPIX_SIZE - 16; memcpy(p, &v, 4); p += 4; /* cmp eax,end */
        *p++ = 0x73; uint8_t *jskip = p++;                                    /* jae skip */
        *p++ = 0x89; *p++ = 0x10;                                             /* mov [eax],edx */
        *p++ = 0x8b; *p++ = 0x0e; *p++ = 0x89; *p++ = 0x48; *p++ = 0x04;      /* x */
        *p++ = 0x8b; *p++ = 0x4e; *p++ = 0x04; *p++ = 0x89; *p++ = 0x48; *p++ = 0x08; /* y */
        *p++ = 0x8b; *p++ = 0x4e; *p++ = 0x08; *p++ = 0x01; *p++ = 0xc9;      /* z*2 (+mode) */
        if (k) *p++ = 0x41;
        *p++ = 0x89; *p++ = 0x48; *p++ = 0x0c;
        *p++ = 0x83; *p++ = 0xc0; *p++ = 0x10;                                /* add eax,16 */
        *p++ = 0xa3; v = SUBPIX_BUF; memcpy(p, &v, 4); p += 4;                 /* mov [ptr],eax */
        *jskip = (uint8_t)(p - (jskip + 1));
        uint32_t back = va_to_lin(site[k] + 5);
        int32_t r = (int32_t)(back - (SUBPIX_STUB + (uint32_t)(p - b) + 5)); *p++ = 0xe9; memcpy(p, &r, 4); p += 4;
        uint8_t *s = LIN(va_to_lin(site[k]));
        r = (int32_t)(stub - (va_to_lin(site[k]) + 5)); s[0] = 0xe9; memcpy(s + 1, &r, 4);
        rc_patch_handled(va_to_lin(site[k]), 5);
    }
    subpix_ok = 1;
    LOG("subpix: projection patched");
}

/* ------------------------------------------------------------------------
 * Game controller. 0x3a0a0 turns a player's six control bindings
 * (CONFIG/CONTROLS.CFG: accelerate, brake, left, right, and the two gear
 * keys) into six values 0..0x3ff at table+0xa8; keys give 0 or 0x3ff, the
 * game's own analog joystick path gives anything in between. On its way
 * out a stub lets the host add the controller in analog form: right
 * trigger = accelerate, left trigger = brake, left stick = steering,
 * RB/B and LB/X = the gear keys. Player 2 of a split-screen race keeps
 * the keyboard. */
#define PAD_STUB (THUNK_BASE + 0x6200)
void apply_pad_patch(void)
{
    static const uint8_t orig[] = { 0x83, 0xc4, 0x1c, 0x5d, 0x5f };
    uint8_t *s = LIN(va_to_lin(0x3a276));
    if (memcmp(s, orig, sizeof orig)) { LOG("pad: control routine not recognised"); return; }
    uint8_t *b = LIN(PAD_STUB), *p = b;
    *p++ = 0xcd; *p++ = 0xfb;                          /* int FB */
    memcpy(p, orig, sizeof orig); p += sizeof orig;    /* add esp,1c; pop ebp; pop edi */
    int32_t r = (int32_t)(va_to_lin(0x3a27b) - (PAD_STUB + (uint32_t)(p - b) + 5)); *p++ = 0xe9; memcpy(p, &r, 4); p += 4;
    r = (int32_t)(PAD_STUB - (va_to_lin(0x3a276) + 5)); s[0] = 0xe9; memcpy(s + 1, &r, 4);
    rc_patch_handled(va_to_lin(0x3a276), 5); pad_ok = 1;
    LOG("pad: controller hook installed");
}
static int32_t pad_axis(float v, float dead, int curve)
{
    if (v <= dead) return 0;
    v = (v - dead) / (1.0f - dead); if (v > 1.0f) v = 1.0f;
    if (curve == 1) v = v * v; else if (curve == 2) v = v * v * v;
    return (int32_t)(v * 1023.0f + 0.5f);
}
static uint64_t pad_seen;   /* last run of the game's controls routine (3a0a0): it runs in races only */
int nr3_track_state(void);
int pad_in_race(void)   /* the controls routine also runs in the menus (their 3D background scene): with S2NR3 a race track must be loaded too */
{
    if (sim_in_race()) return 1;
    if (!pad_seen || host_time_us() - pad_seen >= 300000) return 0;
    /* the race loop 0x34768 in C says it exactly: the menus' 3D background also runs the controls routine */
    { extern int s2_race_loop; if (s2_race_loop >= 0) {
        if (!s2_race_loop) return 0;
        /* the player's car (car 0, 0x1396d8) no longer under player control (flags +0x4c bit 0): finished, the AI drives
         * while the results and the REPLAY / CONTINUE menu show over the race; also the attract demo */
        uint8_t f; memcpy(&f, LIN(va_to_lin(0x1396d8 + 0x4c)), 1);
        return !(f & 1); } }
    /* race loop not in C (public build: generated code only): a track loaded (when S2NR3 knows it) and car 0 under the
     * player's control (flags +0x4c bit 0 clear). In the menus' 3D background and the attract demo the AI drives car 0. */
    if (nr3_track_state() == 0) return 0;
    { uint8_t f; memcpy(&f, LIN(va_to_lin(0x1396d8 + 0x4c)), 1); return !(f & 1); }
}
void pad_controls(CPU *c)
{
    PadState ps; host_pad_state(&ps);
    pad_seen = host_time_us();
    if (!ps.ok || !pad_in_race() || portmenu_open) return;
    uint32_t table; memcpy(&table, LIN(c->esp + 0x10), 4);
    uint32_t p2, flags; memcpy(&p2, LIN(va_to_lin(0x13a44c)), 4); memcpy(&flags, LIN(va_to_lin(0x151748)), 4);
    if ((flags & 0x40) && table == p2) return;
    int32_t *v = LIN(table + 0xa8), add[6];
    float dz = port_cfg.deadzone / 100.0f;
    add[0] = pad_axis(ps.rt, 0.04f, 0);
    add[1] = pad_axis(ps.lt, 0.04f, 0);
    add[2] = pad_axis(-ps.lx, dz, port_cfg.curve);
    add[3] = pad_axis(ps.lx, dz, port_cfg.curve);
    int g1 = (ps.buttons & 0x2200) ? 0x3ff : 0, g2 = (ps.buttons & 0x4100) ? 0x3ff : 0;   /* RB/B, LB/X */
    add[4] = port_cfg.gearswap ? g2 : g1; add[5] = port_cfg.gearswap ? g1 : g2;
    for (int k = 0; k < 6; k++) if (add[k] > v[k]) v[k] = add[k];
}

/* ------------------------------------------------------------------------
 * View distance. Each track sets its far plane through 0x849d4 (eax = far z,
 * negative; about -43800 on most tracks), which stores it with everything
 * derived from it: the far clip, the object cull radius, the search box
 * corners. That routine is replaced by the host (int FC) so the value can be
 * scaled, also later from the options menu. The renderer sorts objects with
 * a 16-bit key of distance / 4, so the far plane is capped at -120000. */
float view_scale_now = 1.0f;
static int fulltrack = -1;            /* env S2FULLTRACK, see pvs_count */
static int visext = -1;               /* env S2VISEXT, see visext_build */
static int32_t base_far;
static void write32(uint32_t va, int32_t v) { memcpy(LIN(va_to_lin(va)), &v, 4); }
int32_t far_now = -60000;               /* NR4 (nrcam.c): far plane in force (negative) */
static void apply_far(int32_t f)
{
    static const uint32_t imm[] = { 0x7cb97, 0x7cba5, 0x7cbb3, 0x7cbc1, 0x7cc08, 0x7cc16, 0x7cc24, 0xd1190 };
    far_now = f;
    for (size_t i = 0; i < sizeof imm / sizeof *imm; i++) write32(imm[i], f);
    write32(0x7ce95, f); write32(0x7ce86, f);
    int32_t z = f - 0x1000;
    write32(0x7bac4, z); write32(0x7bad0, z);
    /* the original routine never writes the box width (57433): widen it only for a longer view
     * distance, or tracks with a far plane past -52000 (-60000) get another box than in DOS */
    int32_t x = (view_scale_now > 1.01f || fulltrack > 0 || visext > 0) && -z > 56096 ? (int32_t)((int64_t)-z * 57433 / 56096) : 57433;   /* keep the 90 degree box */
    write32(0x7babc, -x); write32(0x7bac8, x);
    int64_t d = (int64_t)(f - 0x2000); uint32_t th = (uint32_t)((uint64_t)(d * d) >> 3);
    static const uint32_t cmp[] = { 0x7c110, 0x7c174, 0x7c1fa, 0x7c25e, 0x83a53 };
    for (size_t i = 0; i < sizeof cmp / sizeof *cmp; i++) write32(cmp[i], (int32_t)th);
    write32(0xd1194, -f); write32(0x7b900, f - 0x80); write32(0x7b8fc, -0x80);
}
/* ------------------------------------------------------------------------
 * Full track (env S2FULLTRACK=1, reversible: without it nothing changes).
 * The object search 7bd14 / 7bf5c picks the world grid cell (8192 units) under
 * the camera ([0x133710] row table) and, when that cell has a precomputed
 * visibility list (count at +36, list at +16), only walks the cells on it:
 * that is why a longer far plane alone did not show more scenery. pvs_count
 * (int FD at 7bd49, patch_funcs.h) gives that count to the game; 0 makes it
 * walk every cell in the search box. The far plane goes to its maximum
 * (-120000: the renderer sorts by a 16-bit key of distance / 4). */
static int fulltrack_on(void) { if (fulltrack < 0) { const char *e = getenv("S2FULLTRACK"); fulltrack = e && atoi(e) != 0; if (fulltrack) LOG("full track: on (PVS off, far plane max)"); } return fulltrack; }
/* far plane in full-track mode: the object distance test keeps (d - 0x2000)^2 >> 3 in 32 bits
 * (overflow past ~177000) and the sort key sqrt(d^2 >> 3) >> 2 in 16 bits (~370000), but -170000 crashed the game
 * (2026-12-05, guest access at a garbage address): -120000 by
 * default, env S2FARMAX to tune */
static int32_t far_max(void) { const char *e = getenv("S2FARMAX"); int32_t v = e ? -abs(atoi(e)) : -120000; if (v < -176000) v = -176000; if (v > -43000) v = -43000; return v; }
/* Visibility list extension (env S2VISEXT=N, N = 1..6 cells; reversible: without it nothing changes).
 * Instead of drawing every cell (full track: holes and floating objects, the tracks are stage sets),
 * the camera cell's designer list is merged with the lists of the cells within N cells around it:
 * what the track shows from nearby places is drawn from here too. The merged list (keys
 * z << 16 | x, ascending and unique, as 7bf5c walks it) and a fake cell entry (+16 list, +36 count)
 * live in a host buffer (VISEXT_BUF); edx is pointed at that entry (7bd50 reads [edx+16] next, edx is
 * reloaded after). Recomputed only when the camera cell changes. Far plane -120000 (safe maximum). */
static int visext_n(void) { if (visext < 0) { const char *e = getenv("S2VISEXT"); visext = e ? atoi(e) : 0; if (visext < 0) visext = 0; if (visext > 6) visext = 6;
                            if (visext && !host_map(VISEXT_BUF, VISEXT_SIZE)) { LOG("visibility extension: no buffer"); visext = 0; }
                            if (visext) LOG("visibility extension: on, %d cells around the camera cell (S2VISEXT)", visext); } return visext; }
static uint32_t rd32g(uint32_t lin) { uint32_t v; memcpy(&v, LIN(lin), 4); return v; }
static int visext_build(CPU *c, uint32_t own_n)
{
    static uint32_t last_key = 0xffffffffu, last_tab, last_n; static int nbuild, max_n;
    uint32_t cam = rd32g(va_to_lin(0x8383c)), tab = rd32g(va_to_lin(0x133710));
    int32_t x = (int32_t)rd32g(cam + 12), z = (int32_t)rd32g(cam + 20);
    int cx = (x + 0x100000) >> 13, cz = (z + 0x100000) >> 13;
    if (cx < 0 || cx > 255 || cz < 0 || cz > 255 || tab == 0xffffffffu) return 0;
    uint32_t key = (uint32_t)cz << 8 | (uint32_t)cx;
    if (key != last_key || tab != last_tab) {
        static uint8_t bits[65536 / 8]; memset(bits, 0, sizeof bits);
        int N = visext, lists = 0;
        for (int dz = -N; dz <= N; dz++) for (int dx = -N; dx <= N; dx++) {
            int zz = cz + dz, xx = cx + dx;
            if (zz < 0 || zz > 255 || xx < 0 || xx > 255) continue;
            uint32_t row = rd32g(tab + 4u * (uint32_t)zz); if (row == 0xffffffffu) continue;
            uint32_t ent = rd32g(row + 4u * (uint32_t)xx); if (ent == 0xffffffffu) continue;
            int32_t cnt = (int32_t)rd32g(ent + 36); uint32_t lst = rd32g(ent + 16);
            if (cnt <= 0 || cnt > 65536) continue;
            lists++;
            for (int32_t i = 0; i < cnt; i++) { uint32_t k = rd32g(lst + 4u * (uint32_t)i); uint32_t kz = k >> 16, kx = k & 0xffff;
                if (kz < 256 && kx < 256) bits[(kz << 8 | kx) >> 3] |= (uint8_t)(1u << (kx & 7)); }
        }
        uint32_t *out = (uint32_t *)LIN(VISEXT_BUF + 64), n = 0, room = (VISEXT_SIZE - 64) / 4;
        for (uint32_t k = 0; k < 65536 && n < room; k++) if (bits[k >> 3] & (1u << (k & 7))) out[n++] = (k >> 8) << 16 | (k & 255);
        uint32_t *ent = (uint32_t *)LIN(VISEXT_BUF); memset(ent, 0, 64);
        ent[16 / 4] = VISEXT_BUF + 64; ent[36 / 4] = n;
        last_key = key; last_tab = tab; last_n = n;
        if ((int)n > max_n) max_n = (int)n;
        if (++nbuild % 200 == 1) LOG("visibility extension: cell %d,%d: %d lists merged, %u cells (own list %u), max %d", cx, cz, lists, n, own_n, max_n);
    }
    if (!last_n) return 0;
    c->edx = VISEXT_BUF; c->eax = last_n;
    return 1;
}
void pvs_count(CPU *c)                /* int FD at 0x7bd49, replaces mov eax,[edx+36] */
{
    int32_t n; memcpy(&n, LIN(c->edx + 36), 4);
    c->eax = fulltrack_on() ? 0 : (uint32_t)n;
    if (!fulltrack && n > 0 && visext_n() > 0) visext_build(c, (uint32_t)n);
    if (fulltrack) {   /* object list peak (list at 0x597c0, 8 bytes per object; the next buffer is at 0x5fbc0: 3200) */
        static int frames, peak; int32_t k; memcpy(&k, LIN(va_to_lin(0x7b298)), 4);
        if (k > peak) peak = k;
        if (++frames % 500 == 0) { LOG("full track: objects found per view, peak %d (list room ~3200)", peak); peak = 0; }
    }
}
void set_far_plane(CPU *c)            /* int FC from 0x849d4 */
{
    base_far = (int32_t)c->eax;
    int64_t f = (int64_t)(base_far * (double)view_scale_now); if (fulltrack_on()) f = far_max(); else if (visext_n() > 0 || f < -120000) f = -120000;
    apply_far((int32_t)f);
    LOG("far plane %d (x%.2f -> %d)", base_far, view_scale_now, (int)f);
}
void set_view_distance(float k)
{
    view_scale_now = k;
    if (!is_s2_3dfx || !base_far) return;
    int64_t f = (int64_t)(base_far * (double)k); if (fulltrack_on()) f = far_max(); else if (visext_n() > 0 || f < -120000) f = -120000;
    apply_far((int32_t)f);
    LOG("view distance x%.2f: far plane %d", k, (int)f);
}

/* ------------------------------------------------------------------------
 * Host hooks for the recompiled code (step 7c, rc_hook in rc_runtime.c): the
 * generated C reproduces the subpix / controller stubs by calling these. */
void subpix_log(uint32_t packed, uint32_t vtx, int mode)
{
    if (!subpix_ok) return;
    uint32_t *hdr = LIN(SUBPIX_BUF), e = hdr[0];
    if (e >= SUBPIX_BUF + SUBPIX_SIZE - 16) return;
    uint32_t *o = LIN(e), *v = LIN(vtx);
    o[0] = packed; o[1] = v[0]; o[2] = v[1]; o[3] = v[2] * 2 + mode;
    hdr[0] = e + 16;
}
void pad_hook(uint32_t esp)
{
    if (!pad_ok) return;
    CPU c; memset(&c, 0, sizeof c); c.esp = esp;
    pad_controls(&c);
}

/* Frame pacing test: game ticks (100 Hz) per frame at the frame wait 519ba, 2..7 (50 .. 14.3 fps).
 * env S2TICKS=N at start, F7 (slower) / F8 (faster) in game. The 32-bit build runs the patched
 * byte itself (imm8 at 519bc), the 64-bit C code reads rc_frame_ticks (tools/s2rc.c). */
void frame_ticks_set(int n)
{
    extern volatile uint32_t rc_frame_ticks;
    if (n < (getenv("S2FREEDT") ? 1 : 2)) n = getenv("S2FREEDT") ? 1 : 2; if (n > 7) n = 7;   /* 1 tick (100 Hz) only with the retromod free step (no 0.02 s floor) */
    rc_frame_ticks = (uint32_t)n;
    { extern volatile uint32_t rc_dt_cap; if (rc_dt_cap && rc_dt_cap < (uint32_t)n) rc_dt_cap = (uint32_t)n; }
    uint32_t lin = va_to_lin(0x519bc);
    if (is_s2_3dfx && lin && ((uint8_t *)LIN(lin))[-2] == 0x83) ((uint8_t *)LIN(lin))[0] = (uint8_t)n;
    LOG("frame pacing: %d ticks per frame = %.1f fps", n, 100.0 / n);
}
