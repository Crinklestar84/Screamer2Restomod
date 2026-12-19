/* Low-memory access virtualization.
 * DOS/4GW maps linear 0..1MB, so the original game can dereference NULL
 * pointers (and read the BIOS data area) harmlessly. Windows never lets a
 * process map the first 64 KB. When an instruction faults on such an
 * address, the register forming the address is temporarily rebased onto a
 * 32-bit addressable shadow of low memory, the instruction is single-stepped,
 * and the register is restored. Absolute (disp32-only) references are
 * patched once in the code to point at the shadow directly. */
#include "runtime.h"
#include <string.h>

static uint32_t *regp(CPU *c, int r)
{
    switch (r & 7) { case 0: return &c->eax; case 1: return &c->ecx; case 2: return &c->edx; case 3: return &c->ebx;
                     case 4: return &c->esp; case 5: return &c->ebp; case 6: return &c->esi; default: return &c->edi; }
}

static int has_modrm(const uint8_t *p, int *len)
{
    uint8_t o = p[0];
    *len = 1;
    if (o == 0x0f) {
        uint8_t o2 = p[1]; *len = 2;
        if (o2 <= 0x03 || (o2 >= 0x10 && o2 <= 0x17) || (o2 >= 0x28 && o2 <= 0x2f) || (o2 >= 0x40 && o2 <= 0x4f) ||
            (o2 >= 0x90 && o2 <= 0x9f) || o2 == 0xa3 || o2 == 0xa4 || o2 == 0xa5 || o2 == 0xab || o2 == 0xac || o2 == 0xad ||
            o2 == 0xaf || (o2 >= 0xb0 && o2 <= 0xb7) || (o2 >= 0xba && o2 <= 0xbf) || o2 == 0xc0 || o2 == 0xc1 || o2 == 0xc7) return 1;
        return 0;
    }
    if (o < 0x40) return (o & 7) < 4;
    if (o == 0x62 || o == 0x63 || o == 0x69 || o == 0x6b) return 1;
    if (o >= 0x80 && o <= 0x8f) return 1;
    if (o == 0xc0 || o == 0xc1 || (o >= 0xc4 && o <= 0xc7)) return 1;
    if (o >= 0xd0 && o <= 0xd3) return 1;
    if (o >= 0xd8 && o <= 0xdf) return 1;
    if (o == 0xf6 || o == 0xf7 || o == 0xfe || o == 0xff) return 1;
    return 0;
}

/* Prepare a rebased single step. Returns:
 *  1 = registers adjusted, caller must single-step then call lowmem_finish()
 *  2 = code patched (absolute address), just retry
 *  0 = cannot handle */
static int step_reg = -1, step_keep;
int lowmem_begin(CPU *c)
{
    uint8_t *p = LIN(c->eip);
    int i = 0, opsz = 4;
    while (p[i] == 0x66 || p[i] == 0x67 || p[i] == 0xf2 || p[i] == 0xf3 || p[i] == 0x26 || p[i] == 0x2e ||
           p[i] == 0x36 || p[i] == 0x3e || p[i] == 0x64 || p[i] == 0x65) { if (p[i] == 0x66) opsz = 2; i++; }
    int olen;
    if (!has_modrm(p + i, &olen)) {
        uint8_t o = p[i];
        if (o >= 0xa0 && o <= 0xa3) {           /* mov moffs: patch the absolute address */
            uint32_t a; memcpy(&a, p + i + 1, 4);
            if (a < 0x10000) { a += LOWSHADOW; memcpy(p + i + 1, &a, 4); return 2; }
        }
        if (o == 0xa4 || o == 0xa5 || o == 0xac || o == 0xad) { if (c->esi < 0x10000) { step_reg = 6; step_keep = 0; c->esi += LOWSHADOW; return 1; } }
        if (o == 0xaa || o == 0xab || o == 0xa6 || o == 0xa7 || o == 0xae || o == 0xaf) { if (c->edi < 0x10000) { step_reg = 7; step_keep = 0; c->edi += LOWSHADOW; return 1; } }
        return 0;
    }
    uint8_t *m = p + i + olen;
    int mod = m[0] >> 6, rm = m[0] & 7, reg = (m[0] >> 3) & 7;
    if (mod == 3) return 0;
    int base = -1, index = -1, scale = 0, dispoff = 1;
    if (rm == 4) {
        uint8_t sib = m[1]; scale = sib >> 6; index = (sib >> 3) & 7; base = sib & 7; dispoff = 2;
        if (index == 4) index = -1;
        if (base == 5 && mod == 0) base = -1;
    } else if (rm == 5 && mod == 0) base = -1;
    else base = rm;
    int r = base;
    if (r < 0 && index >= 0 && scale == 0) r = index;
    if (r < 0) {
        if (base < 0 && index < 0 || (base < 0)) {   /* absolute disp32: patch */
            uint32_t a; memcpy(&a, m + dispoff, 4);
            a += LOWSHADOW; memcpy(m + dispoff, &a, 4);
            return 2;
        }
        return 0;
    }
    /* does the instruction overwrite the register we rebase? */
    uint8_t o = p[i];
    int writes_reg = 0;
    if (opsz == 4 && (o == 0x8b || o == 0x03 || o == 0x0b || o == 0x13 || o == 0x1b || o == 0x23 || o == 0x2b || o == 0x33 ||
        (o == 0x0f && (p[i + 1] == 0xb6 || p[i + 1] == 0xb7 || p[i + 1] == 0xbe || p[i + 1] == 0xbf || p[i + 1] == 0xaf))))
        writes_reg = (reg == r);
    if (o == 0x8b && opsz == 4 && reg == r) writes_reg = 1;
    step_reg = r; step_keep = writes_reg;
    *regp(c, r) += LOWSHADOW;
    return 1;
}

void lowmem_finish(CPU *c)
{
    if (step_reg < 0) return;
    if (!step_keep) *regp(c, step_reg) -= LOWSHADOW;
    step_reg = -1;
}
