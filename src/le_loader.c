/* Linear Executable (LE) loader for DOS/4GW Watcom executables.
 * Loads objects at a caller-chosen linear base and applies internal fixups. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }

int le_load(const char *path, uint32_t new_base, LEImage *img, void *(*map)(uint32_t lin, uint32_t size))
{
#ifdef _WIN64
    /* the 3Dfx program's data is built in (s2_3dfx_data.c) */
    extern const unsigned s2_3dfx_size; extern const unsigned long long s2_3dfx_image[];
    long sz = (long)s2_3dfx_size; uint8_t *d = malloc(sz); if (!d) return -1; memcpy(d, s2_3dfx_image, sz); path = "S2_3DFX (built in)";
#else
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("le: cannot open %s", path); return -1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(sz);
    if (fread(d, 1, sz, f) != (size_t)sz) { fclose(f); free(d); return -1; }
    fclose(f);
#endif

    uint32_t o = rd32(d + 0x3c);
    if (o + 2 > (uint32_t)sz || memcmp(d + o, "LE", 2)) {
        /* DOS/4GW stub: search the bound executable */
        o = 0;
        for (long i = 0; i + 4 < sz; i++) if (!memcmp(d + i, "LE\0\0", 4)) { o = i; break; }
        if (!o) { LOG("le: no LE header"); free(d); return -1; }
    }
    const uint8_t *h = d + o;
    uint32_t npages = rd32(h + 0x14), eip_obj = rd32(h + 0x18), eip = rd32(h + 0x1c);
    uint32_t esp_obj = rd32(h + 0x20), esp = rd32(h + 0x24), pgsz = rd32(h + 0x28), lastpg = rd32(h + 0x2c);
    uint32_t objtab = rd32(h + 0x40), nobj = rd32(h + 0x44), pgmap = rd32(h + 0x48);
    uint32_t fpt = rd32(h + 0x68), frt = rd32(h + 0x6c), datapages = rd32(h + 0x80);

    if (nobj > LE_MAX_OBJ) { free(d); return -1; }
    img->nobj = nobj;
    uint32_t orig_lo = 0xffffffff;
    for (uint32_t i = 0; i < nobj; i++) {
        const uint8_t *e = h + objtab + i * 24;
        img->obj[i].vsize = rd32(e); img->obj[i].orig_base = rd32(e + 4);
        img->obj[i].flags = rd32(e + 8); img->obj[i].pi = rd32(e + 12); img->obj[i].pc = rd32(e + 16);
        if (img->obj[i].orig_base < orig_lo) orig_lo = img->obj[i].orig_base;
    }
    uint32_t hi = 0;
    for (uint32_t i = 0; i < nobj; i++) {
        img->obj[i].base = new_base + (img->obj[i].orig_base - orig_lo);
        uint32_t end = img->obj[i].base + ((img->obj[i].vsize + 0xfff) & ~0xfffu);
        if (end > hi) hi = end;
    }
    img->lo = new_base; img->hi = hi;
    uint8_t *mem = map(new_base, hi - new_base);
    if (!mem) { free(d); return -1; }
    memset(mem, 0, hi - new_base);

    for (uint32_t i = 0; i < nobj; i++) {
        for (uint32_t k = 0; k < img->obj[i].pc; k++) {
            uint32_t pn = img->obj[i].pi + k;
            const uint8_t *ent = h + pgmap + (pn - 1) * 4;
            uint32_t idx = ent[0] << 16 | ent[1] << 8 | ent[2];
            uint32_t start = datapages + (idx - 1) * pgsz;
            uint32_t size = (idx == npages) ? lastpg : pgsz;
            memcpy(mem + (img->obj[i].base - new_base) + k * pgsz, d + start, size);
        }
    }

    /* fixups */
    uint32_t nfix = 0;
    for (uint32_t i = 0; i < nobj; i++) {
        for (uint32_t k = 0; k < img->obj[i].pc; k++) {
            uint32_t pn = img->obj[i].pi + k;
            uint32_t a = rd32(h + fpt + (pn - 1) * 4), b = rd32(h + fpt + pn * 4);
            const uint8_t *q = h + frt + a, *e = h + frt + b;
            uint32_t pagebase = img->obj[i].base + k * pgsz;
            while (q < e) {
                uint8_t src = q[0], flg = q[1]; q += 2;
                int cnt = 1; int16_t single = 0;
                if (src & 0x20) cnt = *q++; else { single = (int16_t)rd16(q); q += 2; }
                if ((flg & 3) != 0) { LOG("le: import fixup unsupported"); free(d); return -1; }
                uint32_t tobj; if (flg & 0x40) { tobj = rd16(q); q += 2; } else tobj = *q++;
                uint32_t toff = 0;
                if ((src & 0xf) != 2) { if (flg & 0x10) { toff = rd32(q); q += 4; } else { toff = rd16(q); q += 2; } }
                uint32_t val = img->obj[tobj - 1].base + toff;
                for (int j = 0; j < cnt; j++) {
                    int16_t so = (src & 0x20) ? (int16_t)rd16(q + 2 * j) : single;
                    uint32_t at = pagebase + so;
                    uint8_t *p = mem + (at - new_base);
                    switch (src & 0xf) {
                    case 7: memcpy(p, &val, 4); break;                       /* 32-bit offset */
                    case 8: { uint32_t r = val - (at + 4); memcpy(p, &r, 4); } break; /* self-rel */
                    case 5: { uint16_t v = val; memcpy(p, &v, 2); } break;   /* 16-bit offset */
                    case 2: { uint16_t v = SEL_FLAT_DS; memcpy(p, &v, 2); } break; /* selector */
                    case 3: case 6: break;                                  /* far ptrs: unused in flat code */
                    }
                    nfix++;
                }
                if (src & 0x20) q += 2 * cnt;
            }
        }
    }
    img->entry = img->obj[eip_obj - 1].base + eip;
    img->stack = img->obj[esp_obj - 1].base + esp;
    LOG("le: %s loaded at %08x-%08x, %u objects, %u fixups, entry %08x, stack %08x",
        path, img->lo, img->hi, nobj, nfix, img->entry, img->stack);
    free(d);
    return 0;
}
