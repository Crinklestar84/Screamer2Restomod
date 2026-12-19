/* Segment emulation.
 * Neither a 64-bit Linux process nor a WoW64 process lets us install LDT
 * descriptors with arbitrary bases, so loads of DOS/4GW selectors into
 * FS/GS (and ES for some code paths) are virtualized: the load is recorded
 * and the hardware register is left null. Any later access through that
 * register faults, and the faulting instruction is decoded and emulated here
 * with the virtual segment base applied. */
#include "runtime.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define lowmem LIN(LOWSHADOW)            /* linear 0..64K (IVT, BIOS data area) */
uint16_t vseg[6];                 /* virtual selector value per sreg: es cs ss ds fs gs */
enum { S_ES, S_CS, S_SS, S_DS, S_FS, S_GS };

uint32_t sel_base(uint16_t sel);   /* dpmi.c */

static uint8_t *vm(uint32_t lin)
{
    if (lin < 0x10000) return &lowmem[lin];
    return LIN(lin);
}

static uint32_t seg_base(int s)
{
    uint16_t v = vseg[s];
    if (!v || v == SEL_FLAT_DS || v == SEL_FLAT_CS) return 0;
    if (v == 0x40) return 0x400;
    return sel_base(v);
}

static uint32_t *reg32(CPU *c, int r)
{
    switch (r & 7) {
    case 0: return &c->eax; case 1: return &c->ecx; case 2: return &c->edx; case 3: return &c->ebx;
    case 4: return &c->esp; case 5: return &c->ebp; case 6: return &c->esi; default: return &c->edi;
    }
}
static uint32_t get_reg(CPU *c, int r, int sz)
{
    if (sz == 1) { uint32_t v = *reg32(c, r & 3); return (r & 4) ? (v >> 8) & 0xff : v & 0xff; }
    uint32_t v = *reg32(c, r); return sz == 2 ? v & 0xffff : v;
}
static void set_reg(CPU *c, int r, int sz, uint32_t val)
{
    if (sz == 1) { uint32_t *p = reg32(c, r & 3); if (r & 4) *p = (*p & ~0xff00u) | ((val & 0xff) << 8); else *p = (*p & ~0xffu) | (val & 0xff); return; }
    uint32_t *p = reg32(c, r);
    if (sz == 2) *p = (*p & ~0xffffu) | (val & 0xffff); else *p = val;
}
static uint32_t rd(uint32_t lin, int sz) { uint32_t v = 0; memcpy(&v, vm(lin), sz); return v; }
static void wr(uint32_t lin, int sz, uint32_t v) { memcpy(vm(lin), &v, sz); }

/* run an ALU op natively to get exact flags */
static uint32_t alu(int op, uint32_t a, uint32_t b, int sz, uint32_t *flags)
{
    uint32_t f = *flags, r = a;
#define DO(ins, sfx, reg) __asm__ volatile("push %[f]\n\tpopf\n\t" ins sfx " %[b], %[r]\n\tpushf\n\tpop %[f]" \
        : [r] "+r"(reg), [f] "+r"(fq) : [b] "r"(breg) : "cc")
    uintptr_t fq = f;     /* push / popf operand: pointer-sized (32 or 64-bit host) */
    if (sz == 4) { uint32_t reg = a, breg = b;
        switch (op) { case 0: DO("add", "l", reg); break; case 1: DO("or", "l", reg); break; case 2: DO("adc", "l", reg); break; case 3: DO("sbb", "l", reg); break;
                      case 4: DO("and", "l", reg); break; case 5: DO("sub", "l", reg); break; case 6: DO("xor", "l", reg); break; case 7: DO("cmp", "l", reg); break; case 8: DO("test", "l", reg); break; }
        r = (op == 7 || op == 8) ? a : reg; }
    else if (sz == 2) { uint16_t reg = a, breg = b;
        switch (op) { case 0: DO("add", "w", reg); break; case 1: DO("or", "w", reg); break; case 2: DO("adc", "w", reg); break; case 3: DO("sbb", "w", reg); break;
                      case 4: DO("and", "w", reg); break; case 5: DO("sub", "w", reg); break; case 6: DO("xor", "w", reg); break; case 7: DO("cmp", "w", reg); break; case 8: DO("test", "w", reg); break; }
        r = (op == 7 || op == 8) ? a : reg; }
    else { uint8_t reg = a, breg = b;
        switch (op) { case 0: DO("add", "b", reg); break; case 1: DO("or", "b", reg); break; case 2: DO("adc", "b", reg); break; case 3: DO("sbb", "b", reg); break;
                      case 4: DO("and", "b", reg); break; case 5: DO("sub", "b", reg); break; case 6: DO("xor", "b", reg); break; case 7: DO("cmp", "b", reg); break; case 8: DO("test", "b", reg); break; }
        r = (op == 7 || op == 8) ? a : reg; }
