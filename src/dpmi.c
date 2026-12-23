/* DPMI (INT 31h) services as provided by DOS/4GW, plus memory management. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------- conventional mem */
typedef struct { uint32_t seg, paras; int used; } DosBlock;
static DosBlock dblk[128]; static int ndblk;
#define DOS_POOL_START ((rt.dos_lo + 0x2000) >> 4)
#define DOS_POOL_END   ((rt.dos_hi > 0xA0000 ? 0xA0000 : rt.dos_hi) >> 4)

static void dos_pool_init(void) { ndblk = 1; dblk[0].seg = DOS_POOL_START; dblk[0].paras = DOS_POOL_END - DOS_POOL_START; dblk[0].used = 0; }

uint32_t dosmem_alloc(uint32_t paras, uint32_t *largest)
{
    if (!ndblk) dos_pool_init();
    uint32_t best = 0;
    for (int i = 0; i < ndblk; i++) {
        if (dblk[i].used) continue;
        if (dblk[i].paras > best) best = dblk[i].paras;
        if (dblk[i].paras >= paras) {
            if (dblk[i].paras > paras && ndblk < 128) {
                memmove(&dblk[i + 2], &dblk[i + 1], (ndblk - i - 1) * sizeof(DosBlock)); ndblk++;
                dblk[i + 1].seg = dblk[i].seg + paras; dblk[i + 1].paras = dblk[i].paras - paras; dblk[i + 1].used = 0;
                dblk[i].paras = paras;
            }
            dblk[i].used = 1;
            memset(LIN(dblk[i].seg << 4), 0, paras << 4);
            return dblk[i].seg;
        }
    }
    if (largest) *largest = best;
    return 0;
}
int dosmem_free(uint32_t seg) { for (int i = 0; i < ndblk; i++) if (dblk[i].seg == seg) { dblk[i].used = 0; return 0; } return -1; }
int dosmem_resize(uint32_t seg, uint32_t paras, uint32_t *largest)
{
    for (int i = 0; i < ndblk; i++) if (dblk[i].seg == seg) {
        if (paras <= dblk[i].paras) return 0;
        if (i + 1 < ndblk && !dblk[i + 1].used && dblk[i].paras + dblk[i + 1].paras >= paras) {
            uint32_t extra = paras - dblk[i].paras;
            dblk[i + 1].seg += extra; dblk[i + 1].paras -= extra; dblk[i].paras = paras; return 0;
        }
        if (largest) *largest = dblk[i].paras;
        return -1;
    }
    return -1;
}

/* ------------------------------------------------------- extended memory */
uint32_t rt_heap_base = 0x10000000u;
/* Simple first-fit allocator over [HEAP_BASE, HEAP_BASE+HEAP_SIZE). 4K aligned. */
typedef struct { uint32_t lin, size; int used; } HeapBlock;
static HeapBlock hb[4096]; static int nhb;

