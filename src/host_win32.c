/* Windows host (32-bit process, runs under WoW64 on Windows 11).
 * The game code executes natively on the main thread. Privileged
 * instructions raise exceptions that a vectored exception handler emulates.
 * A timer thread injects the PIT/keyboard interrupts by briefly suspending
 * the game thread. Glide calls enter C directly through small thunks that
 * switch to a host stack (no exception round-trip). */
#include "runtime.h"
#include "portmenu.h"
#include "glide.h"
#include "render.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

int _fltused = 0x9875;

extern FarPtr32 pm_vec[256];
int seg_emulate(CPU *c);
int lowmem_begin(CPU *c);
void lowmem_finish(CPU *c);
void apply_patches(const char *exe_name);
int cdrom_open(const char *cue);
int kbd_pending(void);

static FILE *logf;
static HANDLE game_thread;
/* freeze watchdog, part 2 (2026-12-20): where the game thread is: its instruction pointer and the return addresses
 * found on its stack, as offsets in this exe (look them up in a link map: lld-link /map) */
WINIMP BOOL WINAPI ReadProcessMemory(HANDLE, const void *, void *, size_t, size_t *);
WINIMP HANDLE WINAPI CreateFileMappingA(HANDLE, void *, DWORD, DWORD, DWORD, const char *);
WINIMP BOOL WINAPI MoveFileExA(const char *, const char *, DWORD);
WINIMP void *WINAPI MapViewOfFileEx(HANDLE, DWORD, DWORD, DWORD, size_t, void *);
static void hang_ctx_dump(void)
{
    static int n; if (n++ >= 3 || !game_thread) return;
    uintptr_t lo = (uintptr_t)GetModuleHandleA(NULL), nt = lo + *(uint32_t *)(lo + 0x3c);   /* PE: e_lfanew, SizeOfImage */
    uintptr_t hi = lo + *(uint32_t *)(nt + 0x50);
    if (SuspendThread(game_thread) == (DWORD)-1) return;
    _Alignas(16) CONTEXT x; memset(&x, 0, sizeof x);
#ifdef _WIN64
    x.ContextFlags = 0x100003;   /* CONTEXT_AMD64 | CONTROL | INTEGER */
#else
    x.ContextFlags = CONTEXT_FULL;
#endif
    if (GetThreadContext(game_thread, &x)) {
#ifdef _WIN64
        uintptr_t ip = x.Rip, sp = x.Rsp;
#else
        uintptr_t ip = x.Eip, sp = x.Esp;
#endif
        char b[900]; int o = 0;
        for (int i = 0; i < 1024 && o < 860; i++) { uintptr_t v; if (!ReadProcessMemory(GetCurrentProcess(), (void *)(sp + i * sizeof v), &v, sizeof v, NULL)) break;
            if (v > lo + 0x1000 && v < hi) o += snprintf(b + o, sizeof b - (size_t)o, " %llx", (unsigned long long)(v - lo)); }
        LOG("watchdog: game thread at exe+%llx, stack return candidates:%s", (unsigned long long)(ip - lo), b);
    }
    ResumeThread(game_thread);
}
static CRITICAL_SECTION irq_lock;
static volatile LONG in_veh, in_host;
static volatile int in_irq, vif = 1, step_state;
typedef struct { uint32_t eip, eflags, esp; int vec, vif, async; uint32_t t0; } IrqFrame;
static IrqFrame zombie; static int zombie_valid; static volatile uint32_t watchdog_fires;
static IrqFrame irqstk[4]; static volatile int irq_depth;
static volatile int irq_pending;          /* bit0 = timer, bit1 = keyboard */
static volatile int irq0_backlog;         /* timer ticks not yet delivered (catch-up) */
static uint32_t irq_saved_eip, irq_saved_eflags, irq_saved_esp;
static uint32_t step_target;
static volatile uint32_t irq_delivered[2], inject_skips[6], veh_count, lost_injections, prev_veh_total;
static volatile uint32_t irq0_dropped, irq0_ticks;   /* timer ticks thrown away (backlog full) / made by the timer thread */
static volatile uint32_t irq0_made_ms[8]; static volatile uint32_t irq0_made_n, irq0_got_n; uint32_t irq0_lat[8];   /* tick latency histogram: 0-1,1-2,2-4,4-8,8-16,16-32,32+ ms */
uint32_t host_irq0_stats(uint32_t *dropped, uint32_t *ticks) { *dropped = irq0_dropped; *ticks = irq0_ticks; return irq_delivered[0]; }
static char root_dir[MAX_PATH];