#undef DO
    *flags = (*flags & ~0x8d5u) | (fq & 0x8d5u);
    return r;
}

/* Decode ModRM (32-bit addressing). Returns length consumed after the ModRM byte start. */
static int modrm(CPU *c, const uint8_t *p, int seg_override, int *reg, int *is_reg, uint32_t *lin, int *rm_out)
{
    uint8_t m = p[0]; int mod = m >> 6, rm = m & 7; *reg = (m >> 3) & 7; *rm_out = rm;
    int n = 1; uint32_t addr = 0; int seg = S_DS;
    if (mod == 3) { *is_reg = 1; return 1; }
    *is_reg = 0;
    if (rm == 4) {
        uint8_t sib = p[n++]; int ss = sib >> 6, idx = (sib >> 3) & 7, base = sib & 7;
        if (base == 5 && mod == 0) { memcpy(&addr, p + n, 4); n += 4; }
        else { addr = *reg32(c, base); if (base == 4 || base == 5) seg = S_SS; }
        if (idx != 4) addr += *reg32(c, idx) << ss;
    } else if (rm == 5 && mod == 0) { memcpy(&addr, p + n, 4); n += 4; }
    else { addr = *reg32(c, rm); if (rm == 5) seg = S_SS; }
    if (mod == 1) { addr += (int8_t)p[n]; n += 1; }
    else if (mod == 2) { int32_t d; memcpy(&d, p + n, 4); addr += d; n += 4; }
    if (seg_override >= 0) seg = seg_override;
    *lin = addr + seg_base(seg);
    return n;
}

