/* Glide 2.x import binding.
 * The game resolves every Glide entry point by name through the DOS/4GW DLL
 * API. Those two loader functions are patched to call the runtime, and each
 * name resolves to a 32-bit thunk "INT F3h ; RET n" that lands in glide.c. */
#include "runtime.h"
#include "glide.h"
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>

#define THUNK_GLIDE (THUNK_BASE + 0x1000)
#define MAX_GLIDE_FN 160

static const GlideFn *bound[MAX_GLIDE_FN];
static int nbound;
uint64_t glide_calls[MAX_GLIDE_FN];

void glide_note_argbytes(int i, int n);
static int argbytes(const char *name) { const char *at = strrchr(name, '@'); return at ? atoi(at + 1) : 0; }

/* INT F2h: LoadModule(name) -> handle */
void glide_loadlib(CPU *c)
{
    uint32_t name_lin; memcpy(&name_lin, LIN(c->esp + 4), 4);
    const char *name = (const char *)LIN(name_lin);
    LOG("LoadModule('%s')", name);
    c->eax = strcasecmp(name, "glide2x") ? 0xffff : 1;
}

/* INT F3h at a loader site: GetProcAddress(handle, name, FarPtr *out) */
void glide_getproc(CPU *c)
{
    uint32_t a[3]; memcpy(a, LIN(c->esp + 4), 12);
    const char *name = (const char *)LIN(a[1]);
    const GlideFn *f = glide_lookup(name);
    uint32_t off = 0; uint16_t sel = SEL_FLAT_CS;
    if (f && nbound < MAX_GLIDE_FN) {
        int i = nbound++;
        bound[i] = f;
        off = THUNK_GLIDE + i * 16;
        host_glide_thunk(LIN(off), i, argbytes(name), off);
        glide_note_argbytes(i, argbytes(name));
    } else {
        LOG("GetProcAddress: '%s' not implemented", name);
        sel = 0;
    }
    memcpy(LIN(a[2]), &off, 4); memcpy(LIN(a[2] + 4), &sel, 2);
    c->eax = 0;
}

/* INT F4h from a Glide thunk */
void glide_dispatch(CPU *c)
{
    uint32_t idx = (c->eip - 2 - THUNK_GLIDE) / 16;
    if (idx >= (uint32_t)nbound) { LOG("glide: bad thunk %08x", c->eip); return; }
    glide_calls[idx]++;
    const uint32_t *args = (const uint32_t *)LIN(c->esp + 4);
    if (rt.trace > 1 || (rt.trace && glide_calls[idx] <= 3)) LOG("glide %s(%08x, %08x, %08x, %08x)", bound[idx]->name, args[0], args[1], args[2], args[3]);
    c->eax = bound[idx]->fn(args);
}

int glide_ret_float;
/* direct entry used by hosts that can call into C without a trap */
uint32_t glide_call(uint32_t idx, const uint32_t *args)
{
    if (idx >= (uint32_t)nbound) return 0;
    glide_calls[idx]++;
    glide_ret_float = !strcmp(bound[idx]->name, "_GUFOGTABLEINDEXTOW@4");   /* FxFloat goes back in st(0) */
    return bound[idx]->fn(args);
}

void glide_stats(void)
{
    for (int i = 0; i < nbound; i++) if (glide_calls[i]) LOG("  %-36s %llu", bound[i]->name, (unsigned long long)glide_calls[i]);
}

/* Direct call from recompiled code (rc_runtime.c, live mode): the same as
 * "INT F4h ; RET n" at a thunk, without the exception. Returns 0 if addr is
 * not a bound thunk; else *eax = result, *popn = argument bytes. */
static int argb[MAX_GLIDE_FN];
void glide_note_argbytes(int i, int n) { if (i >= 0 && i < MAX_GLIDE_FN) argb[i] = n; }
int glide_direct(uint32_t addr, uint32_t esp, uint32_t *eax, int *popn)
{
    if (addr < THUNK_GLIDE || ((addr - THUNK_GLIDE) & 15)) return 0;
    uint32_t idx = (addr - THUNK_GLIDE) / 16;
    if (idx >= (uint32_t)nbound) return 0;
    glide_calls[idx]++;
    glide_ret_float = !strcmp(bound[idx]->name, "_GUFOGTABLEINDEXTOW@4");   /* the caller loads st(0) (rc_host_call) */
    *eax = bound[idx]->fn((const uint32_t *)LIN(esp + 4));
    *popn = argb[idx];
    return 1;
}
