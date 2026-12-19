/* Screamer 2 native runtime - shared definitions.
 * The original 32-bit game code runs directly on the CPU. Everything the DOS
 * environment used to provide (DOS, DPMI/DOS4GW, BIOS, VGA, sound, Glide) is
 * re-implemented here, behind a platform host (Win32 VEH or Linux signals). */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef _WIN32
#define SEL_FLAT_CS 0x23
#define SEL_FLAT_DS 0x2b
#else
#define SEL_FLAT_CS 0x23
#define SEL_FLAT_DS 0x2b
#endif

/* ---- linear memory layout (32-bit addresses == host addresses) ---- */
#define DOSMEM_BASE    0x00010000u   /* first usable byte of the emulated 1 MB (Windows forbids <64K) */
#define DOSMEM_END     0x00110000u
#define IMAGE_BASE     0x00400000u   /* where the LE objects are relocated */
extern uint32_t rt_heap_base;          /* DPMI 0501h allocations */
#define HEAP_BASE      rt_heap_base
#define HEAP_SIZE      0x08000000u   /* 128 MB */
#define THUNK_BASE     0x0F000000u   /* host-call thunks reachable from 32-bit code */
#define THUNK_SIZE     0x00080000u
#define RC_AREA        (THUNK_BASE + 0x10000u)   /* rc_runtime.c stubs (patches.c uses up to THUNK_BASE + 0x10000) */
#define RC_AREA_SIZE   0x00070000u
#define SUBPIX_BUF     0x0F100000u   /* projected-vertex log (patches.c / glide.c) */
#define SUBPIX_SIZE    0x00080000u
#define VISEXT_BUF     0x0F200000u   /* merged visibility list (patches.c pvs_count, env S2VISEXT) */
#define VISEXT_SIZE    0x00040000u
#define LOWSHADOW      0x0E000000u   /* 32-bit addressable image of linear 0..64K */

/* guest linear address -> host pointer. 32-bit host: identity. 64-bit host (step 7e): the guest
 * 4 GB live at GUEST_BASE (host_map commits inside it); no game instruction runs natively. */
#ifdef _WIN64
#define GUEST_BASE 0x200000000ull
#else
#define GUEST_BASE 0u
#endif
#define LIN(a) ((uint8_t *)(uintptr_t)(GUEST_BASE + (uint32_t)(a)))

typedef struct CPU {
    uint32_t eax, ebx, ecx, edx, esi, edi, ebp, esp, eip, eflags;
    uint16_t cs, ds, es, fs, gs, ss;
} CPU;

#define CF 0x0001u
#define ZF 0x0040u
#define IF 0x0200u

static inline void set_cf(CPU *c, int on) { if (on) c->eflags |= CF; else c->eflags &= ~CF; }
#define AL(c) ((c)->eax & 0xff)
#define AH(c) (((c)->eax >> 8) & 0xff)
#define AX(c) ((c)->eax & 0xffff)
#define BX(c) ((c)->ebx & 0xffff)
#define CX(c) ((c)->ecx & 0xffff)
#define DX(c) ((c)->edx & 0xffff)
#define SI(c) ((c)->esi & 0xffff)
#define DI(c) ((c)->edi & 0xffff)
#define SET_SI(c, v) ((c)->esi = ((c)->esi & ~0xffffu) | ((v) & 0xffff))
#define SET_DI(c, v) ((c)->edi = ((c)->edi & ~0xffffu) | ((v) & 0xffff))
uint32_t phys_map(uint32_t phys, uint32_t size);
#define SET_AL(c, v) ((c)->eax = ((c)->eax & ~0xffu) | ((v) & 0xff))
#define SET_AH(c, v) ((c)->eax = ((c)->eax & ~0xff00u) | (((v) & 0xff) << 8))
#define SET_AX(c, v) ((c)->eax = ((c)->eax & ~0xffffu) | ((v) & 0xffff))
#define SET_BX(c, v) ((c)->ebx = ((c)->ebx & ~0xffffu) | ((v) & 0xffff))
#define SET_CX(c, v) ((c)->ecx = ((c)->ecx & ~0xffffu) | ((v) & 0xffff))
#define SET_DX(c, v) ((c)->edx = ((c)->edx & ~0xffffu) | ((v) & 0xffff))

