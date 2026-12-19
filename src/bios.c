/* BIOS / VGA / VESA / mouse / MSCDEX / I/O ports emulation. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int cdrom_present(void);

Video video;

/* ---------------------------------------------------------- DOS memory init */
void rt_init_dos_memory(const char *progname, const char *cmdline)
{
    /* PSP at 1000:0000, environment at 1010:0000, extender info block after */
    rt.psp_lin = rt.dos_lo; rt.env_lin = rt.dos_lo + 0x100; rt.info_lin = rt.dos_lo + 0x400;
    uint8_t *psp = LIN(rt.psp_lin);
    memset(psp, 0, 0x100);
    psp[0] = 0xcd; psp[1] = 0x20;
    psp[2] = 0x00; psp[3] = 0xa0;                 /* top of memory segment */
    psp[0x2c] = (rt.env_lin >> 4) & 0xff; psp[0x2d] = rt.env_lin >> 12;
    size_t n = strlen(cmdline); if (n > 126) n = 126;
    psp[0x80] = (uint8_t)n; memcpy(psp + 0x81, cmdline, n); psp[0x81 + n] = 0x0d;
    rt.dta_lin = rt.psp_lin + 0x80;

    char *env = (char *)LIN(rt.env_lin); size_t o = 0;
    const char *vars[] = { "COMSPEC=C:\\COMMAND.COM", "PATH=C:\\", "DOS4G=QUIET", 0 };
    for (int i = 0; vars[i]; i++) { strcpy(env + o, vars[i]); o += strlen(vars[i]) + 1; }
    env[o++] = 0; env[o++] = 1; env[o++] = 0;
    sprintf(env + o, "C:\\%s", progname);

    /* "CB" extender info block consumed by the Watcom startup:
     *  +10h linear address of the PSP, +1Ch requested stack reserve */
    uint32_t *info = (uint32_t *)LIN(rt.info_lin);
    memset(info, 0, 64);
    info[0x10 / 4] = rt.psp_lin;
    info[0x1c / 4] = 0;

    /* BIOS data area lives below 64K and is not addressable on Windows;
     * a copy is kept at 0x10040 for our own use only. */
    video.mode = 3;
}

/* ------------------------------------------------------------------- video */
uint32_t phys_map(uint32_t phys, uint32_t size)
{
    if (phys >= 0xA0000 && phys + size <= 0x100000) return phys;
    if (!video.lfb_lin) {
        video.lfb_lin = heap_alloc(size < 0x400000 ? 0x400000 : size);
        video.lfb_phys = phys;
    }
    return video.lfb_lin + (phys - video.lfb_phys);
}

static void vesa_mode_info(uint16_t mode, uint8_t *p)
{
    memset(p, 0, 256);
    int w = 640, h = 480, bpp = 8;
    switch (mode & 0x1ff) {
    case 0x100: w = 640; h = 400; break;
    case 0x101: w = 640; h = 480; break;
    case 0x103: w = 800; h = 600; break;
    case 0x105: w = 1024; h = 768; break;
    case 0x110: bpp = 15; break;
    case 0x111: bpp = 16; break;
    case 0x113: w = 800; h = 600; bpp = 15; break;
    case 0x114: w = 800; h = 600; bpp = 16; break;
    case 0x10d: w = 320; h = 200; bpp = 15; break;
    case 0x10e: w = 320; h = 200; bpp = 16; break;
    default: break;
    }
    int bypp = (bpp + 7) / 8;
    uint16_t attr = 0x9b;                  /* supported, color, graphics, LFB */
    memcpy(p + 0, &attr, 2);
    p[2] = 7; p[3] = 0;                    /* window A r/w */
    uint16_t gran = 64, wsize = 64, wseg = 0xa000; memcpy(p + 4, &gran, 2); memcpy(p + 6, &wsize, 2); memcpy(p + 8, &wseg, 2);
    uint16_t pitch = w * bypp; memcpy(p + 0x10, &pitch, 2);
    uint16_t ww = w, hh = h; memcpy(p + 0x12, &ww, 2); memcpy(p + 0x14, &hh, 2);
    p[0x16] = 8; p[0x17] = 16; p[0x18] = 1; p[0x19] = bpp; p[0x1a] = 1; p[0x1b] = bpp == 8 ? 4 : 6; p[0x1d] = 1;
    if (bpp == 16) { p[0x1f] = 5; p[0x20] = 11; p[0x21] = 6; p[0x22] = 5; p[0x23] = 5; p[0x24] = 0; }
    if (bpp == 15) { p[0x1f] = 5; p[0x20] = 10; p[0x21] = 5; p[0x22] = 5; p[0x23] = 5; p[0x24] = 0; }
    uint32_t lfb = 0xE0000000u; memcpy(p + 0x28, &lfb, 4);
}