uint32_t heap_used_top(void)   /* end of the highest block in use (fluid display test: memory compared up to there) */
{
    uint32_t t = HEAP_BASE; for (int i = 0; i < nhb; i++) if (hb[i].used && hb[i].lin + hb[i].size > t) t = hb[i].lin + hb[i].size;
    return t;
}
uint32_t heap_alloc(uint32_t size)
{
    size = (size + 0xfff) & ~0xfffu;
    if (!nhb) { nhb = 1; hb[0].lin = HEAP_BASE; hb[0].size = HEAP_SIZE; hb[0].used = 0; }
    for (int i = 0; i < nhb; i++) {
        if (hb[i].used || hb[i].size < size) continue;
        if (hb[i].size > size && nhb < 4096) {
            memmove(&hb[i + 2], &hb[i + 1], (nhb - i - 1) * sizeof(HeapBlock)); nhb++;
            hb[i + 1].lin = hb[i].lin + size; hb[i + 1].size = hb[i].size - size; hb[i + 1].used = 0;
            hb[i].size = size;
        }
        hb[i].used = 1;
        { static int fill = -2; if (fill == -2) { fill = getenv("S2HEAPFILL") ? atoi(getenv("S2HEAPFILL")) : -1; if (fill >= 0) LOG("test: S2HEAPFILL=%02x", fill); }   /* test: fill new blocks */
          if (fill >= 0) memset(LIN(hb[i].lin), fill, size); }
        return hb[i].lin;
    }
    return 0;
}
void heap_free(uint32_t lin)
{
    for (int i = 0; i < nhb; i++) if (hb[i].lin == lin) {
        hb[i].used = 0;
        if (i + 1 < nhb && !hb[i + 1].used) { hb[i].size += hb[i + 1].size; memmove(&hb[i + 1], &hb[i + 2], (nhb - i - 2) * sizeof(HeapBlock)); nhb--; }
        if (i > 0 && !hb[i - 1].used) { hb[i - 1].size += hb[i].size; memmove(&hb[i], &hb[i + 1], (nhb - i - 1) * sizeof(HeapBlock)); nhb--; }
        return;
    }
}
uint32_t heap_resize(uint32_t lin, uint32_t size)
{
    for (int i = 0; i < nhb; i++) if (hb[i].lin == lin) {
        uint32_t old = hb[i].size;
        if (((size + 0xfff) & ~0xfffu) <= old) return lin;
        uint32_t n = heap_alloc(size);
        if (!n) return 0;
        memcpy(LIN(n), LIN(lin), old);
        heap_free(lin);
        return n;
    }
    return 0;
}
static uint32_t heap_largest(void)
{
    uint32_t best = 0;
    if (!nhb) return HEAP_SIZE;
    for (int i = 0; i < nhb; i++) if (!hb[i].used && hb[i].size > best) best = hb[i].size;
    return best;
}

/* ------------------------------------------------------------ vectors */
typedef FarPtr32 FarPtr;
FarPtr pm_vec[256];
uint32_t rm_vec[256];
FarPtr exc_vec[32];

/* selectors: we only have the flat ones; descriptors created by the game are
 * tracked so that base/limit queries are answered consistently. */
typedef struct { uint32_t base, limit; int used; } Desc;
static Desc ldt[256];
#define SEL_FIRST 0x100
static uint16_t sel_alloc(uint32_t base) {
    for (int i = 1; i < 256; i++) if (!ldt[i].used) { ldt[i].used = 1; ldt[i].base = base; ldt[i].limit = 0xffff; return SEL_FIRST + i * 8 + 7; }
    return 0;
}
static Desc *sel_desc(uint16_t sel) { if (sel < SEL_FIRST) return 0; int i = (sel - SEL_FIRST) >> 3; return (i > 0 && i < 256 && ldt[i].used) ? &ldt[i] : 0; }

int rt_realmode_int(int vec, uint8_t *rmregs);