/* Try to emulate the instruction at c->eip. Returns 1 if handled. */
int seg_emulate(CPU *c)
{
    const uint8_t *p = LIN(c->eip);
    int i = 0, opsz = 4, seg = -1;
    for (;; i++) {
        uint8_t b = p[i];
        if (b == 0x66) opsz = 2;
        else if (b == 0x26) seg = S_ES; else if (b == 0x2e) seg = S_CS; else if (b == 0x36) seg = S_SS;
        else if (b == 0x3e) seg = S_DS; else if (b == 0x64) seg = S_FS; else if (b == 0x65) seg = S_GS;
        else if (b == 0xf3 || b == 0xf2) { }
        else break;
    }
    uint8_t op = p[i++];
    int reg, isreg, rm; uint32_t lin = 0;

    /* segment register loads: mov sreg, r/m16 ; pop sreg */
    if (op == 0x8e) {
        int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm);
        uint16_t v = isreg ? get_reg(c, rm, 2) : rd(lin, 2);
        if (reg == S_FS || reg == S_GS || reg == S_ES || reg == S_DS) {
            vseg[reg] = v;
            { static int dbg = -1, n_dbg; static uint32_t seen[64][3]; if (dbg < 0) dbg = getenv("S2SEGDBG") != 0;
              if (dbg && v != SEL_FLAT_DS && v) { uint32_t b = sel_base(v); int k; for (k = 0; k < n_dbg; k++) if (seen[k][0] == c->eip && seen[k][1] == v && seen[k][2] == b) break;
                if (k == n_dbg && n_dbg < 64) { seen[n_dbg][0] = c->eip; seen[n_dbg][1] = v; seen[n_dbg][2] = b; n_dbg++; LOG("segload eip %08x sreg %d sel %04x base %08x", c->eip, reg, v, b); } } }
            /* flat selectors can be loaded for real */
            c->eip += i + n;
            return (v == SEL_FLAT_DS || v == SEL_FLAT_CS || v == 0) ? 2 : 1;
        }
        return 0;
    }
    if (op == 0x0f && (p[i] == 0xa1 || p[i] == 0xa9)) {   /* pop fs / pop gs */
        int r = p[i] == 0xa1 ? S_FS : S_GS;
        vseg[r] = rd(c->esp, 2); c->esp += 4; c->eip += i + 1; return 1;
    }
    if (op == 0x07 || op == 0x1f) {                       /* pop es / pop ds */
        int r = op == 0x07 ? S_ES : S_DS;
        vseg[r] = rd(c->esp, 2); c->esp += 4; c->eip += i; return 1;
    }

    int sz = (op & 1) ? opsz : 1;
    switch (op) {
    case 0x88: case 0x89: case 0x8a: case 0x8b: {
        int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm); if (isreg) return 0;
        if (op <= 0x89) wr(lin, sz, get_reg(c, reg, sz)); else set_reg(c, reg, sz, rd(lin, sz));
        c->eip += i + n; return 1; }
    case 0xc6: case 0xc7: {
        int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm); if (isreg) return 0;
        uint32_t imm = 0; memcpy(&imm, p + i + n, sz); wr(lin, sz, imm);
        c->eip += i + n + sz; return 1; }
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        uint32_t off; memcpy(&off, p + i, 4);
        lin = off + seg_base(seg >= 0 ? seg : S_DS);
        if (op <= 0xa1) set_reg(c, 0, sz, rd(lin, sz)); else wr(lin, sz, get_reg(c, 0, sz));
        c->eip += i + 4; return 1; }
    case 0x00: case 0x01: case 0x02: case 0x03: case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x28: case 0x29: case 0x2a: case 0x2b:
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x38: case 0x39: case 0x3a: case 0x3b:
    case 0x84: case 0x85: {
        int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm); if (isreg) return 0;
        int aop = (op >= 0x84) ? 8 : (op >> 3); int dir = (op & 2) && op < 0x84;
        uint32_t m = rd(lin, sz), r = get_reg(c, reg, sz);
        if (dir) { uint32_t res = alu(aop, r, m, sz, &c->eflags); if (aop != 7) set_reg(c, reg, sz, res); }
        else { uint32_t res = alu(aop, m, r, sz, &c->eflags); if (aop != 7 && aop != 8) wr(lin, sz, res); }
        c->eip += i + n; return 1; }
    case 0x80: case 0x81: case 0x83: {
        int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm); if (isreg) return 0;
        int isz = (op == 0x81) ? sz : 1; uint32_t imm = 0; memcpy(&imm, p + i + n, isz);
        if (op == 0x83) imm = (uint32_t)(int32_t)(int8_t)imm;
        uint32_t res = alu(reg, rd(lin, sz), imm, sz, &c->eflags);
        if (reg != 7) wr(lin, sz, res);
        c->eip += i + n + isz; return 1; }
    case 0xf6: case 0xf7: {
        int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm); if (isreg || reg != 0) return 0;
        uint32_t imm = 0; memcpy(&imm, p + i + n, sz);
        alu(8, rd(lin, sz), imm, sz, &c->eflags);
        c->eip += i + n + sz; return 1; }
    case 0xfe: case 0xff: {
        int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm); if (isreg) return 0;
        if (reg == 0 || reg == 1) {
            uint32_t cf = c->eflags & CF;
            uint32_t res = alu(reg == 0 ? 0 : 5, rd(lin, sz), 1, sz, &c->eflags);
            c->eflags = (c->eflags & ~CF) | cf; wr(lin, sz, res);
            c->eip += i + n; return 1; }
        if (op == 0xff && reg == 6) { c->esp -= 4; wr(c->esp, 4, rd(lin, 4)); c->eip += i + n; return 1; }
        return 0; }
    case 0x0f: {
        uint8_t op2 = p[i++];
        if (op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf) {
            int n = modrm(c, p + i, seg, &reg, &isreg, &lin, &rm); if (isreg) return 0;
            int msz = (op2 & 1) ? 2 : 1; uint32_t v = rd(lin, msz);
            if (op2 >= 0xbe) v = msz == 1 ? (uint32_t)(int32_t)(int8_t)v : (uint32_t)(int32_t)(int16_t)v;
            set_reg(c, reg, opsz, v); c->eip += i + n; return 1; }
        return 0; }
    }
    return 0;
}

/* push of a segment register whose value is virtual */
int seg_push_virtual(CPU *c)
{
    const uint8_t *p = LIN(c->eip);
    if (p[0] == 0x0f && (p[1] == 0xa0 || p[1] == 0xa8)) { /* push fs/gs: executes natively */ }
    return 0;
}

/* decode a ModRM memory operand (flat), used by hosts to emulate far jumps */
int decode_mem_operand(CPU *c, const uint8_t *p, uint32_t *lin, int *len)
{
    int reg, isreg, rm;
    int n = modrm(c, p, -1, &reg, &isreg, lin, &rm);
    if (isreg) return 0;
    *lin -= seg_base(S_DS) - 0;   /* flat: ignore virtual DS base */
    *len = n;
    return 1;
}

/* base of the virtual segment register s (0 = es ... 5 = gs), for the generated code */
uint32_t seg_vbase(int s) { return seg_base(s); }