/* ---- LE loader ---- */
#define LE_MAX_OBJ 16
typedef struct { uint32_t vsize, orig_base, base, flags, pi, pc; } LEObj;
typedef struct { uint32_t nobj, lo, hi, entry, stack; LEObj obj[LE_MAX_OBJ]; } LEImage;
int le_load(const char *path, uint32_t new_base, LEImage *img, void *(*map)(uint32_t lin, uint32_t size));

/* ---- host services (implemented per platform) ---- */
void  host_log(const char *fmt, ...);
void *host_map(uint32_t lin, uint32_t size);           /* commit RW(X) memory at a fixed linear address */
void  host_exit(int code);
uint32_t host_ticks_ms(void);
uint64_t host_time_us(void);
void host_sleep_ms(int ms);
void  host_glide_thunk(uint8_t *t, int idx, int argbytes, uint32_t lin); /* build a 16-byte thunk */
#define LOG(...) host_log(__VA_ARGS__)

/* ---- runtime ---- */
typedef struct Runtime {
    char game_dir[512];      /* host path of the S2 folder (C:\ in the game's eyes) */
    char cd_dir[512];        /* host path holding the CD data track contents (D:) */
    char cwd[128];           /* DOS current directory, without drive, e.g. "\" */
    int  cur_drive;          /* 2 = C: */
    uint32_t psp_lin, env_lin, dta_lin, info_lin;
    uint32_t dos_lo, dos_hi;   /* usable conventional memory window (linear) */
    LEImage img;
    int trace;
} Runtime;
extern Runtime rt;

void rt_init_dos_memory(const char *argv0, const char *cmdline);
int  int21(CPU *c);   /* returns 0 if handled */
int  int31(CPU *c);
int  int10(CPU *c);
int  int16(CPU *c);
int  int33(CPU *c);
int  int2f(CPU *c);
int  rt_interrupt(CPU *c, int vec);
uint32_t port_in(uint16_t port, int size);
void port_out(uint16_t port, uint32_t val, int size);

typedef struct Video {
    int mode, width, height, bpp, pitch, bank, changed, pal_changed;
    uint32_t fb_lin, lfb_lin, lfb_phys;
    uint8_t pal[256][3];      /* 6-bit VGA DAC values */
} Video;
extern Video video;
extern uint32_t pit_divisor;

typedef struct FarPtr32 { uint16_t sel; uint32_t off; } FarPtr32;

int  kbd_pop_bios(void);
int  kbd_peek_bios(void);
int  kbd_port60(void);
void kbd_push_scancode(uint8_t sc);
/* game controller (XInput on Windows): sticks -1..1, triggers 0..1 */
typedef struct { int ok; float lx, ly, lt, rt; unsigned buttons; float rx, ry; } PadState;
void host_pad_state(PadState *p);
int sim_in_race(void);
int pad_in_race(void);   /* patches.c: the game's controls routine ran in the last 300 ms (a race) */
uint32_t sb_in(uint16_t port);
void sb_out(uint16_t port, uint32_t val);
void cdrom_request(CPU *c);
int  dos_to_host(const char *dpath, char *out, size_t outsz);

/* conventional memory allocator (paragraphs) */
uint32_t dosmem_alloc(uint32_t paras, uint32_t *largest);
int dosmem_free(uint32_t seg);
int dosmem_resize(uint32_t seg, uint32_t paras, uint32_t *largest);
uint32_t heap_alloc(uint32_t size);
void heap_free(uint32_t lin);
uint32_t heap_resize(uint32_t lin, uint32_t size);

/* performance counters (reported periodically by the host) */
typedef struct { volatile uint32_t frames, tris, draws, lfb_lock, lfb_read_locks, lfb_write_px, tex_uploads, veh_int21, veh_int31, veh_port, veh_other, veh_glide, ms_lfb, ms_swap; volatile uint32_t int21_ah[256]; volatile uint32_t ports[1024]; } Perf;
extern Perf perf;