int int31(CPU *c)
{
    uint16_t fn = AX(c);
    { static uint32_t cnt[16][256]; uint32_t *k = &cnt[(fn >> 8) & 15][fn & 255]; ++*k; if ((*k & (*k - 1)) == 0 && *k >= 4) LOG("int31 %04x: %u calls (eip %08x)", fn, *k, c->eip); }
    set_cf(c, 0);
    switch (fn) {
    case 0x0000: { uint16_t s = sel_alloc(0); SET_AX(c, s); if (rt.trace) LOG("dpmi alloc desc -> %04x", s); return 0; }
    case 0x0001: { Desc *d = sel_desc(BX(c)); if (d) d->used = 0; return 0; }
    case 0x0002: { uint16_t s = sel_alloc((uint32_t)BX(c) << 4); SET_AX(c, s); LOG("dpmi seg2desc %04x -> %04x", BX(c), s); return 0; }
    case 0x0003: SET_AX(c, 8); return 0;
    case 0x0006: { Desc *d = sel_desc(BX(c)); uint32_t b = d ? d->base : 0; SET_CX(c, b >> 16); SET_DX(c, b); return 0; }
    case 0x0007: { Desc *d = sel_desc(BX(c)); if (d) d->base = (CX(c) << 16) | DX(c); if (rt.trace) LOG("dpmi set base %04x = %08x (eip %08x)", BX(c), (CX(c) << 16) | DX(c), c->eip); return 0; }
    case 0x0008: { Desc *d = sel_desc(BX(c)); if (d) d->limit = (CX(c) << 16) | DX(c); if (rt.trace) LOG("dpmi set limit %04x = %08x", BX(c), (CX(c) << 16) | DX(c)); return 0; }
    case 0x0009: return 0;
    case 0x000a: { Desc *d = sel_desc(BX(c)); SET_AX(c, sel_alloc(d ? d->base : 0)); return 0; }
    case 0x000b: { uint8_t *p = LIN(c->edi); memset(p, 0, 8); Desc *d = sel_desc(BX(c)); uint32_t b = d ? d->base : 0, l = 0xfffff;
        p[0] = l; p[1] = l >> 8; p[2] = b; p[3] = b >> 8; p[4] = b >> 16; p[5] = 0xf2; p[6] = 0xcf; p[7] = b >> 24; return 0; }
    case 0x000c: return 0;
    case 0x0100: { uint32_t largest = 0; uint32_t seg = dosmem_alloc(BX(c), &largest);
        if (!seg) { SET_AX(c, 8); SET_BX(c, largest); set_cf(c, 1); return 0; }
        SET_AX(c, seg); SET_DX(c, sel_alloc(seg << 4));
        if (rt.trace) LOG("dpmi dos alloc %u paras -> seg %04x", BX(c), seg);
        return 0; }
    case 0x0101: { Desc *d = sel_desc(DX(c)); if (d) { dosmem_free(d->base >> 4); d->used = 0; } return 0; }
    case 0x0102: { Desc *d = sel_desc(DX(c)); uint32_t l = 0; if (!d || dosmem_resize(d->base >> 4, BX(c), &l)) { SET_BX(c, l); SET_AX(c, 8); set_cf(c, 1); } return 0; }
    case 0x0200: { uint32_t v = rm_vec[c->ebx & 0xff]; SET_CX(c, v >> 16); SET_DX(c, v); return 0; }
    case 0x0201: rm_vec[c->ebx & 0xff] = (CX(c) << 16) | DX(c); return 0;
    case 0x0202: { FarPtr *f = &exc_vec[c->ebx & 0x1f]; SET_CX(c, f->sel ? f->sel : SEL_FLAT_CS); c->edx = f->off; return 0; }
    case 0x0203: exc_vec[c->ebx & 0x1f].sel = CX(c); exc_vec[c->ebx & 0x1f].off = c->edx;
        LOG("dpmi set exception handler %02x -> %08x", c->ebx & 0x1f, c->edx); return 0;
    case 0x0204: { FarPtr *f = &pm_vec[c->ebx & 0xff];
        SET_CX(c, SEL_FLAT_CS); c->edx = f->off ? f->off : (THUNK_BASE + 0x100 + (c->ebx & 0xff) * 4); return 0; }
    case 0x0205: pm_vec[c->ebx & 0xff].sel = CX(c); pm_vec[c->ebx & 0xff].off = c->edx;
        LOG("dpmi set PM vector %02x -> %04x:%08x", c->ebx & 0xff, CX(c), c->edx); return 0;
    case 0x0300: case 0x0301: case 0x0302:
        if (fn == 0x0300) return rt_realmode_int(c->ebx & 0xff, LIN(c->edi));
        LOG("dpmi call real-mode proc unsupported"); set_cf(c, 1); return 0;
    case 0x0303: SET_CX(c, 0xF000); SET_DX(c, 0x0100); return 0;
    case 0x0304: return 0;
    case 0x0400: SET_AX(c, 0x005a); SET_BX(c, 0x0005); SET_CX(c, 4); SET_DX(c, 0x0870); return 0;
    case 0x0500: { uint32_t *p = (uint32_t *)LIN(c->edi); memset(p, 0xff, 48);
        uint32_t l = heap_largest(); p[0] = l; p[1] = l >> 12; p[2] = l >> 12; p[3] = HEAP_SIZE >> 12; p[4] = HEAP_SIZE >> 12; p[5] = l >> 12; p[6] = HEAP_SIZE >> 12; p[8] = 0; return 0; }
    case 0x0501: { uint32_t sz = (BX(c) << 16) | CX(c); uint32_t a = heap_alloc(sz);
        if (!a) { LOG("dpmi alloc %u FAILED", sz); SET_AX(c, 0x8012); set_cf(c, 1); return 0; }
        SET_BX(c, a >> 16); SET_CX(c, a); SET_SI(c, a >> 16); SET_DI(c, a);
        if (rt.trace) LOG("dpmi alloc %u -> %08x", sz, a); return 0; }
    case 0x0502: heap_free((SI(c) << 16) | DI(c)); return 0;
    case 0x0503: { uint32_t a = heap_resize((SI(c) << 16) | DI(c), (BX(c) << 16) | CX(c));
        if (!a) { set_cf(c, 1); SET_AX(c, 0x8012); return 0; }
        SET_BX(c, a >> 16); SET_CX(c, a); SET_SI(c, a >> 16); SET_DI(c, a); return 0; }
    case 0x0600: case 0x0601: case 0x0602: case 0x0603: return 0;
    case 0x0604: SET_BX(c, 0); SET_CX(c, 4096); return 0;
    case 0x0800: { uint32_t phys = (BX(c) << 16) | CX(c); uint32_t size = (SI(c) << 16) | DI(c);
        uint32_t lin = phys_map(phys, size);
        LOG("dpmi map physical %08x (%u bytes) -> %08x", phys, size, lin);
        SET_BX(c, lin >> 16); SET_CX(c, lin); return 0; }
    case 0x0801: return 0;
    /* virtual interrupt state (DPMI 0.9): 0900 disable, 0901 enable, 0902 get; AL = state before.
     * The game uses them as critical sections against its timer handler. These were no-ops
     * (interrupts stayed enabled); env S2OLDVIF=1 restores that. */
    case 0x0900: case 0x0901: case 0x0902: {
        extern int host_vif_get(void); extern void host_vif_set(int);
        static uint32_t n[3]; if (n[fn - 0x0900]++ < 8) LOG("dpmi %04x (vif %d) eip %08x", fn, host_vif_get(), c->eip);
        if (getenv("S2OLDVIF")) { SET_AL(c, 1); return 0; }
        SET_AL(c, host_vif_get() ? 1 : 0);
        if (fn != 0x0902) host_vif_set(fn == 0x0901);
        return 0; }
    case 0x0a00: SET_AX(c, 0x8001); set_cf(c, 1); return 0;
    case 0x0e00: SET_AX(c, 0); return 0;
    case 0x0e01: return 0;
    }
    LOG("int31 AX=%04x unhandled (eip=%08x)", fn, c->eip);
    set_cf(c, 1);
    return 0;
}