/* ------------------------------------------------------------ services */
void host_log(const char *fmt, ...)
{
    if (!logf) return;
    va_list ap; va_start(ap, fmt); vfprintf(logf, fmt, ap); va_end(ap);
    fputc('\n', logf); fflush(logf);
}
void *host_map(uint32_t lin, uint32_t size)
{
    uint32_t a = lin & ~0xffffu, e = (lin + size + 0xffff) & ~0xffffu;
    void *p = VirtualAlloc(LIN(a), e - a, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (p != (void *)LIN(a)) {
        LOG("host_map: cannot map %08x-%08x (got %p, err %lu)", a, e, p, GetLastError());
        if (p) VirtualFree(p, 0, MEM_RELEASE);
        return NULL;
    }
    return LIN(lin);
}
static LARGE_INTEGER qpf, qp0;
uint64_t host_time_us(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (uint64_t)((t.QuadPart - qp0.QuadPart) * 1000000 / qpf.QuadPart); }
void host_sleep_ms(int ms) { Sleep(ms); }
uint32_t host_ticks_ms(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (uint32_t)((t.QuadPart - qp0.QuadPart) * 1000 / qpf.QuadPart); }

void glide_stats(void);
void host_exit(int code)
{
    LOG("exit %d", code);
    glide_stats();
    { void rc_report(void); rc_report(); }
    { void nx_report(void); nx_report(); }
    if (logf) fclose(logf);
    TerminateProcess(GetCurrentProcess(), code);   /* no DLL detach: GL drivers can deadlock there */
    ExitProcess(code);
}
static void fatal(const char *msg)
{
    LOG("FATAL: %s", msg);
    char b[600]; snprintf(b, sizeof b, "%s\n\nDetails in s2.log", msg);
    MessageBoxA(NULL, b, "Screamer 2", MB_ICONERROR);
    host_exit(99);
}

/* ------------------------------------------------------------ window / GL */
static HWND hwnd; static HDC hdc; static HGLRC glrc;
static int fullscreen, start_fullscreen; static RECT win_rect;
int host_renderer;      /* 0 OpenGL, 1 Direct3D 12 (S2N.ini renderer=d3d12, or env S2D3D12=1) */
static void push_key(WPARAM vk, LPARAM lp, int up)
{
    uint8_t sc = (lp >> 16) & 0xff; int ext = (lp >> 24) & 1;
    if (!sc) return;
    if (ext) kbd_push_scancode(0xe0);
    kbd_push_scancode(sc | (up ? 0x80 : 0));
    irq_pending |= 2;
    (void)vk;
}
static void toggle_fullscreen(void);
int host_fullscreen(int t) { if (t >= 0) toggle_fullscreen(); return fullscreen; }
static void toggle_fullscreen(void)
{
    fullscreen = !fullscreen;
    if (fullscreen) {
        GetClientRect(hwnd, &win_rect);
        SetWindowLongA(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, NULL, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED | SWP_NOZORDER);
        ShowCursor(FALSE);
    } else {
        RECT r = { 0, 0, win_rect.right, win_rect.bottom };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowLongA(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(hwnd, NULL, 80, 60, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_NOZORDER);
        ShowCursor(TRUE);
    }
}
static int host_shift, host_ctrl;   /* Shift held (SK4 sun keys), Ctrl held (per-track settings) */
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CLOSE: case WM_DESTROY: host_exit(0); return 0;
    case WM_SYSKEYDOWN:
        if (w == 0x0d && (l & (1 << 29))) { toggle_fullscreen(); return 0; }   /* Alt+Enter */
        if (w == 0x79 && host_ctrl && !portmenu_open) {   /* Ctrl + F10 (F10 comes as a system key): native world texture edges CLAMP / WRAP (A/B) */
            extern int nr3_clamp; void port_toast(const char *); nr3_clamp = nr3_clamp > 0 ? 0 : 1;
            port_toast(nr3_clamp ? "Textures : bords nets (CLAMP)" : "Textures : comme le jeu (WRAP)"); LOG("Ctrl+F10: native world texture clamp %d", nr3_clamp); return 0;
        }
        push_key(w, l, 0); return 0;
    case WM_KEYDOWN: { static int nk; if (nk < 80 && (w >= 0x70 || nk < 30)) { nk++; LOG("key: down vk %02x (F12 = 7b)", (unsigned)w); } }   /* test: F12 not reaching the game (user 2026-12-09) */
        if (w == 0x10) host_shift = 1; if (w == 0x11) host_ctrl = 1;
        if (host_ctrl && !portmenu_open && w == 0x79) {   /* Ctrl + F10: native world texture edges CLAMP (no lines) / WRAP as the game (A/B) */
            extern int nr3_clamp; void port_toast(const char *); nr3_clamp = nr3_clamp > 0 ? 0 : 1;
            port_toast(nr3_clamp ? "Textures : bords nets (CLAMP)" : "Textures : comme le jeu (WRAP)"); LOG("Ctrl+F10: native world texture clamp %d", nr3_clamp); return 0;
        }
        if (host_ctrl && !portmenu_open && w == 0x78) {   /* Ctrl + F9: retromod physics mode (phys_c retromod_cycle) */
            const char *retromod_cycle(void); void port_toast(const char *); port_toast(retromod_cycle()); return 0;
        }
        if (host_ctrl && !portmenu_open) {   /* Ctrl + Home / End, Page Up / Page Down, Insert / Delete, F7 / F8, Backspace: per-track settings (nrcam.c track_tune_key) */
            int k = w == 0x24 ? 0 : w == 0x23 ? 1 : w == 0x22 ? 2 : w == 0x21 ? 3 : w == 0x2d ? 4 : w == 0x2e ? 5 : w == 0x76 ? 6 : w == 0x77 ? 7 : w == 0x08 ? 8 : -1;
            if (k >= 0) { void track_tune_key(int); track_tune_key(k); return 0; }
        }
        if (w == 0x2d && host_shift && !portmenu_open) { void gi_toggle_key(void); gi_toggle_key(); return 0; }   /* Shift + Insert: SK5 sky occlusion / bounce light on / off (A/B) */
        if (w == 0x2d || portmenu_open) {           /* Insert: port options (F1-F4 are the game's cameras); while open the game gets no keys */
            int a = w == 0x2d ? PM_TOGGLE : w == 0x26 ? PM_UP : w == 0x28 ? PM_DOWN : w == 0x25 ? PM_LEFT : w == 0x27 ? PM_RIGHT :
                    w == 0x0d || w == 0x20 ? PM_OK : w == 0x1b ? PM_BACK : 0;
            if (a) portmenu_action(a);
            if (w == 0x2d || portmenu_open) return 0;
        }
        if (w == 0x76 || w == 0x77) { extern volatile uint32_t rc_frame_ticks; void frame_ticks_set(int); frame_ticks_set((int)rc_frame_ticks + (w == 0x76 ? 1 : -1)); return 0; }   /* F7 slower, F8 faster (frame pacing test) */
        if (w == 0x7b) { extern volatile int shot_request; shot_request = 1; LOG("F12: screenshot"); return 0; }   /* F12 */
        if (w == 0x2e && host_shift) { void sun_noshadow_key(void); sun_noshadow_key(); return 0; }   /* Shift + Delete: sun shadows off / on for this track */
        if ((w == 0x24 || w == 0x23 || w == 0x21 || w == 0x22) && host_shift) { void sun_tune_key(int); sun_tune_key(w == 0x24 ? 0 : w == 0x23 ? 1 : w == 0x21 ? 2 : 3); return 0; }   /* Shift + Home / End / Page Up / Page Down: sun azimuth - / +, elevation + / - (SK4, nrcam.c) */
        if (w == 0x24 || w == 0x23 || w == 0x21 || w == 0x22 || w == 0x2e || w == 0x74 || w == 0x75) { void nr_key(int); nr_key(w == 0x24 ? 4 : w == 0x23 ? 7 : w == 0x2e ? 8 : w == 0x21 ? 9 : w == 0x22 ? 10 : w == 0x74 ? 5 : 6); return 0; }   /* Home native cars on / off, End car glass mode, Delete sky dome on / off, Page Up / Page Down sky horizon up / down, F5 native world on / off, F6 draw-distance preset (nrcam.c) */
        if (w == 0x78 || w == 0x79 || w == 0x7a) { extern volatile int gl_toggle_req; gl_toggle_req = w == 0x78 ? 1 : w == 0x79 ? 2 : 3; return 0; }   /* F9 / F10 / F11 */
        push_key(w, l, 0); return 0;
    case WM_KEYUP: case WM_SYSKEYUP: if (w == 0x10) host_shift = 0; if (w == 0x11) host_ctrl = 0; if (w == 0x74 || w == 0x75 || w == 0x76 || w == 0x77 || w == 0x7b || w == 0x78 || w == 0x79 || w == 0x7a || w == 0x2d || w == 0x24 || w == 0x23 || w == 0x21 || w == 0x22 || w == 0x2e) return 0; push_key(w, l, 1); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
void host_pump(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
}
/* window only (Direct3D 12 backend); host_video_open adds an OpenGL context */
void *host_window_open(int w, int h)
{
    if (hwnd) return hwnd;
    WNDCLASSA wc = {0};
    wc.style = CS_OWNDC; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW); wc.lpszClassName = "Screamer2Native";
    RegisterClassA(&wc);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int scale = (sh * 85 / 100) / h; if (scale < 1) scale = 1;
    RECT r = { 0, 0, w * scale, h * scale };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowExA(0, wc.lpszClassName, "Screamer 2 (natif)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) fatal("CreateWindow failed");
    ShowWindow(hwnd, SW_SHOW);
    if (start_fullscreen) toggle_fullscreen();
    host_pump();
    return hwnd;
}
int host_video_open(int w, int h)
{
    if (hdc) return 0;
    host_window_open(w, h);
    hdc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd = {0};
    pfd.nSize = sizeof pfd; pfd.nVersion = 1; pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.cColorBits = 32; pfd.cDepthBits = 24; pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(hdc, &pfd);
    if (!pf || !SetPixelFormat(hdc, pf, &pfd)) fatal("No OpenGL pixel format");
    glrc = wglCreateContext(hdc);
    if (!glrc || !wglMakeCurrent(hdc, glrc)) fatal("Cannot create an OpenGL context");
    typedef BOOL (WINAPI *SWAPINT)(int);
    SWAPINT si = (SWAPINT)wglGetProcAddress("wglSwapIntervalEXT");
    if (si) si(1);
    return 0;
}
void host_video_size(int *w, int *h) { RECT r; GetClientRect(hwnd, &r); *w = r.right; *h = r.bottom; }
void *host_gl_proc(const char *name)
{
    void *p = wglGetProcAddress(name);
    if (!p || p == (void *)1 || p == (void *)2 || p == (void *)3 || p == (void *)-1) {
        HMODULE m = GetModuleHandleA("opengl32.dll");
        p = m ? GetProcAddress(m, name) : NULL;
    }
    return p;
}
void host_present(void) { SwapBuffers(hdc); host_pump(); }

/* ------------------------------------------------------------ context */
#ifndef _WIN64   /* 32-bit host: game code runs natively, its context comes from Windows */
static void ctx_load(CPU *c, const CONTEXT *x)
{
    c->eax = x->Eax; c->ebx = x->Ebx; c->ecx = x->Ecx; c->edx = x->Edx; c->esi = x->Esi; c->edi = x->Edi;
    c->ebp = x->Ebp; c->esp = x->Esp; c->eip = x->Eip; c->eflags = x->EFlags;
    c->cs = x->SegCs; c->ds = x->SegDs; c->es = x->SegEs; c->fs = x->SegFs; c->gs = x->SegGs; c->ss = x->SegSs;
}
static void ctx_store(const CPU *c, CONTEXT *x)
{
    x->Eax = c->eax; x->Ebx = c->ebx; x->Ecx = c->ecx; x->Edx = c->edx; x->Esi = c->esi; x->Edi = c->edi;
    x->Ebp = c->ebp; x->Esp = c->esp; x->Eip = c->eip;
    x->EFlags = (x->EFlags & ~0x8d5u) | (c->eflags & 0x8d5u);
    if (c->es == SEL_FLAT_DS || c->es == SEL_FLAT_CS) x->SegEs = c->es;
}
#endif
static int game_eip(uint32_t eip)
{
    return (eip >= rt.img.lo && eip < rt.img.hi) || (eip >= THUNK_BASE && eip < THUNK_BASE + THUNK_SIZE) ||
           (eip >= rt_heap_base && eip < rt_heap_base + HEAP_SIZE) || (eip >= rt.dos_lo && eip < rt.dos_hi);
}
static void push32(CPU *c, uint32_t v) { c->esp -= 4; memcpy(LIN(c->esp), &v, 4); }
static int irq_active(int vec) { for (int i = 0; i < irq_depth; i++) if (irqstk[i].vec == vec) return 1; return 0; }
static volatile int irq_hold;   /* patches.c: no IRQ during an extra render (its game-data changes are rolled back) */
void host_irq_hold(int on) { irq_hold = on; }
static int deliver_irq(CPU *c)
{
    if (!vif || irq_depth >= 4 || irq_hold) return 0;
    int vec = 0;
    if ((irq_pending & 1) && !irq_active(8)) vec = 8;
    else if ((irq_pending & 2) && !irq_active(9)) vec = 9;
    if (!vec) return 0;
    if (vec == 8) { if (__sync_sub_and_fetch(&irq0_backlog, 1) <= 0) { irq0_backlog = 0; __sync_fetch_and_and(&irq_pending, ~1); } }
    else __sync_fetch_and_and(&irq_pending, ~2);
    if (!pm_vec[vec].off) return 0;
    IrqFrame *f = &irqstk[irq_depth];
    f->eip = c->eip; f->eflags = c->eflags; f->esp = c->esp; f->vec = vec; f->vif = vif; f->async = 0; f->t0 = host_ticks_ms();
    push32(c, c->eflags); push32(c, SEL_FLAT_CS); push32(c, THUNK_BASE + 0x10);
    c->eip = pm_vec[vec].off;
    irq_depth++; in_irq = vec; vif = 0;   /* like the CPU: handlers start with interrupts disabled */
    irq_delivered[vec == 9]++;
    if (vec == 8) { if (irq0_got_n < irq0_made_n) { uint32_t l = host_ticks_ms() - irq0_made_ms[irq0_got_n++ & 7]; irq0_lat[l < 1 ? 0 : l < 2 ? 1 : l < 4 ? 2 : l < 8 ? 3 : l < 16 ? 4 : l < 32 ? 5 : 6]++; if (irq0_made_n - irq0_got_n > 8) irq0_got_n = irq0_made_n; } }
    if (vec == 8) { void sound_service(void); sound_service(); }
    if (irq_delivered[0] + irq_delivered[1] < 40) LOG("irq%d deliver depth=%d from eip=%08x esp=%08x -> %08x", vec, irq_depth, f->eip, f->esp, c->eip);
    return 1;
}
/* recompiled code (rc_runtime.c, live mode) runs outside game code, where the
 * timer thread does not inject: it delivers pending IRQs itself at loop back
 * edges and when returning to game code. Builds the IRQ frame at *esp so that
 * the handler returns to *eip; returns 1 with *eip = handler, *esp = new esp. */
volatile int *host_irq_pending_ptr(void) { return &irq_pending; }
int host_rc_irq(uint32_t *eip, uint32_t *esp, uint32_t eflags)
{
    if (!irq_pending || in_veh) return 0;
    CPU c; memset(&c, 0, sizeof c); c.eip = *eip; c.esp = *esp; c.eflags = eflags;
    if (!deliver_irq(&c)) return 0;
    *eip = c.eip; *esp = c.esp;
    return 1;
}
/* `int N`, port I/O and cli / sti executed by recompiled code (step 7d): the same effects as the VEH
 * emulation of the original instruction, without the exception. host_rc_int returns the address of
 * the game's protected-mode handler to chain to (the caller builds the iret frame), or 0. */
static uint32_t pump_counter;
static void irq_return(CPU *c);
uint32_t host_rc_int(CPU *c, int vec)
{
    uint32_t chain = 0;
    if (vec == 0x21 && (++pump_counter & 1023) == 0) host_pump();
    if (rt_interrupt(c, vec) < 0) {
        if (pm_vec[vec].off) chain = pm_vec[vec].off;
        else LOG("int %02x unhandled AX=%04x", vec, AX(c));
    }
    if (kbd_pending() && !irq_active(9)) irq_pending |= 2;
    return chain;
}
void host_rc_port_done(void) { if (kbd_pending() && !irq_active(9)) irq_pending |= 2; }
void host_rc_vif(int on) { vif = on; }
int host_vif_get(void) { return vif; }
void host_vif_set(int on) { vif = on; }
void host_rc_irq_return(void) { CPU c; memset(&c, 0, sizeof c); irq_return(&c); }
static void irq_return(CPU *c)
{
    if (!irq_depth) {
        if (zombie_valid) {   /* late return of a frame the watchdog had given up on */
            c->eip = zombie.eip; c->eflags = zombie.eflags; c->esp = zombie.esp; zombie_valid = 0; vif = 1;
            LOG("irq: late return of abandoned irq%d frame", zombie.vec);
        } else LOG("irq return without frame");
        return;
    }
    IrqFrame *f = &irqstk[--irq_depth];
    { static int n; if (n++ < 40) LOG("irq%d return depth=%d at esp=%08x -> eip=%08x esp=%08x", f->vec, irq_depth, c->esp, f->eip, f->esp); }
    if (f->vec == 9 && kbd_pending()) irq_pending |= 2;
    c->eip = f->eip; c->eflags = f->eflags; c->esp = f->esp;
    in_irq = irq_depth ? irqstk[irq_depth - 1].vec : 0;
    vif = f->vif;
}

static void fatal_ctx(CPU *c, const char *why)
{
    uint8_t *ip = LIN(c->eip); char b[300];
    LOG("FATAL %s at eip=%08x bytes %02x %02x %02x %02x %02x %02x", why, c->eip, ip[0], ip[1], ip[2], ip[3], ip[4], ip[5]);
    LOG("  eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x",
        c->eax, c->ebx, c->ecx, c->edx, c->esi, c->edi, c->ebp, c->esp);
    LOG("  cs=%04x ds=%04x es=%04x fs=%04x gs=%04x ss=%04x", c->cs, c->ds, c->es, c->fs, c->gs, c->ss);
    for (int i = 0; i < 8; i++) { uint32_t v[4]; memcpy(v, LIN(c->esp + i * 16), 16); LOG("  [esp+%02x] %08x %08x %08x %08x", i * 16, v[0], v[1], v[2], v[3]); }
    snprintf(b, sizeof b, "%s at %08x (original %08x)", why, c->eip, c->eip - rt.img.lo + 0x10000);
    fatal(b);
}

#define VH 256
static uint32_t vh_eip[VH], vh_cnt[VH], vh_code[VH];
/* histogram of instructions faulting on low memory (to find hot spots) */
#define LMH 256
static uint32_t lm_eip[LMH], lm_cnt[LMH];
static void lm_note(uint32_t eip)
{
    uint32_t h = (eip * 2654435761u) >> 24;
    for (int k = 0; k < 8; k++) { uint32_t i = (h + k) & (LMH - 1); if (lm_eip[i] == eip || !lm_eip[i]) { lm_eip[i] = eip; lm_cnt[i]++; return; } }
}
static LONG veh_body(EXCEPTION_POINTERS *ep);
static CPU veh_last;     /* game context of the exception being handled (for crash_log) */
/* last-chance logger: anything nothing else handled ends up in S2N.log */
#ifdef _WIN64
static LONG WINAPI crash_log(EXCEPTION_POINTERS *ep)
{
    unsigned code = (unsigned)ep->ExceptionRecord->ExceptionCode;
    if (code == 0x406d1388u || (code & 0xf0000000u) != 0xc0000000u) return EXCEPTION_CONTINUE_SEARCH;   /* thread names, debug output */
    /* a game access to unallocated guest memory (garbage pointer, e.g. a car whose physics blew up in a collision: 0x33b0c,
     * 0x20f70) does not fault under DOS/4GW; here it would kill the process. Give it zeroed memory instead (64 KB at a time,
     * at most 64 times) and log it. env S2GUESTFAULT=0 = old behaviour (crash). */
    if (code == 0xc0000005u && ep->ExceptionRecord->NumberParameters > 1) {
        static int on = -1, fixes;
        if (on < 0) { const char *e = getenv("S2GUESTFAULT"); on = !(e && *e == '0'); }
        uint64_t a = ep->ExceptionRecord->ExceptionInformation[1];
        static HANDLE zsec; static long views;
        if (on && a >= GUEST_BASE + 0x10000u && a < GUEST_BASE + 0x100010000ull) {   /* (+ 64 KB: a 32-bit address near 4 GB plus an offset) */
            uint64_t b = a & ~0xffffull; void *r = NULL;
            /* as under DOS/4GW (no fault, ever): every such 64 KB block is a view of one shared zeroed section, so a car that
             * blew up and keeps reading garbage each frame costs no memory (2026-12-21: the 64-block limit crashed races) */
            if (!zsec) zsec = CreateFileMappingA((HANDLE)(intptr_t)-1, NULL, PAGE_READWRITE, 0, 0x10000, NULL);
            if (zsec) { r = MapViewOfFileEx(zsec, 2 /* FILE_MAP_WRITE */, 0, 0, 0x10000, (void *)(uintptr_t)b); if (r) views++; }
            if (!r && fixes < 64) r = VirtualAlloc((void *)(uintptr_t)b, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!r && fixes < 64) r = VirtualAlloc((void *)(uintptr_t)(a & ~0xfffull), 0x1000, MEM_COMMIT, PAGE_READWRITE);
            if (r) {
                fixes++;
                if (fixes <= 64 || !(fixes & (fixes - 1))) LOG("guest fault: %s of unallocated guest address %08x (rip %016llx): zeroed memory given (%d so far); "
                    "the game read a garbage pointer", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    (unsigned)(a - GUEST_BASE), (unsigned long long)ep->ContextRecord->Rip, fixes);
                if (fixes == 1) { void aiexp_crash_dump(void); aiexp_crash_dump(); }
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    static int n; if (n++ < 4) {
        const CONTEXT *x = ep->ContextRecord; uint64_t a = ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
        LOG("unhandled exception %08x at rip %016llx (addr %016llx%s) rsp %016llx", code, (unsigned long long)x->Rip, (unsigned long long)a,
            a >= GUEST_BASE && a < GUEST_BASE + 0x100000000ull ? ", in guest memory" : "", (unsigned long long)x->Rsp);
        LOG("  rax=%016llx rcx=%016llx rdx=%016llx rbx=%016llx rsi=%016llx rdi=%016llx", (unsigned long long)x->Rax, (unsigned long long)x->Rcx,
            (unsigned long long)x->Rdx, (unsigned long long)x->Rbx, (unsigned long long)x->Rsi, (unsigned long long)x->Rdi);
        char b[400]; int k = 0; const uint64_t *s = (const uint64_t *)(uintptr_t)x->Rsp;   /* return addresses into S2N.exe */
        for (int i = 0; i < 256 && k < 360; i++) if (s[i] >= 0x140000000ull && s[i] < 0x150000000ull) k += snprintf(b + k, sizeof b - k, " %llx", (unsigned long long)s[i]);
        LOG("  stack exe addresses:%s", b);
        { void aiexp_crash_dump(void); aiexp_crash_dump(); }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
static LONG WINAPI crash_log(EXCEPTION_POINTERS *ep)
{
    static int n; if (n++ < 4) LOG("unhandled exception %08x at eip %08x (addr %08x) esp %08x", (unsigned)ep->ExceptionRecord->ExceptionCode,
        (unsigned)ep->ContextRecord->Eip, ep->ExceptionRecord->NumberParameters > 1 ? (unsigned)ep->ExceptionRecord->ExceptionInformation[1] : 0, (unsigned)ep->ContextRecord->Esp);
    if (n <= 4 && ep->ExceptionRecord->ExceptionCode == 0xc0000005) {   /* return addresses into S2N.exe on the stack */
        char b[400]; int k = 0; const uint32_t *s = (const uint32_t *)(uintptr_t)ep->ContextRecord->Esp;
        for (int i = 0; i < 256 && k < 360; i++) if (s[i] >= 0x11000 && s[i] < 0x800000) k += snprintf(b + k, sizeof b - k, " %x", s[i]);
        LOG("  stack exe addresses:%s", b);        { void rc_crash_info(void); rc_crash_info(); }
        { const CPU *v = &veh_last; const uint8_t *ip = LIN(v->eip);
          LOG("  in VEH for game eip %08x (LE %08x) bytes %02x %02x %02x %02x %02x %02x eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x es=%04x fs=%04x gs=%04x",
              v->eip, v->eip - rt.img.lo + 0x10000, ip[0], ip[1], ip[2], ip[3], ip[4], ip[5], v->eax, v->ebx, v->ecx, v->edx, v->esi, v->edi, v->ebp, v->esp, v->es, v->fs, v->gs); }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif
#ifndef _WIN64   /* ---- SMC / NX tracers and the exception handler: 32-bit host (game code runs natively) */
/* The game keeps live values in the x87 registers; host code (Windows'
 * dispatcher, our handlers) may use the FPU, and the WoW64 exception path
 * does not reliably hand the FPU state back. Save and restore it ourselves. */
/* Self-modifying code detector (env S2SMC=1, recompilation feasibility study):
 * the game's code objects are read-only after the patches; a write to them is
 * logged (writer eip, target, both also as original LE addresses), the page is
 * made writable again and the timer thread re-protects everything every second. */
static int smc_on;
static uint32_t le_orig(uint32_t a)
{
    for (uint32_t i = 0; i < rt.img.nobj; i++) if (a >= rt.img.obj[i].base && a < rt.img.obj[i].base + rt.img.obj[i].vsize)
        return a - rt.img.obj[i].base + rt.img.obj[i].orig_base;
    return 0;
}
static int smc_code(uint32_t a)
{
    for (uint32_t i = 0; i < rt.img.nobj; i++) if ((rt.img.obj[i].flags & 4) && a >= rt.img.obj[i].base && a < rt.img.obj[i].base + rt.img.obj[i].vsize) return 1;
    return 0;
}
static void smc_protect(void)
{
    DWORD old;
    for (uint32_t i = 0; i < rt.img.nobj; i++) if (rt.img.obj[i].flags & 4)
        VirtualProtect(LIN(rt.img.obj[i].base), (rt.img.obj[i].vsize + 0xfff) & ~0xfffu, PAGE_EXECUTE_READ, &old);
}
static LONG smc_check(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (!smc_on || r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->ExceptionInformation[0] != 1) return 0;
    uint32_t a = (uint32_t)r->ExceptionInformation[1], eip = ep->ContextRecord->Eip;
    if (!smc_code(a)) return 0;
    static struct { uint32_t eip, page; } seen[512]; static int nseen;
    int known = 0;
    for (int i = 0; i < nseen; i++) if (seen[i].eip == eip && seen[i].page == (a >> 12)) known = 1;
    if (!known && nseen < 512) {
        seen[nseen].eip = eip; seen[nseen].page = a >> 12; nseen++;
        LOG("smc: write to code %08x (LE %08x) by eip %08x (LE %08x)%s", a, le_orig(a), eip, le_orig(eip), le_orig(eip) ? "" : " [host]");
    }
    DWORD old; VirtualProtect(LIN(a & ~0xfffu), 0x1000, PAGE_EXECUTE_READWRITE, &old);
    return 1;
}
/* Original-code execution tracer (env S2RCNX=1, recompilation step 7a): the game's
 * code objects are made non-executable; the first instruction executed in a page
 * is logged (LE address, count) and the page made executable again; the timer
 * thread removes execute rights every 200 ms. The 5-byte hooks of swapped
 * functions (jmp into RC_AREA) are followed without unprotecting the page, up to
 * NX_HOOKCAP per page and period, so a hot hook does not hide the rest of its
 * page. At exit the list is logged ("rc: nx:"); map it to functions with
 * `s2rc <exe> - --who <log>`. */
static int nx_on;
#define NX_MAX 8192
#define NX_HOOKCAP 256
static uint32_t nx_eip[NX_MAX], nx_cnt[NX_MAX]; static int nx_n; static uint32_t nx_hooks, nx_faults;
static uint16_t nx_hookpg[0x200];   /* hook redirects per page this period (pages of the first 2 MB of the image) */
static void nx_protect(void)
{
    DWORD old;
    for (uint32_t i = 0; i < rt.img.nobj; i++) if (rt.img.obj[i].flags & 4)
        VirtualProtect(LIN(rt.img.obj[i].base), (rt.img.obj[i].vsize + 0xfff) & ~0xfffu, PAGE_READWRITE, &old);
    memset(nx_hookpg, 0, sizeof nx_hookpg);
}
static LONG nx_check(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (!nx_on || r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->ExceptionInformation[0] != 8) return 0;
    uint32_t eip = ep->ContextRecord->Eip;
    uint32_t fa = (uint32_t)r->ExceptionInformation[1];   /* differs from eip when an instruction straddles two pages */
    if (!smc_code(eip) && !smc_code(fa)) return 0;
    nx_faults++;
    const uint8_t *ip = LIN(eip); uint32_t pg = (eip - rt.img.lo) >> 12;
    if (ip[0] == 0xe9) {
        uint32_t t = eip + 5 + (uint32_t)(ip[1] | ip[2] << 8 | ip[3] << 16 | (uint32_t)ip[4] << 24);
        if (t >= RC_AREA && t < RC_AREA + RC_AREA_SIZE && pg < 0x200 && nx_hookpg[pg] < NX_HOOKCAP) {
            nx_hookpg[pg]++; nx_hooks++; ep->ContextRecord->Eip = t; return 1;
        }
    }
    uint32_t h = (eip * 2654435761u) & (NX_MAX - 1);
    for (int k = 0; k < 64; k++) { uint32_t i = (h + k) & (NX_MAX - 1);
        if (nx_eip[i] == eip) { nx_cnt[i]++; break; }
        if (!nx_eip[i]) { nx_eip[i] = eip; nx_cnt[i] = 1; nx_n++; break; } }
    DWORD old; VirtualProtect(LIN(fa & ~0xfffu), 0x1000, PAGE_EXECUTE_READWRITE, &old);
    return 1;
}
void nx_report(void)
{
    if (!nx_on) return;
    LOG("rc: nx: %u faults, %u hook jumps followed, %d distinct first-in-page addresses (LE : count)", nx_faults, nx_hooks, nx_n);
    for (int i = 0; i < NX_MAX; i++) if (nx_eip[i]) LOG("rc: nx: %08x %u", le_orig(nx_eip[i]), nx_cnt[i]);
}
static LONG WINAPI veh(EXCEPTION_POINTERS *ep)
{
    if (nx_check(ep)) return EXCEPTION_CONTINUE_EXECUTION;
    if (smc_check(ep)) return EXCEPTION_CONTINUE_EXECUTION;
    uint8_t buf[512 + 16]; uint8_t *fx = (uint8_t *)(((uintptr_t)buf + 15) & ~(uintptr_t)15);
    __asm__ volatile("fxsave (%0)" :: "r"(fx) : "memory");
    LONG r = veh_body(ep);
    __asm__ volatile("fxrstor (%0)" :: "r"(fx) : "memory");
    return r;
}
static LONG veh_body(EXCEPTION_POINTERS *ep)
{
    CONTEXT *x = ep->ContextRecord;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!game_eip(x->Eip)) return EXCEPTION_CONTINUE_SEARCH;
    __sync_fetch_and_add(&in_veh, 1);
    veh_count++;
    CPU c; ctx_load(&c, x);
    veh_last = c;
    { const uint8_t *ip0 = LIN(x->Eip); uint32_t key = x->Eip; (void)ip0;
      uint32_t h = (key * 2654435761u) >> 24;
      for (int k = 0; k < 8; k++) { uint32_t i = (h + k) & (VH - 1); if (vh_eip[i] == key || !vh_eip[i]) { vh_eip[i] = key; vh_code[i] = code; vh_cnt[i]++; break; } } }
    /* An IRQ injected by the timer thread while this exception was already in
     * flight gets discarded by Windows: the context we see is the original one.
     * Roll the frame back and keep the interrupt pending. */
    while (irq_depth && irqstk[irq_depth - 1].async && c.eip == irqstk[irq_depth - 1].eip && c.esp == irqstk[irq_depth - 1].esp) {
        IrqFrame *f = &irqstk[--irq_depth];
        if (f->vec == 8) __sync_fetch_and_add(&irq0_backlog, 1);
        __sync_fetch_and_or(&irq_pending, f->vec == 8 ? 1 : 2);
        in_irq = irq_depth ? irqstk[irq_depth - 1].vec : 0;
        vif = f->vif;
        lost_injections++;
    }
    if (irq_depth) irqstk[irq_depth - 1].async = 0;   /* the handler is running: confirmed */

    if (code == EXCEPTION_SINGLE_STEP && step_state) {
        x->EFlags &= ~0x100u; step_state = 0;
        lowmem_finish(&c); ctx_store(&c, x);
        goto done;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_PRIV_INSTRUCTION) {
        uint8_t *ip = LIN(c.eip);
        int opsz = 4, pfx = 0;
        while (ip[pfx] == 0x66 || ip[pfx] == 0xf3 || ip[pfx] == 0x2e || ip[pfx] == 0x3e) { if (ip[pfx] == 0x66) opsz = 2; pfx++; }
        uint8_t op = ip[pfx];
        uint32_t fault_addr = (uint32_t)ep->ExceptionRecord->ExceptionInformation[1];
        if (code == EXCEPTION_ACCESS_VIOLATION && op != 0xcd && fault_addr < 0x10000) {
            lm_note(c.eip);
            int r = lowmem_begin(&c);
            if (r == 1) { step_state = 1; step_target = c.eip; ctx_store(&c, x); x->EFlags |= 0x100; goto done; }
            if (r == 2) { ctx_store(&c, x); goto done; }
            if (seg_emulate(&c)) { ctx_store(&c, x); goto done; }
            fatal_ctx(&c, "invalid low memory access");
        }
        switch (op) {
        case 0xcd: {
            int vec = ip[pfx + 1];
            c.eip += pfx + 2;
            if (vec == 0xf1) { irq_return(&c); break; }
            if (vec == 0x21 && (++pump_counter & 1023) == 0) host_pump();
            if (rt_interrupt(&c, vec) < 0) {
                if (pm_vec[vec].off) { push32(&c, c.eflags); push32(&c, SEL_FLAT_CS); push32(&c, c.eip); c.eip = pm_vec[vec].off; }
                else LOG("int %02x unhandled AX=%04x", vec, AX(&c));
            }
            break; }
        case 0xe4: case 0xe5: { uint32_t v = port_in(ip[pfx + 1], op == 0xe4 ? 1 : opsz);
            if (op == 0xe4) SET_AL(&c, v); else if (opsz == 2) SET_AX(&c, v); else c.eax = v; c.eip += pfx + 2; break; }
        case 0xe6: case 0xe7: port_out(ip[pfx + 1], op == 0xe6 ? AL(&c) : opsz == 2 ? AX(&c) : c.eax, op == 0xe6 ? 1 : opsz); c.eip += pfx + 2; break;
        case 0xec: case 0xed: { uint32_t v = port_in(DX(&c), op == 0xec ? 1 : opsz);
            if (op == 0xec) SET_AL(&c, v); else if (opsz == 2) SET_AX(&c, v); else c.eax = v; c.eip += pfx + 1; break; }
        case 0xee: case 0xef: port_out(DX(&c), op == 0xee ? AL(&c) : opsz == 2 ? AX(&c) : c.eax, op == 0xee ? 1 : opsz); c.eip += pfx + 1; break;
        case 0x6c: case 0x6d: case 0x6e: case 0x6f: {
            int rep = 0; for (int k = 0; k < pfx; k++) if (ip[k] == 0xf3) rep = 1;
            int sz = (op & 1) ? opsz : 1; int dir = (c.eflags & 0x400) ? -sz : sz;
            uint32_t n = rep ? c.ecx : 1;
            for (uint32_t k = 0; k < n; k++) {
                if (op >= 0x6e) { uint32_t v = 0; memcpy(&v, LIN(c.esi), sz); port_out(DX(&c), v, sz); c.esi += dir; }
                else { uint32_t v = port_in(DX(&c), sz); memcpy(LIN(c.edi), &v, sz); c.edi += dir; }
            }
            if (rep) c.ecx = 0;
            c.eip += pfx + 1; break; }
        case 0xfa: vif = 0; c.eip += pfx + 1; break;
        case 0xfb: vif = 1; c.eip += pfx + 1; break;
        case 0xf4: c.eip += pfx + 1; Sleep(1); break;
        case 0xcb: case 0xca: {   /* far return whose selector Windows rejects: flat model, keep CS */
            uint32_t ret; memcpy(&ret, LIN(c.esp), 4); c.esp += 8;
            { static int n; uint32_t sel; memcpy(&sel, LIN(c.esp - 4), 4); if (n++ < 40) LOG("retf emulated at %08x -> %08x (sel %04x) esp=%08x", c.eip, ret, sel & 0xffff, c.esp); }
            if (op == 0xca) { uint16_t n; memcpy(&n, ip + pfx + 1, 2); c.esp += n; }
            c.eip = ret; break; }
        case 0xcf: {              /* iretd with a rejected selector */
            uint32_t ret, fl; memcpy(&ret, LIN(c.esp), 4); memcpy(&fl, LIN(c.esp + 8), 4); c.esp += 12;
            { static int n; uint32_t sel; memcpy(&sel, LIN(c.esp - 8), 4); if (n++ < 40) LOG("iret emulated at %08x -> %08x (sel %04x fl %08x)", c.eip, ret, sel & 0xffff, fl); }
            c.eip = ret; c.eflags = (c.eflags & ~0x8d5u) | (fl & 0x8d5u); break; }
        case 0xff: {              /* jmp/call far [mem] */
            uint8_t m = ip[pfx + 1]; int r = (m >> 3) & 7;
            if (r == 3 || r == 5) {
                /* decode the memory operand via a scratch copy: rewrite as near form */
                uint8_t save = ip[pfx + 1]; uint32_t lin = 0; int ok = 0;
                extern int decode_mem_operand(CPU *c, const uint8_t *p, uint32_t *lin, int *len);
                int len; ok = decode_mem_operand(&c, ip + pfx + 1, &lin, &len);
                (void)save;
                if (ok) {
                    uint32_t target; memcpy(&target, LIN(lin), 4);
                    uint32_t next = c.eip + pfx + 1 + len;
                    if (r == 3) { push32(&c, SEL_FLAT_CS); push32(&c, next); }
                    c.eip = target; break;
                }
            }
            if (seg_emulate(&c)) break;
            fatal_ctx(&c, "access violation (ff)"); }
        default:
            if (seg_emulate(&c)) break;
            fatal_ctx(&c, code == EXCEPTION_PRIV_INSTRUCTION ? "privileged instruction" : "access violation");
        }
        if (kbd_pending() && !irq_active(9)) irq_pending |= 2;
        if (irq_pending && vif && !step_state) deliver_irq(&c);
        ctx_store(&c, x);
        goto done;
    }
    if (code == EXCEPTION_INT_DIVIDE_BY_ZERO) fatal_ctx(&c, "divide error");
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION) fatal_ctx(&c, "illegal instruction");
    __sync_fetch_and_sub(&in_veh, 1);
    return EXCEPTION_CONTINUE_SEARCH;
done:
    __sync_fetch_and_sub(&in_veh, 1);
    return EXCEPTION_CONTINUE_EXECUTION;
}
#else
static int smc_on, nx_on;          /* 64-bit host: no game code to trace */
static void smc_protect(void) { }
static void nx_protect(void) { }
void nx_report(void) { }
#endif

/* ------------------------------------------------------------ remote control
 * <exe>.cmd (e.g. S2N.cmd) is polled twice a second; one command per line:
 *   quit | key <scancode-hex> [hold-ms] | shot */
volatile int shot_request, shot_burst;
char shot_dir[MAX_PATH];
static char cmd_path[MAX_PATH + 16];
static struct { uint8_t sc; uint32_t release_at; } held[8];
/* ------------------------------------------------------------ settings (S2N.ini) */
static char ini_path[MAX_PATH + 16];
static const struct { const char *key; int *v; } ini_keys[] = {
    { "subpix", &port_cfg.subpix }, { "growth", &port_cfg.growth }, { "halftex", &port_cfg.halftex }, { "filter", &port_cfg.filter },
    { "scale", &port_cfg.scale }, { "deadzone", &port_cfg.deadzone }, { "curve", &port_cfg.curve }, { "gearswap", &port_cfg.gearswap }, { "viewdist", &port_cfg.viewdist }, { "fogfollow", &port_cfg.fogfollow }, { "reflwin", &port_cfg.reflwin }, { "reflcar", &port_cfg.reflcar },
    { "fullscreen", NULL },
};
static void ini_setting(const char *l)
{
    for (size_t i = 0; i < sizeof ini_keys / sizeof *ini_keys; i++) {
        size_t n = strlen(ini_keys[i].key);
        if (!strncasecmp(l, ini_keys[i].key, n) && l[n] == '=') { int v = atoi(l + n + 1); if (ini_keys[i].v) *ini_keys[i].v = v; else start_fullscreen = v; return; }
    }
}
void host_save_settings(void)
{
    /* keep comments and env lines, rewrite every setting */
    char keep[64][160]; int nk = 0;
    FILE *f = fopen(ini_path, "r");
    if (f) { char l[160]; while (fgets(l, sizeof l, f) && nk < 64) {
        int ours = !strncasecmp(l, "fps=", 4) || !strncasecmp(l, "interp=", 7);
        for (size_t i = 0; i < sizeof ini_keys / sizeof *ini_keys; i++) { size_t n = strlen(ini_keys[i].key); if (!strncasecmp(l, ini_keys[i].key, n) && l[n] == '=') ours = 1; }
        if (!ours && strncmp(l, "# options du port", 17)) { l[strcspn(l, "\r\n")] = 0; snprintf(keep[nk++], 160, "%s", l); } }
        fclose(f); }
    f = fopen(ini_path, "w"); if (!f) { LOG("settings: cannot write %s", ini_path); return; }
    fprintf(f, "# options du port (menu Back/Inser)\nfps=%d\ninterp=%d\n", port_cfg.fps, port_cfg.interp);
    for (size_t i = 0; i < sizeof ini_keys / sizeof *ini_keys; i++) fprintf(f, "%s=%d\n", ini_keys[i].key, ini_keys[i].v ? *ini_keys[i].v : fullscreen);
    for (int i = 0; i < nk; i++) if (keep[i][0]) fprintf(f, "%s\n", keep[i]);
    fclose(f);
    LOG("settings saved to %s", ini_path);
}

/* ------------------------------------------------------------ controller
 * First XInput controller, polled with the timer. Menus get keys: d-pad or
 * left stick = arrows, A / Start = Enter, B = Esc, Back = port menu. In a race the
 * analog values go through pad_controls (patches.c); there the d-pad still
 * sends arrows, Start sends Esc (the game's pause menu; there, as in every menu,
 * A / Start = Enter, B = Esc), Y cycles the game cameras (F1-F4), right stick looks around.
 * Race layout as modern racing games: RT throttle, LT brake, left stick steering
 * (analog), B / RB gear up and X / LB gear down (swap in the menu). */
typedef struct { DWORD packet; WORD buttons; BYTE lt, rt; short lx, ly, rx, ry; } XINPUT_STATE_;
static DWORD (WINAPI *xinput_get)(DWORD, XINPUT_STATE_ *);
static volatile PadState pad;
void host_pad_state(PadState *p) { *p = *(PadState *)&pad; }
static void pad_key(int on, int was, uint8_t sc)     /* sc bit 7 = extended */
{
    if (on == was) return;
    if (sc & 0x80) kbd_push_scancode(0xe0);
    kbd_push_scancode((sc & 0x7f) | (on ? 0 : 0x80)); irq_pending |= 2;
}
static void pad_poll(void)
{
    static int tried; static uint32_t retry_at;
    if (!tried) { tried = 1;
        static const char *dll[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
        for (int i = 0; i < 3 && !xinput_get; i++) { HMODULE h = LoadLibraryA(dll[i]); if (h) xinput_get = GetProcAddress(h, "XInputGetState"); }
        LOG("controller: XInput %s", xinput_get ? "available" : "not found");
    }
    if (!xinput_get) return;
    { static int off = -1; if (off < 0) { const char *e = getenv("S2NOXINPUT"); off = e && *e == '1'; if (off) LOG("controller: ignored (S2NOXINPUT=1, automated test)"); } if (off) return; }
    uint32_t now = host_ticks_ms();
    if (!pad.ok && (int32_t)(now - retry_at) < 0) return;    /* an absent pad is slow to query */
    XINPUT_STATE_ x;
    if (xinput_get(0, &x) != 0) { if (pad.ok) LOG("controller disconnected"); pad.ok = 0; retry_at = now + 1000; return; }
    if (!pad.ok) LOG("controller connected");
    static unsigned prev; static int prev_dir;
    unsigned b = x.buttons;
    pad.lx = x.lx / 32767.0f; pad.ly = x.ly / 32767.0f; pad.lt = x.lt / 255.0f; pad.rt = x.rt / 255.0f; pad.rx = x.rx / 32767.0f; pad.ry = x.ry / 32767.0f;
    pad.buttons = b; pad.ok = 1;
    /* Back / View: port options menu; while it is open the pad drives it */
    if ((b & 0x20) && !(prev & 0x20)) portmenu_action(PM_TOGGLE);
    if (portmenu_open) {
        static uint32_t rep_at; static int rep_dir;
        int dir = (b & 1) || pad.ly > 0.5f ? PM_UP : (b & 2) || pad.ly < -0.5f ? PM_DOWN : (b & 4) || pad.lx < -0.5f ? PM_LEFT : (b & 8) || pad.lx > 0.5f ? PM_RIGHT : 0;
        if (dir != rep_dir) { if (dir) portmenu_action(dir); rep_dir = dir; rep_at = now + 400; }
        else if (dir && (int32_t)(now - rep_at) >= 0) { portmenu_action(dir); rep_at = now + 120; }
        if ((b & 0x1000) && !(prev & 0x1000)) portmenu_action(PM_OK);
        if ((b & 0x2000) && !(prev & 0x2000)) portmenu_action(PM_BACK);
        /* release anything the game still thinks is held */
        { unsigned pd = (prev & 0xf) | prev_dir; static const uint8_t ar[4] = { 0xc8, 0xd0, 0xcb, 0xcd };
          for (int i = 0; i < 4; i++) pad_key(0, !!(pd & (1 << i)), ar[i]); }
        prev = b; prev_dir = 0; return;
    }
    int race = pad_in_race();   /* the controls routine ran recently (sim_in_race is 0 in the 64-bit build: no sim patch) */
    /* left stick as arrows outside races */
    static int stick_ok, last_race;   /* menus (pause menu too): A / Start = Enter, B = Esc; in a race Start = Esc = the game's pause menu */
    if (race) stick_ok = 0;
    /* left stick as arrows outside races, only once it came back to the centre (the driving stick must not scroll the pause menu) */
    if (pad.lx < 0.3f && pad.lx > -0.3f && pad.ly < 0.3f && pad.ly > -0.3f) stick_ok = 1;
    int dir = 0;
    if (!race && stick_ok) { if (pad.ly > 0.6f) dir |= 1; if (pad.ly < -0.6f) dir |= 2; if (pad.lx < -0.6f) dir |= 4; if (pad.lx > 0.6f) dir |= 8; }
    unsigned d = (b & 0xf) | dir, pd = (prev & 0xf) | prev_dir;
    pad_key(!!(d & 1), !!(pd & 1), 0xc8); pad_key(!!(d & 2), !!(pd & 2), 0xd0);
    pad_key(!!(d & 4), !!(pd & 4), 0xcb); pad_key(!!(d & 8), !!(pd & 8), 0xcd);
    unsigned okm = 0x1010, escm = race ? 0x10 : 0x2000;
    int enter = race ? 0 : !!(b & okm), penter = race ? 0 : !!(prev & okm);
    int esc = !!(b & escm), pesc = !!(prev & escm);
    if (race != last_race) { LOG("controller: %s", race ? "race controls (analog)" : "menu keys"); enter = penter = 0; pad_key(0, 1, 0x1c); pad_key(0, 1, 0x01); esc = pesc = 0; last_race = race; }
    pad_key(enter, penter, 0x1c); pad_key(esc, pesc, 0x01);
    {   /* Y in a race: next game camera (F1 -> F4, as the keyboard), the usual "change camera" button of modern racing games */
        static int cam = 1; static uint8_t camsc;
        if (race && (b & 0x8000) && !(prev & 0x8000)) { camsc = (uint8_t)(0x3b + cam); cam = (cam + 1) % 4; pad_key(1, 0, camsc); }
        if (camsc && !(b & 0x8000)) { pad_key(0, 1, camsc); camsc = 0; }
    }
    prev = b; prev_dir = dir;
}
static void poll_commands(void)
{
    pad_poll();
    { static int on = -1, last = -1; if (on < 0) on = getenv("S2PADRACELOG") != NULL;   /* test: log the pad's race / menu state changes */
      if (on) { extern int pad_in_race(void); int r = pad_in_race(); if (r != last) { LOG("pad state: %s at %u s", r ? "race" : "menus", (unsigned)(host_ticks_ms() / 1000)); last = r; } } }
    uint32_t now = host_ticks_ms();
    for (int i = 0; i < 8; i++) if (held[i].sc && (int32_t)(now - held[i].release_at) >= 0) {
        if (held[i].sc & 0x80) { kbd_push_scancode(0xe0); }
        kbd_push_scancode((held[i].sc & 0x7f) | 0x80); irq_pending |= 2; held[i].sc = 0;
    }
    static uint32_t last; if (now - last < 500) return; last = now;
    FILE *f = fopen(cmd_path, "r"); if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        unsigned sc = 0, ms = 120;
        if (!strncmp(line, "fps ", 4)) { extern volatile int fps_request; fps_request = atoi(line + 4); LOG("remote: fps %d", fps_request); }
        else if (!strncmp(line, "quit", 4)) { LOG("remote: quit"); fclose(f); DeleteFileA(cmd_path); host_exit(0); }
        else if (!strncmp(line, "shot", 4)) shot_request = 1;
        else if (!strncmp(line, "clamp", 5)) { extern int nr3_clamp; nr3_clamp = nr3_clamp > 0 ? 0 : 1; LOG("remote: native world texture clamp %d", nr3_clamp); }   /* test A/B */
        else if (!strncmp(line, "cycle", 5)) { extern const char *retromod_cycle(void); extern void port_toast(const char *); port_toast(retromod_cycle()); }   /* test: Ctrl+F9 */
        else if (!strncmp(line, "burst ", 6)) shot_burst = atoi(line + 6);
        else if (!strncmp(line, "world", 5)) { extern volatile int world_dump_request; world_dump_request = 1; LOG("remote: world dump"); }
        else if (!strncmp(line, "nr2", 3)) { extern volatile int nr2_request; nr2_request = 1; LOG("remote: nr2 camera probe"); }
        else if (!strncmp(line, "nr3", 3)) { extern volatile int nr3_toggle; nr3_toggle = 1; LOG("remote: nr3 toggle"); }
        else if (!strncmp(line, "nc3ab", 5)) { extern volatile int nc3_ab; nc3_ab = 1; LOG("remote: nc3 A/B shots"); }
        else if (!strncmp(line, "nc3glass", 8)) { extern volatile int nc3_glass_next; nc3_glass_next = 1; LOG("remote: nc3 glass mode next"); }
        else if (!strncmp(line, "nc3", 3)) { extern volatile int nc3_toggle; nc3_toggle = 1; LOG("remote: nc3 toggle"); }
        else if (!strncmp(line, "gi", 2)) { void gi_toggle_key(void); gi_toggle_key(); }
        else if (!strncmp(line, "sky", 3)) { extern volatile int sky_toggle; sky_toggle = 1; LOG("remote: sky dome toggle"); }
        else if (!strncmp(line, "hd", 2)) { extern volatile int hd_toggle; hd_toggle = 1; LOG("remote: HD cars toggle"); }
        else if (!strncmp(line, "bias ", 5)) { extern int nr3_bias; nr3_bias = atoi(line + 5); LOG("remote: nr3 depth tolerance %d units", nr3_bias); }
        else if (!strncmp(line, "nr4 ", 4)) { void nr4_set(float, int); float k = 1; int n = 0; sscanf(line + 4, "%f %d", &k, &n); nr4_set(k, n); }
        else if (sscanf(line, "key %x %u", &sc, &ms) >= 1) {
            if (sc & 0x80) kbd_push_scancode(0xe0);      /* bit 7 = extended key */
            kbd_push_scancode(sc & 0x7f); irq_pending |= 2;
            for (int i = 0; i < 8; i++) if (!held[i].sc) { held[i].sc = (uint8_t)sc; held[i].release_at = now + ms; break; }
            LOG("remote: key %02x for %u ms", sc, ms);
        }
    }
    fclose(f);
    DeleteFileA(cmd_path);
}

/* ------------------------------------------------------------ timer thread */
static DWORD WINAPI timer_thread(LPVOID unused)
{
    (void)unused;
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    LARGE_INTEGER next; QueryPerformanceCounter(&next);
    for (;;) {
        uint32_t hz = 1193182 / (pit_divisor ? pit_divisor : 65536);
        if (hz < 18) hz = 18;
        next.QuadPart += qpf.QuadPart / hz;
        for (;;) {
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            LONGLONG left = next.QuadPart - now.QuadPart;
            if (left <= 0) break;
            if (left * 1000 / qpf.QuadPart > 1) Sleep(1);
        }
        irq0_ticks++; irq0_made_ms[irq0_made_n++ & 7] = host_ticks_ms();
        if (irq0_backlog < 4) __sync_fetch_and_add(&irq0_backlog, 1); else irq0_dropped++;
        __sync_fetch_and_or(&irq_pending, 1);
        poll_commands();
        if (smc_on) { static uint32_t last; uint32_t t = host_ticks_ms(); if (t - last >= 1000) { last = t; smc_protect(); } }
        if (nx_on) { static uint32_t lastnx; uint32_t t = host_ticks_ms(); if (t - lastnx >= 200) { lastnx = t; nx_protect(); } }
        if (!pm_vec[8].off && !pm_vec[9].off) continue;
#ifndef _WIN64
        if (irq_depth && !in_veh && host_ticks_ms() - irqstk[irq_depth - 1].t0 > 250) {
            if (SuspendThread(game_thread) != (DWORD)-1) {
                if (irq_depth && !in_veh && host_ticks_ms() - irqstk[irq_depth - 1].t0 > 250) {
                    zombie = irqstk[--irq_depth]; zombie_valid = 1;
                    in_irq = irq_depth ? irqstk[irq_depth - 1].vec : 0;
                    vif = 1; watchdog_fires++;
                    if (watchdog_fires < 20) LOG("irq watchdog: irq%d frame (from eip %08x) never returned, released", zombie.vec, zombie.eip);
                }
                ResumeThread(game_thread);
            }
        }
#endif
        /* While the game keeps trapping into the exception handler, interrupts are
         * delivered there (race-free). Only inject asynchronously when the game has
         * not trapped since the previous tick, i.e. it spins in pure code and no
         * exception/continue is in flight. */
        static uint32_t last_veh;
        uint32_t vc = veh_count;
        { static uint32_t last_perf; uint32_t now = host_ticks_ms();
          if (now - last_perf >= 2000) {
            static Perf prev; Perf cur = perf; float dt = (now - last_perf) / 1000.f; last_perf = now;
#define D(f) (uint32_t)((cur.f - prev.f) / dt)
            LOG("perf: fps=%u tris/s=%u draws/s=%u lfb/s=%u texup/s=%u int21/s=%u int31/s=%u port/s=%u veh/s=%u irq_depth=%d",
                D(frames), D(tris), D(draws), D(lfb_lock), D(tex_uploads), D(veh_int21), D(veh_int31), D(veh_port),
                (uint32_t)((veh_count - prev_veh_total) / dt), irq_depth);
            { void p0_mem_scan(void); p0_mem_scan(); }   /* PS1 project P0 (S2P0=1) */
            { static int still, dumped; void rc_lift_watch_dump(void);   /* freeze watchdog: two silent periods in a row */
              if (cur.frames == prev.frames) { if (++still == 2 && !dumped) { dumped = 1; rc_lift_watch_dump(); hang_ctx_dump(); } } else { still = 0; dumped = 0; } }
            { extern volatile uint32_t rc_dt_dropped; static uint32_t pd; uint32_t d = rc_dt_dropped - pd; pd = rc_dt_dropped; if (d) LOG("perf: %u late timer ticks held back in %.1f s (frame dt cap, S2DTCAP)", d, dt); }
            { char b[400]; int o = 0; for (int i = 0; i < 256 && o < 380; i++) { uint32_t d = cur.int21_ah[i] - prev.int21_ah[i]; if (d > 50) o += snprintf(b + o, 400 - o, " %02x:%u", i, (uint32_t)(d / dt)); } if (o) LOG("perf: int21 AH/s%s", b); }
            { char b[400]; int o = 0; for (int i = 0; i < 1024 && o < 380; i++) { uint32_t d = cur.ports[i] - prev.ports[i]; if (d > 50) o += snprintf(b + o, 400 - o, " %03x:%u", i, (uint32_t)(d / dt)); } if (o) LOG("perf: ports/s%s", b); }
#undef D
            { char b[400]; int o = 0;
              for (int n = 0; n < 6; n++) { int best = -1; for (int i = 0; i < LMH; i++) if (lm_cnt[i] && (best < 0 || lm_cnt[i] > lm_cnt[best])) best = i;
                  if (best < 0 || lm_cnt[best] < 20) break; o += snprintf(b + o, 400 - o, " %08x:%u", lm_eip[best] - rt.img.lo + 0x10000, lm_cnt[best]); lm_cnt[best] = 0; }
              memset(lm_cnt, 0, sizeof lm_cnt); memset(lm_eip, 0, sizeof lm_eip);
              if (o) LOG("perf: lowmem hot (orig VA:count)%s", b); }
            { char b[600]; int o = 0;
              for (int n = 0; n < 8; n++) { int best = -1; for (int i = 0; i < VH; i++) if (vh_cnt[i] && (best < 0 || vh_cnt[i] > vh_cnt[best])) best = i;
                  if (best < 0 || vh_cnt[best] < 50) break;
                  const uint8_t *q = LIN(vh_eip[best]);
                  o += snprintf(b + o, 600 - o, " [%08x %08x %02x%02x%02x x%u]", vh_code[best], vh_eip[best] - (vh_eip[best] >= rt.img.lo && vh_eip[best] < rt.img.hi ? rt.img.lo - 0x10000 : 0), q[0], q[1], q[2], vh_cnt[best]); vh_cnt[best] = 0; }
              memset(vh_cnt, 0, sizeof vh_cnt); memset(vh_eip, 0, sizeof vh_eip);
              if (o) LOG("perf: exceptions hot%s", b); }
            LOG("perf: lfb read locks/s=%u written px/s=%u", (uint32_t)((cur.lfb_read_locks - prev.lfb_read_locks) / dt), (uint32_t)((cur.lfb_write_px - prev.lfb_write_px) / dt));
            prev = cur; prev_veh_total = veh_count;
          } }
#ifndef _WIN64   /* asynchronous injection into game code: 32-bit host only */
        if (vc != last_veh) { last_veh = vc; continue; }
        /* inject now if the game thread is executing plain game code */
        if (SuspendThread(game_thread) == (DWORD)-1) continue;
        CONTEXT x; memset(&x, 0, sizeof x); x.ContextFlags = CONTEXT_FULL;
        int got = GetThreadContext(game_thread, &x);
        if (!got) inject_skips[0]++; else if (in_veh) inject_skips[1]++; else if (in_host) inject_skips[2]++;
        else if (!game_eip(x.Eip)) inject_skips[3]++; else if (!vif) inject_skips[4]++; else if (irq_depth >= 4) inject_skips[5]++;
        int trapping = 0;
        if (got && game_eip(x.Eip)) {
            const uint8_t *ip = LIN(x.Eip); int k = 0;
            while (k < 4 && (ip[k] == 0x66 || ip[k] == 0xf3 || ip[k] == 0x2e || ip[k] == 0x3e || ip[k] == 0x26 || ip[k] == 0x64 || ip[k] == 0x65)) k++;
            uint8_t o = ip[k];
            trapping = o == 0xcd || (o >= 0xe4 && o <= 0xe7) || (o >= 0xec && o <= 0xef) || (o >= 0x6c && o <= 0x6f) ||
                       o == 0xfa || o == 0xfb || o == 0xf4 || o == 0xcb || o == 0xca || o == 0xcf || o == 0x8e;
        }
        if (veh_count != vc) got = 0;      /* an exception started meanwhile: let the handler deliver */
        if (got && !trapping && !in_veh && !in_host && game_eip(x.Eip) && vif && !step_state &&
            !(x.Eip >= THUNK_BASE && x.Eip < THUNK_BASE + 0x100) &&
            !(x.Eip >= RC_AREA && x.Eip < RC_AREA + RC_AREA_SIZE)) {   /* rc_runtime.c stubs: on a private stack */
            CPU c; ctx_load(&c, &x);
            if (deliver_irq(&c)) { irqstk[irq_depth - 1].async = 1; ctx_store(&c, &x); SetThreadContext(game_thread, &x); }
        }
        ResumeThread(game_thread);
        static uint32_t last_report;
        uint32_t now_ms = host_ticks_ms();
        if (now_ms - last_report >= 2000) {
            last_report = now_ms;
            extern uint64_t glide_calls[];
            LOG("watch t=%u eip=%08x (orig %08x) esp=%08x vif=%d in_irq=%d in_veh=%ld in_host=%ld irq8=%u irq9=%u lost=%u wd=%u veh=%u skips: ctx%u veh%u host%u eip%u vif%u irq%u",
                now_ms, x.Eip, x.Eip - rt.img.lo + 0x10000, x.Esp, vif, in_irq, in_veh, in_host, irq_delivered[0], irq_delivered[1], lost_injections, watchdog_fires, veh_count,
                inject_skips[0], inject_skips[1], inject_skips[2], inject_skips[3], inject_skips[4], inject_skips[5]);
            if (irq_depth) {
                char bt[256]; int n = 0; uint32_t sp = irqstk[0].esp;
                for (int i = 0; i < 64 && n < 200; i++) {
                    uint32_t v = *(uint32_t *)LIN(sp + i * 4);
                    if (v >= rt.img.lo && v < rt.img.hi) n += snprintf(bt + n, sizeof bt - n, " %x", v - rt.img.lo + 0x10000);
                }
                bt[n] = 0;
                LOG("  interrupted at %08x esp=%08x stack:%s", irqstk[0].eip - rt.img.lo + 0x10000, sp, bt);
            }
        }
#endif
    }
    return 0;
}

/* ------------------------------------------------------------ audio */
void sound_mix(int16_t *out, int frames);
#define AUD_BUFS 4
#define AUD_FRAMES 882          /* 20 ms at 44.1 kHz */
static DWORD WINAPI audio_thread(LPVOID unused)
{
    (void)unused;
    HWAVEOUT wo; WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0 };
    if (waveOutOpen(&wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL)) { LOG("audio: waveOutOpen failed"); return 0; }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    static int16_t bufs[AUD_BUFS][AUD_FRAMES * 2];
    static WAVEHDR hdr[AUD_BUFS];
    for (int i = 0; i < AUD_BUFS; i++) {
        memset(&hdr[i], 0, sizeof hdr[i]);
        hdr[i].lpData = (LPSTR)bufs[i]; hdr[i].dwBufferLength = sizeof bufs[i];
        waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]);
        sound_mix(bufs[i], AUD_FRAMES);
        waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
    }
    LOG("audio: WinMM output 44.1 kHz stereo, %d x %d ms buffers", AUD_BUFS, AUD_FRAMES * 1000 / 44100);
    for (;;) {
        for (int i = 0; i < AUD_BUFS; i++) if (hdr[i].dwFlags & WHDR_DONE) {
            sound_mix(bufs[i], AUD_FRAMES);
            hdr[i].dwFlags &= ~WHDR_DONE;
            waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
        }
        Sleep(4);
    }
    return 0;
}

/* ------------------------------------------------------------ glide thunks */
static uint8_t *host_stack;
__attribute__((used)) uint32_t saved_game_esp, host_stack_top, saved_stack_base, saved_stack_limit;
uint32_t glide_call(uint32_t idx, const uint32_t *args);

__attribute__((used)) uint32_t __cdecl glide_entry_c(uint32_t idx, const uint32_t *args)
{
    in_host = 1;
    uint32_t r = glide_call(idx, args);
    in_host = 0;
    return r;
}

#ifndef _WIN64
/* thunk: mov eax, idx ; call glide_tramp ; ret n */
__attribute__((naked)) void glide_tramp(void)
{
    __asm__ volatile(
        "lea 8(%esp), %edx\n\t"
        "mov %esp, _saved_game_esp\n\t"
        "mov %fs:4, %ecx\n\t mov %ecx, _saved_stack_base\n\t"
        "mov %fs:8, %ecx\n\t mov %ecx, _saved_stack_limit\n\t"
        "mov _host_stack_top, %esp\n\t"
        "mov %esp, %fs:4\n\t"
        "lea -0x100000(%esp), %ecx\n\t mov %ecx, %fs:8\n\t"
        "cld\n\t"
        "sub $528, %esp\n\t and $-16, %esp\n\t fxsave (%esp)\n\t"   /* keep the game's x87 state */
        "push %edx\n\t push %eax\n\t"
        "call _glide_entry_c\n\t"
        "add $8, %esp\n\t fxrstor (%esp)\n\t"
        "cmpl $0, _glide_ret_float\n\t je 1f\n\t push %eax\n\t flds (%esp)\n\t pop %eax\n1:\n\t"
        "mov _saved_stack_base, %ecx\n\t mov %ecx, %fs:4\n\t"
        "mov _saved_stack_limit, %ecx\n\t mov %ecx, %fs:8\n\t"
        "mov _saved_game_esp, %esp\n\t"
        "ret\n\t");
}
#endif
void host_glide_thunk(uint8_t *t, int idx, int n, uint32_t lin)
{
    t[0] = 0xb8; memcpy(t + 1, &idx, 4);
#ifdef _WIN64
    (void)lin; t[5] = 0xcd; t[6] = 0xf4; t[7] = t[8] = t[9] = 0x90;   /* never executed: rc_host_call recognizes the thunk address */
#else
    t[5] = 0xe8; uint32_t rel = (uint32_t)(uintptr_t)glide_tramp - (lin + 10); memcpy(t + 6, &rel, 4);
#endif
    t[10] = 0xc2; t[11] = n & 0xff; t[12] = n >> 8;
}

/* ------------------------------------------------------------ startup */
static void *map_cb(uint32_t lin, uint32_t size) { return host_map(lin, size); }
static int file_exists(const char *p) { return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES; }

/* The conventional memory window is part of S2.exe itself: the executable is
 * linked at 0x10000 and its first section is a 1 MB zero-filled block, so
 * Windows maps it before anything else can occupy low memory. */
#ifdef _WIN64
/* 64-bit host: conventional memory is plain guest memory at GUEST_BASE + [0x10000, 0x110000) */
uint8_t *dos_window;
static void reserve_dos_memory(void)
{
    if (!host_map(0x10000, 0x100000)) fatal("Cannot map conventional memory");
    dos_window = LIN(0x11000);
    LOG("DOS window at guest %08x-%08x", 0x10000, 0x110000);
    rt.dos_lo = 0x20000;
    rt.dos_hi = 0xA0000;
}
#else
/* the window itself is in src\0doswin.c (linked first) */
extern uint8_t dos_window[0x100000];

static void reserve_dos_memory(void)
{
    uint32_t lo = ((uint32_t)(uintptr_t)dos_window + 0xfff) & ~0xfffu;
    uint32_t hi = (uint32_t)(uintptr_t)dos_window + sizeof dos_window;
    LOG("DOS window in image at %08x-%08x", lo, hi);
    if (hi < 0xA0000 + 0x20000 || lo > 0x40000) fatal("S2.exe was not loaded at its fixed base (0x10000): conventional memory unavailable");
    rt.dos_lo = lo < 0x20000 ? 0x20000 : lo;
    rt.dos_hi = 0xA0000;
}
#endif

void __stdcall s2_start(void)
{
    QueryPerformanceFrequency(&qpf); QueryPerformanceCounter(&qp0);
    InitializeCriticalSection(&irq_lock);

    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    snprintf(root_dir, sizeof root_dir, "%s", exe);
    { char *bs = strrchr(root_dir, '\\'); if (bs) *bs = 0; }
    char logpath[MAX_PATH + 16]; snprintf(logpath, sizeof logpath, "%s", exe);
    { char *dot = strrchr(logpath, '.'); if (dot) strcpy(dot, ".log"); else strcat(logpath, ".log"); }
    {   /* the last session's log kept as <exe>.prev.log (a crash log is no longer lost when the game is started again) */
        char prev[MAX_PATH + 32]; snprintf(prev, sizeof prev, "%s", logpath); char *dot = strrchr(prev, '.'); if (dot) strcpy(dot, ".prev.log");
        MoveFileExA(logpath, prev, 1 /* MOVEFILE_REPLACE_EXISTING */);
    }
    logf = fopen(logpath, "w");
    snprintf(cmd_path, sizeof cmd_path, "%s", logpath); { char *dot = strrchr(cmd_path, '.'); if (dot) strcpy(dot, ".cmd"); }
    {   /* optional S2N.ini: fps=NN */
        char ini[MAX_PATH + 16]; snprintf(ini, sizeof ini, "%s", logpath); char *dot = strrchr(ini, '.'); if (dot) strcpy(dot, ".ini");
        FILE *f = fopen(ini, "r");
        int physics = -1;   /* physics=modern | 1996 | original (0 1 2): defaults for the env switches below */
        if (f) { static char l[8192]; while (fgets(l, sizeof l, f)) if (!strncasecmp(l, "fps=", 4)) { extern volatile int fps_request; fps_request = atoi(l + 4); }
                else if (!strncasecmp(l, "physics=", 8)) { const char *v = l + 8; physics = !strncasecmp(v, "mod", 3) ? 0 : !strncasecmp(v, "1996", 4) ? 1 : !strncasecmp(v, "orig", 4) ? 2 : -1; }
                else if (!strncasecmp(l, "env ", 4)) { char *e = l + 4; e[strcspn(e, "\r\n")] = 0; { char *d = malloc(strlen(e) + 1); strcpy(d, e); _putenv(d); } LOG("ini: env %s", e); }
                else if (!strncasecmp(l, "renderer=", 9)) host_renderer = !strncasecmp(l + 9, "d3d12", 5) || !strncasecmp(l + 9, "dx12", 4);
                else if (!strncasecmp(l, "interp=", 7)) { extern int simstate_off; simstate_off = atoi(l + 7) == 0; port_cfg.interp = atoi(l + 7) != 0; }
                else ini_setting(l);
                fclose(f); }
        /* physics: modern = free step from the real clock + exact positions + AI at 25 decisions / s (S2FREEDT=1,
         * S2AIHZ=25); 1996 = the original code at 25 fps (S2TICKS=4, as the game ran on 1996 PCs); original = 50 fps.
         * Each needs the C port of the physics (S2LIFT=1, where it exists); an env line of the ini wins. Ctrl+F9 cycles. */
        if (physics >= 0) {
            static const char *on[3][3] = { { "S2LIFT=1", "S2FREEDT=1", "S2AIHZ=25" }, { "S2LIFT=1", "S2TICKS=4", NULL }, { "S2LIFT=1", NULL, NULL } };
            for (int i = 0; i < 3 && on[physics][i]; i++) {
                char k[32]; snprintf(k, sizeof k, "%s", on[physics][i]); *strchr(k, '=') = 0;
                if (!getenv(k)) { _putenv((char *)on[physics][i]); LOG("ini: physics -> env %s", on[physics][i]); }
            }
        }
        { extern volatile int fps_request; if (fps_request) port_cfg.fps = fps_request; }
        snprintf(ini_path, sizeof ini_path, "%s", ini);
        if (getenv("S2D3D12")) host_renderer = atoi(getenv("S2D3D12")) != 0;
    }
    DeleteFileA(cmd_path);
    LOG("Screamer 2 native runtime - root %s", root_dir);
    snprintf(shot_dir, sizeof shot_dir, "%s", root_dir);
    reserve_dos_memory();
    { static const uint32_t bases[] = { 0x10000000u, 0x40000000u, 0x50000000u, 0x60000000u };
      int ok = 0;
      for (int i = 0; i < 4 && !ok; i++) { rt_heap_base = bases[i]; ok = host_map(rt_heap_base, HEAP_SIZE) != NULL; }
      if (!ok) fatal("Cannot reserve the game heap (128 MB)");
      LOG("game heap at %08x", rt_heap_base); }
    if (!host_map(THUNK_BASE, THUNK_SIZE)) fatal("Cannot reserve thunk area");
    if (!host_map(LOWSHADOW, 0x10000)) fatal("Cannot reserve low memory shadow");
    host_stack = VirtualAlloc(NULL, 0x200000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    host_stack_top = (uint32_t)(uintptr_t)host_stack + 0x200000 - 64;

    uint8_t *th = LIN(THUNK_BASE);
    memset(th, 0xcf, THUNK_SIZE);
    th[0x10] = 0xcd; th[0x11] = 0xf1;

    /* paths: S2.exe lives in the folder that contains S2\ and cd\ */
    snprintf(rt.game_dir, sizeof rt.game_dir, "%s", root_dir);
    /* env S2EXE=STARTL.EXE (32-bit build, PS1 project P0, 2026-12-09): run another game executable of the S2 folder natively
     * (software versions STARTL / STARTH); the S2_3DFX patches, Glide hooks and recompiled code then do not apply */
    static char exe_name[64] = "S2_3DFX.EXE", game_exe[80];
#ifndef _WIN64
    { const char *e = getenv("S2EXE"); if (e && *e && strlen(e) < sizeof exe_name) snprintf(exe_name, sizeof exe_name, "%s", e); }
#endif
    snprintf(game_exe, sizeof game_exe, "S2\\%s", exe_name);
    if (strcmp(exe_name, "S2_3DFX.EXE")) LOG("game executable %s (S2EXE)", exe_name);
    char p[MAX_PATH + 64];
    snprintf(p, sizeof p, "%s\\%s", root_dir, game_exe);
#ifdef _WIN64
    snprintf(p, sizeof p, "%s\\S2\\CONFIG\\DEFCTRL.CFG", root_dir);   /* the program is built in; the game files are needed */
    if (!file_exists(p)) fatal("The game files (S2 folder) were not found next to this program. Install the game with Screamer2Restomod.exe.");
#else
    if (!file_exists(p)) fatal("S2\\S2_3DFX.EXE not found. Place S2N.exe in the game folder (next to S2\\ and cd\\).");
#endif
    strcpy(rt.cwd, "\\S2"); rt.cur_drive = 2;
    rt.trace = getenv("S2TRACE") ? atoi(getenv("S2TRACE")) : 0;

    snprintf(p, sizeof p, "%s\\cd\\SCREAM2.cue", root_dir);
    if (!file_exists(p) || cdrom_open(p)) LOG("warning: CD image not available (%s)", p);
    { int cdrom_alt_open(int, const char *); const char *e = getenv("S2S1CD");   /* the Screamer 1 / Screamer Rally discs: music of their tracks */
      if (e) snprintf(p, sizeof p, "%s", e); else { snprintf(p, sizeof p, "%s\\cd\\SCREAM1.cue", root_dir);   /* put there by the installer (s2install --add S1) */
          if (!file_exists(p)) snprintf(p, sizeof p, "%s\\..\\Screamer\\cd\\Screamer.cue", root_dir); }
      cdrom_alt_open(1, p);
      e = getenv("S2SRCD");
      if (e) snprintf(p, sizeof p, "%s", e); else { snprintf(p, sizeof p, "%s\\cd\\SRALLY.cue", root_dir);
          if (!file_exists(p)) snprintf(p, sizeof p, "%s\\..\\Screamer Rally (1997)\\ScrmRal\\cd\\srally.cue", root_dir); }
      cdrom_alt_open(2, p); }

    snprintf(p, sizeof p, "%s\\%s", root_dir, game_exe);
#ifdef _WIN64
    { static const uint32_t bases[] = { 0x20000000u, 0x24000000u, 0x01000000u, 0x00400000u };   /* same guest addresses as the 32-bit build */
#else
    { static const uint32_t bases[] = { 0x00400000u, 0x01000000u, 0x20000000u, 0x24000000u };
#endif
      int ok = 0;
      for (int i = 0; i < 4 && !ok; i++) ok = le_load(p, bases[i], &rt.img, map_cb) == 0;
      if (!ok) fatal("Cannot load S2_3DFX.EXE (no free address range)"); }
    AddVectoredExceptionHandler(0, crash_log);
    rt_init_dos_memory(exe_name, "");
    LOG("dos memory ready; game image %u KB (code + static data + BSS)", (rt.img.hi - rt.img.lo) >> 10);
    apply_patches(exe_name);
    { void rc_init(const char *); rc_init(p); }
    if (getenv("S2SMC")) { smc_on = 1; smc_protect(); LOG("smc: code objects write-protected"); }
    if (getenv("S2RCNX")) { nx_on = 1; nx_protect(); LOG("rc: nx: code objects non-executable (S2RCNX)"); }

#ifndef _WIN64
    AddVectoredExceptionHandler(1, veh);
#endif
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &game_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CreateThread(NULL, 0, timer_thread, NULL, 0, NULL);
    if (!getenv("S2NOSOUND")) CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);

    /* the game runs on its own stack: tell Windows about it */
    uint32_t top = rt.img.stack, entry = rt.img.entry;
    uint32_t low = rt.img.obj[rt.img.nobj - 1].base;
    LOG("entering game at %08x, stack %08x", entry, top);
#ifdef _WIN64
    {   /* 64-bit host: the game is C only; same x87 state as the 32-bit start (fninit) */
        int rc_start_ok(uint32_t); void rc_start_c(uint32_t, uint32_t, uint32_t);
        if (!rc_start_ok(entry)) fatal("The program entry is not available as C (64-bit build)");
        __asm__ volatile("fninit");
        rc_start_c(top, low, entry);
    }
#else
    { int rc_start_ok(uint32_t); uint32_t rc_start_stack(void);
      if (rc_start_ok(entry)) {        /* step 7d: the entry as C, on the C stack (the game stack is guest memory) */
          uint32_t cs_ = rc_start_stack();
          __asm__ volatile(
              "mov %0, %%fs:4\n\t"
              "mov %1, %%fs:8\n\t"
              "mov %3, %%esp\n\t"
              "xor %%ebp, %%ebp\n\t"
              "fninit\n\t"
              "push %2\n\tpush %1\n\tpush %0\n\t"
              "call _rc_start_c\n\t" :: "a"(top), "d"(low), "c"(entry), "b"(cs_) : "memory");
      } }
    __asm__ volatile(
        "mov %0, %%fs:4\n\t"
        "mov %1, %%fs:8\n\t"
        "mov %0, %%esp\n\t"
        "xor %%ebp, %%ebp\n\t"
        "fninit\n\t"
        "jmp *%2\n\t" :: "a"(top), "d"(low), "c"(entry) : "memory");
#endif
}