int int10(CPU *c)
{
    switch (AH(c)) {
    case 0x00:
        video.mode = AL(c) & 0x7f; video.width = 320; video.height = 200; video.bpp = 8; video.pitch = 320;
        video.fb_lin = 0xA0000; video.changed = 1;
        LOG("video: set mode %02x", video.mode);
        return 0;
    case 0x0f: SET_AL(c, video.mode); SET_AH(c, 80); SET_BX(c, 0); return 0;
    case 0x10:
        if (AL(c) == 0x12) { /* set block of DAC registers es:dx */
            uint8_t *s = LIN(c->edx);
            for (int i = 0; i < CX(c); i++) memcpy(video.pal[(BX(c) + i) & 255], s + i * 3, 3);
        } else if (AL(c) == 0x17) {
            uint8_t *s = LIN(c->edx);
            for (int i = 0; i < CX(c); i++) memcpy(s + i * 3, video.pal[(BX(c) + i) & 255], 3);
        }
        return 0;
    case 0x1a: SET_AL(c, 0x1a); SET_BX(c, 0x0008); return 0;
    case 0x4f:
        switch (AL(c)) {
        case 0x00: { uint8_t *p = LIN(c->edi); memset(p, 0, 256); memcpy(p, "VESA", 4); p[4] = 0; p[5] = 2;
            /* mode list placed at +0x100 of the buffer as a real-mode far pointer is not representable; use DOS mem */
            static const uint16_t modes[] = { 0x100, 0x101, 0x103, 0x105, 0x10d, 0x10e, 0x110, 0x111, 0x113, 0x114, 0xffff };
            uint32_t ml = rt.dos_lo + 0x1f00; memcpy(LIN(ml), modes, sizeof modes);
            uint32_t fp = ((ml >> 4) << 16) | (ml & 15); memcpy(p + 14, &fp, 4);
            uint16_t mem = 64; memcpy(p + 18, &mem, 2);
            SET_AX(c, 0x004f); return 0; }
        case 0x01: vesa_mode_info(CX(c), LIN(c->edi)); SET_AX(c, 0x004f); return 0;
        case 0x02: { uint8_t info[256]; vesa_mode_info(BX(c), info);
            video.mode = BX(c) & 0x1ff; video.width = info[0x12] | info[0x13] << 8; video.height = info[0x14] | info[0x15] << 8;
            video.bpp = info[0x19]; video.pitch = info[0x10] | info[0x11] << 8;
            video.fb_lin = (BX(c) & 0x4000) ? phys_map(0xE0000000u, 0x400000) : 0xA0000; video.changed = 1;
            LOG("video: VESA mode %03x %dx%dx%d %s", video.mode, video.width, video.height, video.bpp, (BX(c) & 0x4000) ? "LFB" : "banked");
            SET_AX(c, 0x004f); return 0; }
        case 0x03: SET_BX(c, video.mode); SET_AX(c, 0x004f); return 0;
        case 0x05: video.bank = DX(c); SET_AX(c, 0x004f); return 0;
        case 0x06: SET_AX(c, 0x004f); return 0;
        case 0x07: SET_AX(c, 0x004f); return 0;
        }
        SET_AX(c, 0x014f); return 0;
    }
    return 0;
}

/* -------------------------------------------------------------- keyboard */
int int16(CPU *c)
{
    switch (AH(c)) {
    case 0x00: case 0x10: { int k = kbd_pop_bios(); SET_AX(c, k); return 0; }
    case 0x01: case 0x11: { int k = kbd_peek_bios(); if (k) { SET_AX(c, k); c->eflags &= ~ZF; } else c->eflags |= ZF; return 0; }
    case 0x02: case 0x12: SET_AL(c, 0); return 0;
    }
    return 0;
}

/* ----------------------------------------------------------------- mouse */
int int33(CPU *c)
{
    switch (AX(c)) {
    case 0x0000: SET_AX(c, 0x0000); SET_BX(c, 0); return 0;  /* no mouse for now */
    default: return 0;
    }
}

/* ---------------------------------------------------------------- MSCDEX */
int int2f(CPU *c)
{
    switch (AX(c)) {
    case 0x1500: SET_BX(c, cdrom_present() ? 1 : 0); SET_CX(c, 3); LOG("MSCDEX: install check"); return 0;
    case 0x150b: SET_AX(c, (CX(c) == 3) ? 0x5ad8 : 0); SET_BX(c, 0xadad); return 0;
    case 0x150c: SET_BX(c, 0x0215); return 0;
    case 0x150d: *LIN(c->ebx) = 3; return 0;
    case 0x1510: cdrom_request(c); return 0;
    case 0x1687: SET_AX(c, 0); return 0;
    }
    if (rt.trace) LOG("int2f AX=%04x", AX(c));
    return 0;
}

/* ------------------------------------------------- real-mode interrupts */
typedef struct {
    uint32_t edi, esi, ebp, res, ebx, edx, ecx, eax;
    uint16_t flags, es, ds, fs, gs, ip, cs, sp, ss;
} __attribute__((packed)) RMRegs;