uint32_t sel_base(uint16_t sel) { Desc *d = sel_desc(sel); return d ? d->base : 0; }

/* PS1 project P0 (2026-12-09, env S2P0=1): the game's real memory use. DOS/4GW games often grab most of the DPMI memory at
 * once, so the allocation total says little: count instead the 4 KB pages of the allocated blocks that hold any non-zero byte
 * (fresh blocks are zero), and keep the peak. Called about once a second (host_win32.c perf log). */
void p0_mem_scan(void)
{
    static int on = -1; static uint32_t peak_kb;
    if (on < 0) on = getenv("S2P0") && atoi(getenv("S2P0")) > 0;
    if (!on) return;
    uint32_t alloc_kb = 0, touched_kb = 0;
    for (int i = 0; i < nhb; i++) if (hb[i].used) {
        alloc_kb += hb[i].size >> 10;
        for (uint32_t o = 0; o < hb[i].size; o += 4096) {
            const uint32_t *w = (const uint32_t *)LIN(hb[i].lin + o); int nz = 0;
            for (int k = 0; k < 1024; k++) if (w[k]) { nz = 1; break; }
            touched_kb += nz ? 4 : 0;
        }
    }
    if (touched_kb > peak_kb) peak_kb = touched_kb;
    LOG("p0 mem: DPMI blocks %u KB allocated, %u KB touched (peak %u KB)", alloc_kb, touched_kb, peak_kb);
}