int rt_realmode_int(int vec, uint8_t *p)
{
    RMRegs *r = (RMRegs *)p;
    CPU c = {0};
    c.eax = r->eax; c.ebx = r->ebx; c.ecx = r->ecx; c.edx = r->edx; c.esi = r->esi; c.edi = r->edi; c.ebp = r->ebp;
    c.eflags = r->flags;
    /* convert seg:off pointers used by BIOS calls into flat addresses */
    uint32_t es_base = (uint32_t)r->es << 4, ds_base = (uint32_t)r->ds << 4;
    CPU f = c;
    f.edi = es_base + (r->edi & 0xffff);
    f.edx = ds_base + (r->edx & 0xffff);
    f.ebx = r->ebx;
    switch (vec) {
    case 0x10:
        if ((AH(&c) == 0x4f && (AL(&c) == 0 || AL(&c) == 1)) ) { int10(&f); c.eax = f.eax; break; }
        if (AH(&c) == 0x10) { f.edx = es_base + (r->edx & 0xffff); int10(&f); c.eax = f.eax; break; }
        int10(&c); break;
    case 0x16: int16(&c); break;
    case 0x21: { CPU d = c; d.edx = ds_base + (r->edx & 0xffff); int21(&d); c.eax = d.eax; c.ebx = d.ebx; c.ecx = d.ecx; c.eflags = d.eflags; } break;
    case 0x2f: { CPU d = c; d.ebx = es_base + (r->ebx & 0xffff); int2f(&d); c.eax = d.eax; c.ebx = (AX(&c) == 0x1510) ? r->ebx : d.ebx; c.ecx = d.ecx; c.eflags = d.eflags; } break;
    case 0x33: int33(&c); break;
    case 0x1a: { uint32_t t = host_ticks_ms() * 182 / 10000; SET_CX(&c, t >> 16); SET_DX(&c, t); SET_AL(&c, 0); } break;
    default: LOG("realmode int %02x AX=%04x unhandled", vec, AX(&c)); break;
    }
    r->eax = c.eax; r->ebx = c.ebx; r->ecx = c.ecx; r->edx = c.edx; r->esi = c.esi; r->edi = c.edi;
    r->flags = (uint16_t)c.eflags;
    return 0;
}

/* --------------------------------------------------------------- I/O ports */
static uint8_t dac_wr_idx, dac_rd_idx, dac_comp;
static uint8_t pit_mode, pit_lohi[3]; static uint16_t pit_reload[3];
uint32_t pit_divisor = 65536;

uint32_t port_in(uint16_t port, int size)
{
    perf.veh_port++; perf.ports[port & 1023]++;
    switch (port) {
    case 0x3da: { static uint8_t t; t ^= 0x09; return t; }   /* toggle retrace/display enable */
    case 0x3c9: { uint8_t v = video.pal[dac_rd_idx][dac_comp]; if (++dac_comp == 3) { dac_comp = 0; dac_rd_idx++; } return v; }
    case 0x60: return kbd_port60();
    case 0x61: return 0;
    case 0x64: return 0x1c;
    case 0x201: return 0xff;      /* no joystick for now */
    case 0x21: case 0xa1: return 0;
    }
    if (port >= 0x220 && port < 0x240) return sb_in(port);
    if (rt.trace) LOG("in  %04x (size %d)", port, size);
    return size == 1 ? 0xff : 0xffffffffu;
}

void port_out(uint16_t port, uint32_t val, int size)
{
    perf.veh_port++; perf.ports[port & 1023]++;
    switch (port) {
    case 0x3c8: dac_wr_idx = val; dac_comp = 0; return;
    case 0x3c7: dac_rd_idx = val; dac_comp = 0; return;
    case 0x3c9: video.pal[dac_wr_idx][dac_comp] = val & 63; if (++dac_comp == 3) { dac_comp = 0; dac_wr_idx++; } video.pal_changed = 1; return;
    case 0x20: case 0xa0: case 0x21: case 0xa1: return;
    case 0x60: kbd_push_scancode(0xfa); return;      /* keyboard command/data byte: ACK */
    case 0x64: return;
    case 0x43: pit_mode = val; pit_lohi[(val >> 6) & 3] = 0; return;
    case 0x40: case 0x41: case 0x42: {
        int ch = port - 0x40;
        if (!pit_lohi[ch]) { pit_reload[ch] = (pit_reload[ch] & 0xff00) | (val & 0xff); pit_lohi[ch] = 1; }
        else { pit_reload[ch] = (pit_reload[ch] & 0xff) | ((val & 0xff) << 8); pit_lohi[ch] = 0;
            if (ch == 0) { pit_divisor = pit_reload[0] ? pit_reload[0] : 65536; LOG("PIT ch0 -> %u Hz", 1193182 / pit_divisor); } }
        return; }
    case 0x3c4: case 0x3c5: case 0x3ce: case 0x3cf: case 0x3d4: case 0x3d5: case 0x3c0: case 0x3c2: return;
    }
    if (port >= 0x220 && port < 0x240) { sb_out(port, val); return; }
    if (rt.trace) LOG("out %04x <- %x (size %d)", port, val, size);
}
