/* s2rc: static recompiler for S2_3DFX.EXE -> C (one C function per guest function).
 * Own table decoder (lengths for the whole one/two-byte opcode map), function
 * discovery (recursive descent from the entry + fixups, like recomp_scan),
 * per-function CFG, C emission with lazy flags + backward flags liveness.
 * Step 2: whole integer ISA used by the game (shifts/rotates, mul/div, movzx,
 * setcc, string ops + rep, adc/sbb, parity, bt, bsf, shld, pushf/popf...),
 * self-modifying-code sites (patched imm/disp read from guest memory), and
 * rejection of functions overlapping code decoded at another alignment.
 * Step 3: x87 runs on the real FPU (original instruction bytes, memory operand
 * through esi/rsi: bit-exact, the x87 stack stays in hardware), and direct
 * calls between generated functions (emitted in call order).
 * Step 4: jump tables (switch on the loaded target; table size from the
 * `cmp idx, N / ja` bound check), indirect call / jmp through a dispatcher
 * (rc_dispatch: runtime address -> generated function, misses logged), direct
 * tail jumps, jcc whose opcode the game patches (read at run time), and the
 * lazy-binding slots at LE f064c.. (`call e1acc` rewritten into `jmp target`).
 * Functions starting with 12 printable bytes are rejected (text decoded as code).
 * Step 5: each function checks rc_off_<le> at entry (run the original code instead);
 * live mode (S2RCSWAP, rc_runtime.c) runs the C versions in the game.
 * Step 6: unsupported non-branching instructions run natively (rc_native, the VEH
 * emulates them), retf / iretd are returns, calls to functions not emitted go to the
 * original code; functions loading DS / SS (or ES with string ops) are not emitted.
 * A function is emitted when all its instructions are supported and every
 * function it calls (directly or by tail jump) is emitted.
 * Debug: env S2RCWHY=1 lists the SMC references and indirect-jmp stops;
 * env S2RCX87=1 prints the x87 opcode inventory.
 *
 * Decoder: own decoder rather than Zydis: no third-party code, structured
 * operands with the LE fixup of each displacement / immediate attached, and
 * the game only uses ~164 mnemonics. `--check` cross-checks every decoded
 * length against the LLVM disassembler.
 *
 * Generated code model (see src/rc_runtime.h): guest registers in C locals,
 * guest memory through RD32/WR32(addr) (G + addr later in the 64-bit build),
 * relocated constants as RA(le_address), guest stack in guest memory.
 *
 * Build (x64 host tool, needs LLVM for Windows for --check):
 *   clang -O2 -D_CRT_SECURE_NO_WARNINGS tools\s2rc.c -o build_win\s2rc.exe -L"%ProgramFiles%\LLVM\lib" -lLLVM-C
 * Run:  build_win\s2rc.exe <S2_3DFX.EXE> src\rc_gen.c [--check] [--list] [--who <S2N log of an S2RCNX run>]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "../src/patch_funcs.h"

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }

/* ------------------------------------------------------------------ LE image (LE addresses) */
typedef struct { uint32_t base, vsize, flags, pi, pc; } Obj;
static Obj obj[16]; static int nobj;
static uint8_t *mem; static uint8_t *pristine_mem;   /* image before the patch_funcs.h stubs (find_smc) */ static uint32_t lo, hi, entry;
static uint8_t *fix_at; static uint32_t *fix_val;
static uint8_t *is_insn, *is_func, *is_table, *ovl;   /* ovl: a branch / pointer targets the middle of a decoded instruction */
static int code_obj(uint32_t a) { for (int i = 0; i < nobj; i++) if ((obj[i].flags & 4) && a >= obj[i].base && a < obj[i].base + obj[i].vsize) return i; return -1; }
static int in_img(uint32_t a) { return a >= lo && a < hi; }
#define I(a) ((a) - lo)
static int fixed(uint32_t a) { return in_img(a) && fix_at[I(a)]; }

static int load(const char *path)
{
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(sz); if (fread(d, 1, sz, f) != (size_t)sz) return -1; fclose(f);
    uint32_t o = 0; for (long i = 0; i + 4 < sz; i++) if (!memcmp(d + i, "LE\0\0", 4)) { o = i; break; }
    const uint8_t *h = d + o;
    uint32_t npages = rd32(h + 0x14), eip_obj = rd32(h + 0x18), eip = rd32(h + 0x1c), pgsz = rd32(h + 0x28), lastpg = rd32(h + 0x2c);
    uint32_t objtab = rd32(h + 0x40), pgmap = rd32(h + 0x48), fpt = rd32(h + 0x68), frt = rd32(h + 0x6c), datapages = rd32(h + 0x80);
    nobj = rd32(h + 0x44); lo = 0xffffffff; hi = 0;
    for (int i = 0; i < nobj; i++) {
        const uint8_t *e = h + objtab + i * 24;
        obj[i].vsize = rd32(e); obj[i].base = rd32(e + 4); obj[i].flags = rd32(e + 8); obj[i].pi = rd32(e + 12); obj[i].pc = rd32(e + 16);
        if (obj[i].base < lo) lo = obj[i].base;
        uint32_t end = obj[i].base + ((obj[i].vsize + 0xfff) & ~0xfffu); if (end > hi) hi = end;
    }
    size_t n = hi - lo;
    mem = calloc(n + 32, 1); fix_at = calloc(n, 1); fix_val = calloc(n, 4); is_insn = calloc(n, 1); is_func = calloc(n, 1); is_table = calloc(n, 1); ovl = calloc(n, 1);
    for (int i = 0; i < nobj; i++) for (uint32_t k = 0; k < obj[i].pc; k++) {
        const uint8_t *ent = h + pgmap + (obj[i].pi + k - 1) * 4;
        uint32_t idx = ent[0] << 16 | ent[1] << 8 | ent[2];
        memcpy(mem + I(obj[i].base) + k * pgsz, d + datapages + (idx - 1) * pgsz, idx == npages ? lastpg : pgsz);
    }
    for (int i = 0; i < nobj; i++) for (uint32_t k = 0; k < obj[i].pc; k++) {
        uint32_t pn = obj[i].pi + k, a = rd32(h + fpt + (pn - 1) * 4), b = rd32(h + fpt + pn * 4);
        const uint8_t *q = h + frt + a, *e = h + frt + b;
        uint32_t pagebase = obj[i].base + k * pgsz;
        while (q < e) {
            uint8_t src = q[0], flg = q[1]; q += 2;
            int cnt = 1; int16_t single = 0;
            if (src & 0x20) cnt = *q++; else { single = (int16_t)rd16(q); q += 2; }
            if (flg & 3) return -1;
            uint32_t tobj; if (flg & 0x40) { tobj = rd16(q); q += 2; } else tobj = *q++;
            uint32_t toff = 0;
            if ((src & 0xf) != 2) { if (flg & 0x10) { toff = rd32(q); q += 4; } else { toff = rd16(q); q += 2; } }
            uint32_t val = obj[tobj - 1].base + toff;
            for (int j = 0; j < cnt; j++) {
                int16_t so = (src & 0x20) ? (int16_t)rd16(q + 2 * j) : single;
                uint32_t at = pagebase + so;
                if (!in_img(at)) continue;
                uint8_t *p = mem + I(at);
                if ((src & 0xf) == 7) { memcpy(p, &val, 4); fix_at[I(at)] = 1; fix_val[I(at)] = val; }
                else if ((src & 0xf) == 8) { uint32_t r = val - (at + 4); memcpy(p, &r, 4); }
                else if ((src & 0xf) == 5) { uint16_t v = (uint16_t)val; memcpy(p, &v, 2); }
            }
            if (src & 0x20) q += 2 * cnt;
        }
    }
    entry = obj[eip_obj - 1].base + eip;
    free(d);
    return 0;
}

/* ------------------------------------------------------------------ decoder */
enum { K_NONE, K_REG, K_MEM, K_IMM };
typedef struct { uint8_t k, sz, fix, a16; uint8_t sb; int8_t reg, base, index; uint8_t scale, nb; uint32_t disp, imm, at; } Op;   /* sb: 1 fs, 2 gs base folded in (renderer, step 7c) */   /* at/nb: address and size of the disp / imm bytes */
enum { M_OTHER, M_ADD, M_OR, M_ADC, M_SBB, M_AND, M_SUB, M_XOR, M_CMP, M_TEST, M_MOV, M_LEA, M_INC, M_DEC,
       M_PUSH, M_POP, M_JCC, M_JMP, M_CALL, M_RET, M_NOP,
       M_SHIFT, M_NOT, M_NEG, M_MUL, M_IMUL1, M_DIV, M_IDIV, M_IMUL, M_MOVZX, M_MOVSX, M_SETCC, M_XCHG, M_CWDE, M_CDQ,
       M_STR, M_LEAVE, M_ENTER, M_FLAGOP, M_LAHF, M_SAHF, M_PUSHF, M_POPF, M_PUSHA, M_POPA, M_BT, M_BSF, M_BSR,
       M_SHLD, M_SHRD, M_BSWAP, M_LOOP, M_XLAT, M_FPU, M_ICALL, M_IJMP, M_NATIVE, M_SEGLD, M_HOSTINT, M_TRAP };
static const char *mname[] = { "other", "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp", "test", "mov", "lea", "inc", "dec",
                               "push", "pop", "jcc", "jmp", "call", "ret", "nop",
                               "shift", "not", "neg", "mul", "imul1", "div", "idiv", "imul", "movzx", "movsx", "setcc", "xchg", "cwde", "cdq",
                               "str", "leave", "enter", "flagop", "lahf", "sahf", "pushf", "popf", "pusha", "popa", "bt", "bsf", "bsr",
                               "shld", "shrd", "bswap", "loop", "xlat", "fpu", "icall", "ijmp", "native", "segld", "hostint", "trap" };
enum { F_SEQ, F_JCC, F_JMP, F_CALL, F_RET, F_STOP, F_ICALL, F_IJMP };
/* special branches (Insn.kind): tail jump to a function, jump table, other indirect jmp (dispatcher),
 * jcc whose opcode the game patches, call / jmp rel32 the game patches (lazy-binding slots) */
enum { KD_NONE, KD_TAIL, KD_JTAB, KD_DISP, KD_DYNJCC, KD_DYNCALL };
typedef struct {
    uint32_t a, tgt; int len, m, sz, flow, cond, seg, rep, nop_;  /* m == M_OTHER: length/flow known, semantics not supported */
    uint16_t retn; uint8_t op0, op1, sub, o16, kind; Op o[3];   /* sub: reg field (shift kind, bt kind...) */
    int ntab;                                                    /* KD_JTAB: entries */
} Insn;

static int parse_modrm(const uint8_t *p, uint32_t at, int a16, int sz, Op *rm, int *reg)
{
    uint8_t m = p[0]; int mod = m >> 6, rmf = m & 7, n = 1, d32 = 0;
    *reg = (m >> 3) & 7;
    if (mod == 3) { rm->k = K_REG; rm->sz = sz; rm->reg = rmf; return 1; }
    rm->k = K_MEM; rm->sz = sz; rm->base = -1; rm->index = -1; rm->scale = 1; rm->disp = 0;
    if (a16) { rm->a16 = 1; if (mod == 0 && rmf == 6) n += 2; else if (mod == 1) n += 1; else if (mod == 2) n += 2; return n; }
    if (rmf == 4) {
        uint8_t s = p[n++]; int idx = (s >> 3) & 7, b = s & 7;
        if (idx != 4) { rm->index = idx; rm->scale = 1 << (s >> 6); }
        if (b == 5 && mod == 0) d32 = 1; else rm->base = b;
    } else if (rmf == 5 && mod == 0) d32 = 1;
    else rm->base = rmf;
    if (mod == 1) { rm->disp = (uint32_t)(int8_t)p[n]; rm->at = at + n; rm->nb = 1; n += 1; }
    else if (mod == 2 || d32) { rm->disp = rd32(p + n); rm->fix = fixed(at + n); rm->at = at + n; rm->nb = 4; n += 4; }
    return n;
}
static uint32_t szmask(int sz) { return sz == 1 ? 0xff : sz == 2 ? 0xffff : 0xffffffffu; }
static void set_imm(Op *o, const uint8_t *p, uint32_t at, int bytes, int sz)
{
    o->k = K_IMM; o->sz = sz; o->at = at; o->nb = bytes;
    if (bytes == 1) o->imm = (uint32_t)(int8_t)p[0] & szmask(sz);
    else if (bytes == 2) o->imm = rd16(p);
    else { o->imm = rd32(p); o->fix = fixed(at); }
}
static void set_reg(Op *o, int r, int sz) { o->k = K_REG; o->reg = r; o->sz = sz; }

/* x87: the generated code runs each x87 instruction on the real FPU (its
 * original bytes; a memory operand is addressed through esi / rsi, which
 * has the same encoding in 32 and 64-bit code). Returns the size of the
 * memory operand (negative: written), 0 for a register form, 99 = invalid.
 * d->sub = opcode - 0xd8, d->op1 = modrm byte. */
static int fpu_mem(const Insn *d)
{
    static const int sz[8][8] = {                       /* > 0 read, < 0 written, 99 invalid */
        { 4, 4, 4, 4, 4, 4, 4, 4 },                     /* d8 m32fp */
        { 4, 99, -4, -4, 28, 2, -28, -2 },              /* d9 fld fst fstp fldenv fldcw fnstenv fnstcw */
        { 4, 4, 4, 4, 4, 4, 4, 4 },                     /* da m32int */
        { 4, -4, -4, -4, 99, 10, 99, -10 },             /* db fild fisttp fist fistp fld80 fstp80 */
        { 8, 8, 8, 8, 8, 8, 8, 8 },                     /* dc m64fp */
        { 8, -8, -8, -8, 108, 99, -108, -2 },           /* dd fld fisttp fst fstp frstor fnsave fnstsw */
        { 2, 2, 2, 2, 2, 2, 2, 2 },                     /* de m16int */
        { 2, -2, -2, -2, 10, 8, -10, -8 },              /* df fild fisttp fist fistp fbld fild64 fbstp fistp64 */
    };
    if (d->op1 >= 0xc0) return 0;
    return sz[d->sub][(d->op1 >> 3) & 7];
}

/* returns the length, 0 if undecodable */
/* Renderer FS:/GS: accesses (see apply_seg_patches in src/patches.c): the 3D pipeline addresses two
 * static vertex arrays through selectors based at LE 6aa00 (FS) and 6a9f8 (GS). The generated code folds
 * those bases into the address, and the selector loads become no-ops (the patch NOPs them too). */
#define SEG_FS_BASE_VA 0x6aa00
#define SEG_GS_BASE_VA 0x6a9f8
static int segfold_va(uint32_t a) { return (a >= 0x7a000 && a < 0x7d600) || (a >= 0xcb000 && a < 0xd8000); }
static int segnop_va(uint32_t a) { return a == 0x7c740 || a == 0x7c746 || a == 0x7c436; }
/* host hooks: the generated code calls rc_hook(c, id) before the instruction at LE a, in place of the
 * code patches.c splices in there (src/rc_runtime.c rc_hook): 1 / 2 subpix vertex log after the projected
 * store at 7c559 / 7c65d, 3 controller (pad_controls) before the epilogue of 3a0a0 */
/* SOS timer IRQ (handler dde21, LIFO stack switch, C): its callback leaves through de068, which
 * restores the interrupted registers from the IRQ stack and chains to the previous IRQ 0 handler.
 * Generated code: setjmp around the callback call (SOS_CALL), de068 = rc_de068 (longjmp), the handler
 * then runs its own epilogue from SOS_RESUME with esp = [SOS_SAVED_ESP] and chains at its iretd. */
#define SOS_CALL 0xdde75
#define SOS_RESUME 0xdde7b
#define SOS_IRET 0xdde92
#define SOS_EXIT 0xde068
#define SOS_SAVED_ESP "0x135a6a"
static const struct { uint32_t a; int id; } host_hooks[] = { { 0x7c55b, 1 }, { 0x7c65f, 2 }, { 0x3a276, 3 } };
static int decode(uint32_t a, Insn *d)
{
    memset(d, 0, sizeof *d); d->a = a;
    if (code_obj(a) < 0) return 0;
    const uint8_t *p = mem + I(a); int n = 0, o16 = 0, a16 = 0, reg;
    for (;; n++) {
        uint8_t b = p[n];
        if (n > 5) return 0;
        if (b == 0x66) o16 = 1; else if (b == 0x67) a16 = 1; else if (b == 0xf3 || b == 0xf2) d->rep = b; else if (b == 0xf0) ;
        else if (b == 0x26 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x64 || b == 0x65) d->seg = b; else break;
    }
    int osz = o16 ? 2 : 4, iz = o16 ? 2 : 4, mo = a16 ? 2 : 4;
    uint8_t op = p[n++]; d->op0 = op; d->sz = osz; d->o16 = o16;
#define AT (a + n)
#define RM(sz) (n += parse_modrm(p + n, AT, a16, (sz), &d->o[0], &reg))
#define IMM(i, bytes, sz) (set_imm(&d->o[i], p + n, AT, (bytes), (sz)), n += (bytes))
#define REGRM(rsz, msz) (RM(msz), d->o[1] = d->o[0], set_reg(&d->o[0], reg, (rsz)))
    if (op < 0x40 && (op & 7) < 6 && op != 0x0f) {
        static const int g[8] = { M_ADD, M_OR, M_ADC, M_SBB, M_AND, M_SUB, M_XOR, M_CMP };
        d->m = g[op >> 3];
        switch (op & 7) {
        case 0: RM(1); set_reg(&d->o[1], reg, 1); d->sz = 1; break;
        case 1: RM(osz); set_reg(&d->o[1], reg, osz); break;
        case 2: RM(1); d->o[1] = d->o[0]; set_reg(&d->o[0], reg, 1); d->sz = 1; break;
        case 3: RM(osz); d->o[1] = d->o[0]; set_reg(&d->o[0], reg, osz); break;
        case 4: set_reg(&d->o[0], 0, 1); IMM(1, 1, 1); d->sz = 1; break;
        case 5: set_reg(&d->o[0], 0, osz); IMM(1, iz, osz); break;
        }
    } else if (op < 0x40 && op != 0x0f) {
        /* 06/07/0e/16/17/1e/1f push/pop seg, 27/2f/37/3f daa/das/aaa/aas (prefixes handled above) */
    } else if (op >= 0x40 && op <= 0x4f) { d->m = op < 0x48 ? M_INC : M_DEC; set_reg(&d->o[0], op & 7, osz); }
    else if (op >= 0x50 && op <= 0x57) { d->m = M_PUSH; set_reg(&d->o[0], op & 7, osz); }
    else if (op >= 0x58 && op <= 0x5f) { d->m = M_POP; set_reg(&d->o[0], op & 7, osz); }
    else if (op >= 0x70 && op <= 0x7f) { d->m = M_JCC; d->flow = F_JCC; d->cond = op & 15; d->tgt = a + n + 1 + (int8_t)p[n]; n += 1; }
    else if (op >= 0x91 && op <= 0x97) { d->m = M_XCHG; set_reg(&d->o[0], 0, osz); set_reg(&d->o[1], op & 7, osz); }
    else if (op >= 0xb0 && op <= 0xb7) { d->m = M_MOV; d->sz = 1; set_reg(&d->o[0], op & 7, 1); IMM(1, 1, 1); }
    else if (op >= 0xb8 && op <= 0xbf) { d->m = M_MOV; set_reg(&d->o[0], op & 7, osz); IMM(1, iz, osz); }
    else if (op >= 0xd8 && op <= 0xdf) { d->op1 = p[n]; d->sub = op - 0xd8; RM(4); if (fpu_mem(d) != 99 && !o16) d->m = M_FPU; }   /* x87 */
    else switch (op) {
    case 0x60: d->m = M_PUSHA; break;
    case 0x61: d->m = M_POPA; break;
    case 0x6c: case 0x6d: case 0x6e: case 0x6f: break;
    case 0x62: case 0x63: RM(osz); break;
    case 0x68: d->m = M_PUSH; IMM(0, iz, osz); break;
    case 0x6a: d->m = M_PUSH; IMM(0, 1, osz); break;
    case 0x69: REGRM(osz, osz); IMM(2, iz, osz); d->m = M_IMUL; break;
    case 0x6b: REGRM(osz, osz); IMM(2, 1, osz); d->m = M_IMUL; break;
    case 0x80: case 0x82: case 0x81: case 0x83: {
        static const int g[8] = { M_ADD, M_OR, M_ADC, M_SBB, M_AND, M_SUB, M_XOR, M_CMP };
        int s = (op & 1) ? osz : 1; RM(s); d->m = g[reg]; d->sz = s;
        IMM(1, op == 0x81 ? iz : 1, s); break; }
    case 0x84: RM(1); set_reg(&d->o[1], reg, 1); d->m = M_TEST; d->sz = 1; break;
    case 0x85: RM(osz); set_reg(&d->o[1], reg, osz); d->m = M_TEST; break;
    case 0x86: case 0x87: { int s = op & 1 ? osz : 1; RM(s); set_reg(&d->o[1], reg, s); d->m = M_XCHG; d->sz = s; break; }
    case 0x88: RM(1); set_reg(&d->o[1], reg, 1); d->m = M_MOV; d->sz = 1; break;
    case 0x89: RM(osz); set_reg(&d->o[1], reg, osz); d->m = M_MOV; break;
    case 0x8a: RM(1); d->o[1] = d->o[0]; set_reg(&d->o[0], reg, 1); d->m = M_MOV; d->sz = 1; break;
    case 0x8b: RM(osz); d->o[1] = d->o[0]; set_reg(&d->o[0], reg, osz); d->m = M_MOV; break;
    case 0x8c: case 0x8e: RM(2); break;                     /* mov sreg */
    case 0x8d: RM(osz); d->o[1] = d->o[0]; set_reg(&d->o[0], reg, osz); if (d->o[1].k == K_MEM) d->m = M_LEA; break;
    case 0x8f: RM(osz); if (reg == 0) d->m = M_POP; break;
    case 0x90: if (!d->rep) d->m = M_NOP; break;
    case 0x98: d->m = M_CWDE; break;
    case 0x99: d->m = M_CDQ; break;
    case 0x9b: d->m = M_NOP; break;                       /* fwait */
    case 0x9c: d->m = M_PUSHF; break;
    case 0x9d: d->m = M_POPF; break;
    case 0x9e: d->m = M_SAHF; break;
    case 0x9f: d->m = M_LAHF; break;
    case 0x9a: n += 2 + iz; break;                           /* call far ptr16:32 */
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        int s = op & 1 ? osz : 1; Op *m = &d->o[op < 0xa2 ? 1 : 0], *r = &d->o[op < 0xa2 ? 0 : 1];
        set_reg(r, 0, s); m->k = K_MEM; m->sz = s; m->base = m->index = -1; m->scale = 1;
        if (mo == 4) { m->disp = rd32(p + n); m->fix = fixed(AT); m->at = AT; m->nb = 4; } else m->a16 = 1;
        n += mo; d->m = M_MOV; d->sz = s; break; }
    case 0xa4: case 0xa5: case 0xa6: case 0xa7: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
        d->m = a16 ? M_OTHER : M_STR; d->sz = op & 1 ? osz : 1; break;
    case 0xa8: d->m = M_TEST; d->sz = 1; set_reg(&d->o[0], 0, 1); IMM(1, 1, 1); break;
    case 0xa9: d->m = M_TEST; set_reg(&d->o[0], 0, osz); IMM(1, iz, osz); break;
    case 0xc0: case 0xc1: { int s = op & 1 ? osz : 1; RM(s); d->sub = reg; IMM(1, 1, 1); d->m = M_SHIFT; d->sz = s; break; }
    case 0xc2: d->m = M_RET; d->flow = F_RET; d->retn = rd16(p + n); n += 2; break;
    case 0xc3: d->m = M_RET; d->flow = F_RET; break;
    case 0xc4: case 0xc5: RM(osz); break;
    case 0xc6: RM(1); if (reg == 0) { d->m = M_MOV; d->sz = 1; } IMM(1, 1, 1); break;
    case 0xc7: RM(osz); if (reg == 0) d->m = M_MOV; IMM(1, iz, osz); break;
    case 0xc8: d->retn = rd16(p + n); d->sub = p[n + 2]; n += 3; if (!d->sub && !o16) d->m = M_ENTER; break;
    case 0xc9: if (!o16) d->m = M_LEAVE; break;
    case 0xca: n += 2; d->flow = F_STOP; break;
    case 0xcb: case 0xcf: d->flow = F_STOP; break;
    case 0xcc: d->m = M_TRAP; d->flow = F_STOP; break;   /* int3: debug break / error path (rc_trap) */
    case 0xce: break;
    case 0xcd: n += 1; break;
    case 0xd0: case 0xd1: case 0xd2: case 0xd3: { int s = op & 1 ? osz : 1; RM(s); d->sub = reg; d->m = M_SHIFT; d->sz = s;
        if (op < 0xd2) { d->o[1].k = K_IMM; d->o[1].sz = 1; d->o[1].imm = 1; } else set_reg(&d->o[1], 1, 1);
        break; }
    case 0xd4: case 0xd5: n += 1; break;
    case 0xd6: break;
    case 0xd7: if (!a16) d->m = M_XLAT; break;
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: d->flow = F_JCC; if (!a16) d->m = M_LOOP; d->sub = op & 3; d->tgt = a + n + 1 + (int8_t)p[n]; n += 1; break;
    case 0xe4: case 0xe5: case 0xe6: case 0xe7: n += 1; break;
    case 0xe8: d->m = M_CALL; d->flow = F_CALL; if (o16) return 0; d->tgt = a + n + 4 + rd32(p + n); n += 4; break;
    case 0xe9: d->m = M_JMP; d->flow = F_JMP; if (o16) return 0; d->tgt = a + n + 4 + rd32(p + n); n += 4; break;
    case 0xea: n += 2 + iz; d->flow = F_STOP; break;
    case 0xeb: d->m = M_JMP; d->flow = F_JMP; d->tgt = a + n + 1 + (int8_t)p[n]; n += 1; break;
    case 0xec: case 0xed: case 0xee: case 0xef: break;
    case 0xf1: case 0xf4: case 0xfa: case 0xfb: break;
    case 0xf5: case 0xf8: case 0xf9: case 0xfc: case 0xfd: d->m = M_FLAGOP; d->sub = op; break;
    case 0xf6: case 0xf7: {
        int s = op & 1 ? osz : 1; RM(s);
        d->sz = s;
        if (reg < 2) { d->m = M_TEST; IMM(1, s == 1 ? 1 : iz, s); }
        else { static const int g[8] = { 0, 0, M_NOT, M_NEG, M_MUL, M_IMUL1, M_DIV, M_IDIV }; d->m = g[reg]; }
        break; }
    case 0xfe: RM(1); if (reg == 0) d->m = M_INC; else if (reg == 1) d->m = M_DEC; else return 0; d->sz = 1; break;
    case 0xff: RM(osz);
        switch (reg) {
        case 0: d->m = M_INC; break;
        case 1: d->m = M_DEC; break;
        case 2: d->flow = F_ICALL; if (!o16) d->m = M_ICALL; break;
        case 3: break;                                       /* call far [m] */
        case 4: d->flow = F_IJMP; if (!o16) d->m = M_IJMP; break;
        case 5: d->flow = F_STOP; break;                     /* jmp far [m] */
        case 6: d->m = M_PUSH; break;
        default: return 0;
        }
        break;
    case 0x0f: {
        uint8_t o2 = p[n++]; d->op1 = o2;
        if (o2 >= 0x80 && o2 <= 0x8f) { d->m = M_JCC; d->flow = F_JCC; d->cond = o2 & 15; if (o16) return 0; d->tgt = a + n + 4 + rd32(p + n); n += 4; }
        else if (o2 >= 0x90 && o2 <= 0x9f) { RM(1); d->m = M_SETCC; d->cond = o2 & 15; d->sz = 1; }
        else if (o2 >= 0xc8 && o2 <= 0xcf) { set_reg(&d->o[0], o2 & 7, osz); if (!o16) d->m = M_BSWAP; }
        else switch (o2) {
        case 0x00: case 0x01: case 0x02: case 0x03: case 0x20: case 0x21: case 0x22: case 0x23:
        case 0xb0: case 0xb1: case 0xb2: case 0xb4: case 0xb5: case 0xc0: case 0xc1: RM(osz); break;
        case 0xa3: case 0xab: case 0xb3: case 0xbb: RM(osz); set_reg(&d->o[1], reg, osz); d->m = M_BT; d->sub = (o2 >> 3) & 3; break;
        case 0xba: RM(osz); IMM(1, 1, 1); if (reg >= 4) { d->m = M_BT; d->sub = reg & 3; } break;
        case 0xbc: case 0xbd: REGRM(osz, osz); d->m = o2 == 0xbc ? M_BSF : M_BSR; break;
        case 0xaf: REGRM(osz, osz); d->m = M_IMUL; break;
        case 0xb6: case 0xbe: REGRM(osz, 1); d->m = o2 == 0xb6 ? M_MOVZX : M_MOVSX; break;
        case 0xb7: case 0xbf: REGRM(osz, 2); d->m = o2 == 0xb7 ? M_MOVZX : M_MOVSX; break;
        case 0xa4: case 0xac: RM(osz); set_reg(&d->o[1], reg, osz); IMM(2, 1, 1); if (!o16) d->m = o2 == 0xa4 ? M_SHLD : M_SHRD; break;
        case 0xa5: case 0xad: RM(osz); set_reg(&d->o[1], reg, osz); set_reg(&d->o[2], 1, 1); if (!o16) d->m = o2 == 0xa5 ? M_SHLD : M_SHRD; break;
        case 0x06: case 0x08: case 0x09: case 0x0b: case 0x31: case 0xa0: case 0xa1: case 0xa2: case 0xa8: case 0xa9: break;
        default: return 0;
        }
        break; }
    default: return 0;
    }
#undef RM
#undef IMM
#undef REGRM
    d->len = n;
    if (n > 15) return 0;
    /* operands the step-1 emitter does not handle */
    if (d->m != M_OTHER) for (int i = 0; i < 3; i++) if (d->o[i].k == K_MEM && d->o[i].a16) d->m = M_OTHER;
    if ((d->seg == 0x64 || d->seg == 0x65) && segfold_va(d->a) && d->m != M_OTHER && d->m != M_STR && d->m != M_LEA && d->m != M_JCC && d->m != M_JMP && d->m != M_CALL && d->m != M_RET) {
        for (int i = 0; i < 3; i++) if (d->o[i].k == K_MEM) d->o[i].sb = d->seg == 0x64 ? 1 : 2;
        d->seg = 0;
    }
    if (segnop_va(d->a)) d->m = M_NOP;
    /* step 7d: other es: / fs: / gs: operands: + the base of the game's selector (rc_sbase, software model) */
    if (d->m != M_OTHER && d->m != M_JCC && d->m != M_JMP && d->m != M_CALL && d->m != M_RET && (d->seg == 0x64 || d->seg == 0x65 || (d->seg == 0x26 && d->m != M_STR))) {
        if (getenv("S2RCNATSEG")) d->m = M_OTHER;
        else { if (d->m != M_LEA) for (int i = 0; i < 3; i++) if (d->o[i].k == K_MEM) d->o[i].sb = d->seg == 0x26 ? 4 : d->seg == 0x64 ? 5 : 6;
               d->seg = 0; }
    }
    if (d->m != M_OTHER && d->m != M_NOP && d->m != M_STR && d->rep) d->m = M_OTHER;
    return n;
}

/* ------------------------------------------------------------------ discovery (same passes as recomp_scan) */
static uint32_t *work; static int nwork, capwork;
/* addresses that are data, not code (a pointer or fixup leads there): c0e8b, 2 bytes after the DS selector
 * word at c0e89 (read by `mov ds, cs:[c0e89]`); decoding it overlapped the real code at c0e8c */
static int not_code(uint32_t a) { return a == 0xc0e8b; }
static void push(uint32_t a) { if (code_obj(a) < 0 || is_insn[I(a)] == 1 || not_code(a)) return; if (nwork == capwork) { capwork = capwork ? capwork * 2 : 4096; work = realloc(work, capwork * 4); } work[nwork++] = a; }
static int n_insn, n_bad;
static void trace(uint32_t a)
{
    Insn d;
    while (code_obj(a) >= 0) {
        uint32_t ix = I(a);
        if (is_insn[ix] == 2) ovl[ix] = 1;
        if (is_insn[ix]) return;
        if (mem[ix] == 0 && mem[ix + 1] == 0) return;
        if (!decode(a, &d)) { n_bad++; return; }
        is_insn[ix] = 1; for (int k = 1; k < d.len; k++) if (!is_insn[ix + k]) is_insn[ix + k] = 2;
        n_insn++;
        for (int k = 0; k + 4 <= d.len; k++) if (fix_at[ix + k]) {     /* immediates pointing into code: code pointers */
            uint32_t v = fix_val[ix + k]; int is_disp = 0;
            for (int i = 0; i < 2; i++) if (d.o[i].k == K_MEM && d.o[i].fix && d.o[i].disp == v) is_disp = 1;
            if (!is_disp && d.m != M_OTHER && code_obj(v) >= 0 && !is_insn[I(v)]) { is_func[I(v)] = 1; push(v); }
        }
        switch (d.flow) {
        case F_RET: case F_STOP: return;
        case F_CALL: if (code_obj(d.tgt) >= 0) { is_func[I(d.tgt)] = 1; push(d.tgt); } break;
        case F_JMP: a = d.tgt; continue;
        case F_JCC: push(d.tgt); break;
        case F_IJMP: {
            Op *m = &d.o[0];
            if (m->k == K_MEM && m->base < 0 && m->index >= 0 && m->scale == 4 && m->fix) {
                uint32_t tab = m->disp;
                for (int ne = 0; in_img(tab + 4 * ne) && fix_at[I(tab + 4 * ne)] && code_obj(fix_val[I(tab + 4 * ne)]) >= 0; ne++) {
                    for (int k = 0; k < 4; k++) is_table[I(tab + 4 * ne) + k] = 1;
                    push(fix_val[I(tab + 4 * ne)]);
                }
            }
            return; }
        }
        a += d.len;
    }
}
static void discover(void)
{
    is_func[I(entry)] = 1; push(entry);
    /* `int N; ret` thunk table at ca5c2 (3 bytes each), reached by the computed `push; ret` of ca51c (int86 helpers) */
    for (int k = 0; k < 0xf0; k++) { uint32_t t = 0xca5c2 + 3 * k; if (in_img(t + 2) && mem[I(t)] == 0xcd && mem[I(t) + 1] == k && mem[I(t) + 2] == 0xc3) { is_func[I(t)] = 1; push(t); } }
    while (nwork) trace(work[--nwork]);
    for (uint32_t a = lo; a < hi; a++) if (fix_at[I(a)] && code_obj(fix_val[I(a)]) >= 0 && code_obj(a) < 0) {
        uint32_t t = fix_val[I(a)]; if (!is_insn[I(t)]) is_func[I(t)] = 1; push(t);
    }
    while (nwork) trace(work[--nwork]);
    for (int round = 0; round < 20; round++) {
        int added = 0;
        for (uint32_t a = lo; a < hi; a++) if (fix_at[I(a)] && code_obj(a) >= 0 && !is_insn[I(a)] && !is_table[I(a)]) {
            uint32_t t = fix_val[I(a)];
            if (code_obj(t) >= 0 && !is_insn[I(t)] && !(mem[I(t)] == 0 && mem[I(t) + 1] == 0) && !not_code(t)) { is_func[I(t)] = 1; push(t); added++; }
        }
        while (nwork) trace(work[--nwork]);
        if (!added) break;
    }
}

/* ------------------------------------------------------------------ self-modifying code
 * smc[] marks code bytes the game overwrites. Found statically (any absolute
 * memory operand that points inside a decoded instruction), plus the sites
 * written through registers seen by the S2SMC detector (HANDOFF.md). A patched
 * immediate / displacement is read from guest memory by the generated code;
 * a function with a patched opcode is not translated. */
static uint8_t *smc;
static const struct { uint32_t a; int n; } smc_extra[] = {
    { 0xcc044, 2 }, { 0xcfe24, 2 }, { 0xd0684, 2 }, { 0xd1fa6, 2 }, { 0xd20fb, 2 }, { 0xd4254, 2 }, { 0xd7320, 2 },   /* cmp bx, 399 */
    { 0x7c078, 4 },                                   /* imm 0xAAAAAAAB, written by 7bd07 */
    { 0x7c7f3, 1 }, { 0xf0719, 1 },                   /* opcodes: jl, call -> jmp */
    { 0x7babc, 4 }, { 0x7bac8, 4 },                   /* search box x, written only by the host (patches.c apply_far) */
};
static int n_smc_sites;
static int decode(uint32_t a, Insn *d);
static void find_smc(void)
{
    smc = calloc(hi - lo, 1);
    Insn d;
    for (uint32_t a = lo; a < hi; a++) if (is_insn[I(a)] == 1 && decode(a, &d)) {
        for (int i = 0; i < 3; i++) {
            const Op *o = &d.o[i];
            if (o->k != K_MEM || !o->fix || o->base >= 0 || o->index >= 0) continue;
            int hit = 0;
            for (int k = 0; k < o->sz; k++) if (code_obj(o->disp + k) >= 0 && is_insn[I(o->disp + k)]) { smc[I(o->disp + k)] = 1; hit = 1; }
            if (hit) { n_smc_sites++; if (getenv("S2RCWHY")) printf("smc: %08x writes/reads code at %08x\n", a, o->disp); }
        }
    }
    /* lazy-binding slot table: every `call 0xe1acc` slot is rewritten into `jmp <target>` by e1acc (writes at e1b44 / e1b4a) */
    for (uint32_t a = lo; a < hi; a++) if (is_insn[I(a)] == 1 && mem[I(a)] == 0xe8 && decode(a, &d) && d.tgt == 0xe1acc) for (int k = 0; k < 5; k++) smc[I(a + k)] = 1;
    for (size_t i = 0; i < sizeof smc_extra / sizeof *smc_extra; i++) for (int k = 0; k < smc_extra[i].n; k++) smc[I(smc_extra[i].a + k)] = 1;
    /* code replaced by the stubs of patch_funcs.h: the host replacement does what the original did,
     * including writes into code (the far-plane routine 849d4 rewrites the distance immediates at
     * 7bac4, 7c110, 7c1fa...). Decode the original bytes linearly up to the first ret and mark every
     * absolute store into a code object, which discovery no longer sees behind the stub. */
    if (pristine_mem) {
        uint8_t *cur = mem; mem = pristine_mem;
        for (size_t i = 0; i < sizeof func_patches / sizeof func_patches[0]; i++) {
            uint32_t a = func_patches[i].va;
            for (int q = 0; q < 200 && decode(a, &d); q++, a += d.len) {
                if (d.m == M_MOV && d.o[0].k == K_MEM && d.o[0].base < 0 && d.o[0].index < 0 && code_obj(d.o[0].disp) >= 0) {
                    for (int k = 0; k < d.o[0].sz; k++) smc[I(d.o[0].disp + k)] = 1;
                    if (getenv("S2RCWHY")) printf("smc: stub %s: store into code at %08x\n", func_patches[i].what, d.o[0].disp);
                }
                if (d.flow == F_RET || d.flow == F_STOP) break;
            }
        }
        mem = cur;
    }
}
static int is_smc(uint32_t a, int n) { for (int k = 0; k < n; k++) if (smc[I(a + k)]) return 1; return 0; }
static int insn_smc_ok(const Insn *d)        /* every patched byte is an imm / disp we read from memory */
{
    if (d->kind == KD_DYNJCC || d->kind == KD_DYNCALL) return 1;           /* read from memory at run time */
    if ((d->m == M_SHIFT || d->m == M_BT || d->m == M_SHLD || d->m == M_SHRD || d->m == M_ENTER || d->m == M_RET) && is_smc(d->a, d->len)) return 0;
    for (int k = 0; k < d->len; k++) if (smc[I(d->a + k)]) {
        int cov = 0;
        for (int i = 0; i < 3; i++) if ((d->o[i].k == K_IMM || d->o[i].k == K_MEM) && d->o[i].nb && d->a + k >= d->o[i].at && d->a + k < d->o[i].at + d->o[i].nb) cov = 1;
        if (!cov) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ --check: lengths against LLVM */
typedef void *LLVMDisasmContextRef;
LLVMDisasmContextRef LLVMCreateDisasm(const char *, void *, int, void *, void *);
size_t LLVMDisasmInstruction(LLVMDisasmContextRef, uint8_t *, uint64_t, uint64_t, char *, size_t);
void LLVMInitializeX86TargetInfo(void), LLVMInitializeX86TargetMC(void), LLVMInitializeX86Disassembler(void);
int LLVMSetDisasmOptions(LLVMDisasmContextRef, uint64_t);
#ifdef S2RC_NO_LLVM   /* build for the installer (-DS2RC_NO_LLVM, no LLVM library): --check / --dis refuse to run */
void LLVMInitializeX86TargetInfo(void) { printf("s2rc built without LLVM: --check / --dis are not available\n"); exit(1); }
void LLVMInitializeX86TargetMC(void) {}
void LLVMInitializeX86Disassembler(void) {}
LLVMDisasmContextRef LLVMCreateDisasm(const char *t, void *a, int b, void *c, void *d) { (void)t; (void)a; (void)b; (void)c; (void)d; return 0; }
size_t LLVMDisasmInstruction(LLVMDisasmContextRef dc, uint8_t *p, uint64_t n, uint64_t a, char *s, size_t sz) { (void)dc; (void)p; (void)n; (void)a; (void)s; (void)sz; return 0; }
int LLVMSetDisasmOptions(LLVMDisasmContextRef dc, uint64_t o) { (void)dc; (void)o; return 0; }
#endif
static void check_lengths(void)
{
    LLVMInitializeX86TargetInfo(); LLVMInitializeX86TargetMC(); LLVMInitializeX86Disassembler();
    LLVMDisasmContextRef dc = LLVMCreateDisasm("i386-unknown-unknown", NULL, 0, NULL, NULL);
    char txt[256]; int n = 0, bad = 0; Insn d;
    for (uint32_t a = lo; a < hi; a++) if (is_insn[I(a)] == 1) {
        decode(a, &d);
        size_t l = LLVMDisasmInstruction(dc, mem + I(a), 16, a, txt, sizeof txt);
        n++;
        if ((int)l != d.len) { if (bad++ < 20) printf("  length mismatch at %08x: ours %d llvm %d %s\n", a, d.len, (int)l, txt); }
    }
    printf("check: %d instructions, %d length mismatches with LLVM\n", n, bad);
}

/* ------------------------------------------------------------------ functions */
typedef struct { uint32_t a; int leaf, ok, ninsn, why_op; uint32_t span_lo, span_hi; int hooklen; Insn *ins; int fpu, st, segds, seges, esstr; } Func;   /* st: 1 emitted, -1 not */
static Func *g_fs; static int g_nf;
static Func *callee(uint32_t a) { int l = 0, h = g_nf - 1; while (l <= h) { int m = (l + h) / 2; if (g_fs[m].a == a) return &g_fs[m]; if (g_fs[m].a < a) l = m + 1; else h = m - 1; } return NULL; }
static int cmp_insn(const void *x, const void *y) { uint32_t a = ((const Insn *)x)->a, b = ((const Insn *)y)->a; return a < b ? -1 : a > b; }
static int unsup_hist[512];

/* number of entries of the jump table used by the jmp `d`: from the Watcom
 * bound check `cmp idx, N-1 / ja default` right before it, else the run of
 * relocated code pointers */
static int jtab_len(const Insn *d, const Insn *v, int n)
{
    const Op *m = &d->o[0];
    for (int j = 0; j < n; j++) if (v[j].m == M_JCC && v[j].cond == 7 && v[j].a + v[j].len == d->a)
        for (int k = 0; k < n; k++) if (v[k].m == M_CMP && v[k].a + v[k].len == v[j].a && v[k].o[0].k == K_REG && v[k].o[0].sz == 4
                                        && v[k].o[0].reg == m->index && v[k].o[1].k == K_IMM && v[k].o[1].imm < 4096)
            return v[k].o[1].imm + 1;
    int ne = 0;
    while (ne < 4096 && in_img(m->disp + 4 * ne) && fix_at[I(m->disp + 4 * ne)] && code_obj(fix_val[I(m->disp + 4 * ne)]) >= 0) ne++;
    return ne;
}

/* step 6: an unsupported instruction that does not branch (int, in/out, cli/sti, segment register
 * loads / stores, fs: gs: es: memory operands, lsl...) runs natively: a copy of it, followed by a jmp
 * back into C, is executed with the guest registers (rc_native); the exception handler emulates it
 * exactly as for the original code, and the hardware segment registers are those of the game */
static int native_ok(const Insn *d)
{
    if (d->op0 == 0xcc || d->op0 == 0xce || d->op0 == 0xf1 || d->op0 == 0xd6) return 0;   /* int3 / into / icebp / salc */
    if (d->op0 == 0x0f && d->op1 == 0x01) { const uint8_t *b = mem + I(d->a); int q = 0; while (b[q] != 0x0f) q++; int r = (b[q + 2] >> 3) & 7;
        if ((r == 0 || r == 1 || r == 4) && (b[q + 2] >> 6) != 3) return d->len <= 15 && !is_smc(d->a, d->len); }   /* sgdt / sidt / smsw m: user-mode readable */
    if (d->op0 == 0x0f && (d->op1 == 0x0b || d->op1 == 0x00 || d->op1 == 0x01 || (d->op1 >= 0x20 && d->op1 <= 0x23))) return 0;
    return d->len <= 15 && !is_smc(d->a, d->len);
}

/* collects the instructions of the function at f->a (intra-procedural flow) */
static void collect(Func *f)
{
    int cap = 64, n = 0; Insn *v = malloc(cap * sizeof *v);
    uint32_t *wl = malloc(4096 * 4); int nw = 0; wl[nw++] = f->a;
    uint8_t *seen = calloc(hi - lo, 1);
    f->ok = 1; f->leaf = 1; f->why_op = -1;
    while (nw) {
        uint32_t a = wl[--nw];
        for (;;) {
            if (code_obj(a) < 0) { f->ok = 0; break; }
            if (seen[I(a)]) break;
            Insn d; if (!decode(a, &d)) { f->ok = 0; break; }
            seen[I(a)] = 1;
            for (int k = 1; k < d.len; k++) if (ovl[I(a) + k]) f->ok = 0;   /* overlaps code reached at another alignment */
            /* self-modifying branches: patched jcc opcode, patched call / jmp rel32 (lazy-binding slots) */
            if (is_smc(a, d.len)) {
                if (d.m == M_JCC && d.op0 >= 0x70 && d.op0 <= 0x7f && !is_smc(a + 1, 1)) d.kind = KD_DYNJCC;
                else if ((d.op0 == 0xe8 || d.op0 == 0xe9) && !d.o16) d.kind = KD_DYNCALL;
            }
            if (d.flow == F_JMP && d.kind != KD_DYNCALL && d.tgt != f->a && code_obj(d.tgt) >= 0 && is_func[I(d.tgt)]) d.kind = KD_TAIL;
            if (d.flow == F_IJMP && d.m == M_IJMP) {
                const Op *m = &d.o[0];
                if (m->k == K_MEM && m->base < 0 && m->index >= 0 && m->scale == 4 && m->fix) { d.kind = KD_JTAB; d.ntab = jtab_len(&d, v, n); }
                else d.kind = KD_DISP;
            }
            if ((d.op0 == 0xca || d.op0 == 0xcb || d.op0 == 0xcf) && !d.o16 && !d.rep && !is_smc(a, d.len)) {
                d.m = M_RET; d.flow = F_RET; d.sub = d.op0 == 0xcf ? 2 : 1; d.retn = d.op0 == 0xca ? rd16(mem + I(a + d.len - 2)) : 0;
            }
            if (d.m == M_OTHER && d.flow == F_SEQ && native_ok(&d)) d.m = M_NATIVE;
            if (d.op0 == 0xcd && mem[I(a) + d.len - 1] >= 0xf2 && d.len == 2 && !is_smc(a, 2)) d.m = M_HOSTINT;   /* host call (patched stubs, patch_funcs.h) */
            {   /* segment loads. DS: the generated code addresses memory flat, as the original code does under
                 * this runtime (a DOS/4GW selector load is virtualized by segemu.c and leaves the hardware DS
                 * flat), so pop ds / mov ds / lds become M_SEGLD (rc_segld records the selector and logs a
                 * non-flat base). SS loads switch stacks (IRQ exit paths): those functions stay original
                 * code. String instructions in a function that loads ES check ES at run time (RC_ESCHK). */
                int q = 0; const uint8_t *b = mem + I(a);
                while (q < 4 && (b[q] == 0x66 || b[q] == 0x67 || b[q] == 0xf2 || b[q] == 0xf3 || b[q] == 0xf0 ||
                       b[q] == 0x26 || b[q] == 0x2e || b[q] == 0x36 || b[q] == 0x3e || b[q] == 0x64 || b[q] == 0x65)) q++;
                int o = b[q], r = (b[q + 1] >> 3) & 7;
                int ssld = o == 0x17 || (o == 0x8e && r == 2) || (o == 0x0f && b[q + 1] == 0xb2);
                if (ssld && f->a == 0xde068) f->segds = 1;   /* leaves the IRQ by switching back to the interrupted stack: stays original */
                else if (o == 0x1f || o == 0xc5 || (o == 0x8e && r == 3) || ssld) {
                    int okp = 1; for (int k = 0; k < q; k++) if (b[k] != 0x2e && b[k] != 0x3e && b[k] != 0x36 && b[k] != 0x26 && !(b[k] == 0x66 && o == 0x8e)) okp = 0;   /* o16 is ignored by mov sreg */
                    if (okp && d.flow == F_SEQ && !is_smc(a, d.len) && (o != 0xc5 || (b[q + 1] >> 6) != 3) && !(o == 0x0f && (b[q + 2] >> 6) == 3)) d.m = M_SEGLD;
                    else { f->segds = 1; if (getenv("S2RCWHY")) printf("segld rejected at %08x in %08x\n", a, f->a); }
                }
                if (o == 0x07 || o == 0xc4 || (o == 0x8e && r == 0)) f->seges = 1;
                if (d.m == M_STR && d.op0 != 0xac && d.op0 != 0xad) f->esstr = 1;   /* all but lods use ES:EDI */
            }
            if (n == cap) { cap *= 2; v = realloc(v, cap * sizeof *v); }
            v[n++] = d;
            if (n > 20000) { f->ok = 0; break; }
            if (d.m == M_OTHER) { f->ok = 0; f->why_op = d.op0 == 0x0f ? 0x100 | d.op1 : d.op0; if (getenv("S2RCWHY") && d.op0 == 0xff) printf("why ff at %08x fn %08x flow %d\n", d.a, f->a, d.flow); }
            if (d.flow == F_CALL || d.flow == F_ICALL || d.kind) f->leaf = 0;
            if (d.kind == KD_JTAB) {
                for (int e = 0; e < d.ntab; e++) {
                    uint32_t ea = d.o[0].disp + 4 * e;
                    if (!in_img(ea) || !fix_at[I(ea)] || code_obj(fix_val[I(ea)]) < 0) { f->ok = 0; break; }
                    if (nw < 4096) wl[nw++] = fix_val[I(ea)]; else f->ok = 0;
                }
                break;
            }
            if (d.kind == KD_DYNCALL || d.kind == KD_TAIL) break;
            if (d.flow == F_RET || d.flow == F_STOP || d.flow == F_IJMP) break;
            if (d.flow == F_JMP) {
                if (code_obj(d.tgt) < 0) { f->ok = 0; break; }
                a = d.tgt; continue;
            }
            if (d.flow == F_JCC) { if (nw < 4096) wl[nw++] = d.tgt; else f->ok = 0; }
            a += d.len;
        }
    }
    if (f->segds) { f->ok = 0; f->why_op = 0x8e; }
    free(wl); free(seen);
    qsort(v, n, sizeof *v, cmp_insn);
    f->ins = v; f->ninsn = n;
    f->span_lo = n ? v[0].a : f->a; f->span_hi = n ? v[n - 1].a + v[n - 1].len : f->a;
    /* hook: first instructions (whole, non-branching) covering >= 5 bytes (room for a jmp rel32), not a branch target */
    f->hooklen = 0;
    if (n && v[0].a == f->a) {
        int len = 0, k = 0;
        while (len < 5 && k < n && v[k].a == f->a + len && v[k].flow == F_SEQ && v[k].m != M_OTHER && v[k].m != M_NATIVE) len += v[k++].len;
        if (len >= 5 && len <= 16 && !is_smc(f->a, len)) {
            for (int i = 0; i < n; i++) if ((v[i].flow == F_JCC || v[i].flow == F_JMP) && v[i].tgt > f->a && v[i].tgt < f->a + len) len = 0;
            for (int k = 1; k < len; k++) if (is_func[I(f->a + k)]) len = 0;    /* falls into another function: hooks would overlap */
            f->hooklen = len;
        }
    }
}

/* ------------------------------------------------------------------ C emission */
static const char *R32[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
#include <stdarg.h>
static char *ob; static size_t obn, obcap;      /* output buffer (a failed function is rolled back) */
static void P(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int k = vsnprintf(NULL, 0, fmt, ap); va_end(ap);
    if (obn + k + 1 > obcap) { obcap = (obn + k + 1) * 2; ob = realloc(ob, obcap); }
    va_start(ap, fmt); vsnprintf(ob + obn, k + 1, fmt, ap); va_end(ap); obn += k;
}

static void addr_expr(char *s, const Op *o)
{
    char t[128] = ""; int k = 0;
    if (o->base >= 0) k += sprintf(t + k, "%s", R32[o->base]);
    if (o->index >= 0) k += sprintf(t + k, "%s%s", k ? " + " : "", R32[o->index]), k += o->scale > 1 ? sprintf(t + k, " * %d", o->scale) : 0;
    if (o->nb && is_smc(o->at, o->nb)) k += sprintf(t + k, "%s%s(RA(0x%x))", k ? " + " : "", o->nb == 4 ? "RD32" : "rc_sext8", o->at);  /* patched displacement */
    else if (o->fix) k += sprintf(t + k, "%sRA(0x%x)", k ? " + " : "", o->disp);
    else if (o->disp || !k) k += sprintf(t + k, "%s0x%xu", k ? " + " : "", o->disp);
    if (o->sb == 3) k += sprintf(t + k, " + rc_esbase()");   /* es: operand of a DS / SS load */
    else if (o->sb >= 4) k += sprintf(t + k, " + rc_sbase(%d)", o->sb == 4 ? 0 : o->sb - 1);   /* es: / fs: / gs: (0 es, 4 fs, 5 gs) */
    else if (o->sb) k += sprintf(t + k, " + RA(0x%x)", o->sb == 1 ? SEG_FS_BASE_VA : SEG_GS_BASE_VA);   /* folded FS / GS base */
    sprintf(s, "(uint32_t)(%s)", t);
}
static void rd_expr(char *s, const Op *o)
{
    char a[160];
    switch (o->k) {
    case K_REG:
        if (o->sz == 4) sprintf(s, "%s", R32[o->reg]);
        else if (o->sz == 2) sprintf(s, "(uint16_t)%s", R32[o->reg]);
        else if (o->reg < 4) sprintf(s, "(uint8_t)%s", R32[o->reg]);
        else sprintf(s, "(uint8_t)(%s >> 8)", R32[o->reg - 4]);
        break;
    case K_MEM: addr_expr(a, o); sprintf(s, "RD%d(%s)", o->sz * 8, a); break;
    case K_IMM:
        if (o->nb && is_smc(o->at, o->nb)) {                /* patched immediate: current value from guest memory */
            if (o->nb == 1 && o->sz > 1) sprintf(s, "(rc_sext(RD8(RA(0x%x)), 1) & 0x%xu)", o->at, szmask(o->sz));
            else sprintf(s, "RD%d(RA(0x%x))", o->nb * 8, o->at);
        } else if (o->fix) sprintf(s, "RA(0x%x)", o->imm); else sprintf(s, "0x%xu", o->imm);
        break;
    }
}
static void wr_stmt(const Op *o, const char *v)
{
    char a[160];
    if (o->k == K_MEM) { addr_expr(a, o); P("WR%d(%s, %s);", o->sz * 8, a, v); return; }
    const char *r = R32[o->reg & 3 | (o->sz == 1 ? 0 : o->reg & 4)];
    if (o->sz == 4) P("%s = %s;", R32[o->reg], v);
    else if (o->sz == 2) P("%s = (%s & 0xffff0000u) | (uint16_t)(%s);", R32[o->reg], R32[o->reg], v);
    else if (o->reg < 4) P("%s = (%s & ~0xffu) | (uint8_t)(%s);", r, r, v);
    else P("%s = (%s & ~0xff00u) | ((uint32_t)(uint8_t)(%s) << 8);", r, r, v);
}
static int szc(int sz) { return sz == 1 ? 0 : sz == 2 ? 1 : 2; }

/* ---- flags liveness. Bits as in EFLAGS: CF 1, PF 4, ZF 0x40, SF 0x80, OF 0x800 (AF not modelled). */
#define ALLF 0x8c5u
#define RET_LIVE ALLF        /* the test harness compares the flags at return */
static uint32_t cond_use(int cc) { static const uint32_t u[8] = { 0x800, 1, 0x40, 0x41, 0x80, 4, 0x880, 0x8c0 }; return u[cc >> 1]; }
/* use: flags read; kill: flags always written; def: flags possibly written */
static void flag_info(const Insn *d, uint32_t *use, uint32_t *kill, uint32_t *def)
{
    *use = *kill = *def = 0;
    if (d->kind == KD_TAIL || d->kind == KD_DYNCALL || d->kind == KD_DYNJCC) { *use = ALLF; return; }
    switch (d->m) {
    case M_ADD: case M_OR: case M_AND: case M_SUB: case M_XOR: case M_CMP: case M_TEST: case M_NEG:
    case M_MUL: case M_IMUL1: case M_IMUL: case M_DIV: case M_IDIV: case M_BSF: case M_BSR: case M_POPF:
        *kill = *def = ALLF; break;
    case M_ADC: case M_SBB: *use = 1; *kill = *def = ALLF; break;
    case M_INC: case M_DEC: *kill = *def = ALLF & ~1u; break;
    case M_SHIFT: case M_SHLD: case M_SHRD: {
        int rot = d->m == M_SHIFT && d->sub < 4;
        const Op *c = d->m == M_SHIFT ? &d->o[1] : &d->o[2];
        if (d->m == M_SHIFT && (d->sub == 2 || d->sub == 3)) *use = 1;
        *def = rot ? 0x801u : ALLF;
        if (c->k == K_IMM) { if (c->imm & 31) *kill = *def; else *def = 0; }
        break; }
    case M_BT: *kill = *def = 0x885; break;
    case M_SAHF: *kill = *def = 0xc5; break;
    case M_LAHF: *use = 0xc5; break;
    case M_PUSHF: *use = ALLF; break;
    case M_FLAGOP: if (d->sub == 0xf5) *use = 1; if (d->sub == 0xf5 || d->sub == 0xf8 || d->sub == 0xf9) *kill = *def = 1; break;
    case M_STR: if ((d->op0 & ~1) == 0xa6 || (d->op0 & ~1) == 0xae) { *def = ALLF; if (!d->rep) *kill = ALLF; } break;
    case M_JCC: case M_SETCC: *use = cond_use(d->cond); break;
    case M_LOOP: if (d->sub < 2) *use = 0x40; break;
    case M_RET: *use = RET_LIVE; break;
    case M_CALL: case M_ICALL: case M_NATIVE: case M_HOSTINT: *use = ALLF; *kill = *def = ALLF; break;
    case M_IJMP: if (d->kind != KD_JTAB) *use = ALLF; break;
    default: break;
    }
}

static uint32_t LO;                      /* flags live after the instruction being emitted */
static const char *MAT = "rc_mat(fo, fa, fb, fr, fcf)", *CF = "rc_cf(fo, fa, fb, fr, fcf)";
/* flags of an add/sub/logic-like operation (all five defined) */
static void fl_lazy(const char *fo, int sz)
{
    if (LO & ALLF) P(" fo = %s + %d; fa = a_; fb = b_; fr = r_; fu = 0;", fo, szc(sz));
}
/* flags computed eagerly: f_ = status bits, u_ = undefined bits, D = flags the instruction writes */
static void fl_eager(const char *f, const char *u, uint32_t D)
{
    if (!(LO & D)) return;
    if (LO & ~D & ALLF) P(" fr = (%s & ~0x%xu) | ((%s) & 0x%xu);", MAT, D, f, D);
    else P(" fr = (%s) & 0x%xu;", f, D);
    P(" fo = FO_INIT; fu = (fu & ~0x%xu) | ((%s) & 0x%xu);", D, u, D | 0x10);
}
static const char *R16[8] = { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di" };
static void set16(const char *r, const char *v) { P("%s = (%s & 0xffff0000u) | (uint16_t)(%s);", r, r, v); }

static int emit_fpu(const Insn *d);
static Func *g_cur;                      /* function being emitted (direct recursion) */
static Insn *nat; static int nnat, nnat_cap, n_native_calls;     /* native instruction sites (rc_natives[]) */
static void sync_out(void)
{
    P("    c->eax = eax; c->ecx = ecx; c->edx = edx; c->ebx = ebx; c->esp = esp; c->ebp = ebp; c->esi = esi; c->edi = edi;\n");
    P("    c->eflags = (rc_eflags(c->eflags, fo, fa, fb, fr, fcf) & ~(uint32_t)RF_DF) | df; c->fundef = fu;\n");
}
static void sync_in(void)
{
    P("    eax = c->eax; ecx = c->ecx; edx = c->edx; ebx = c->ebx; esp = c->esp; ebp = c->ebp; esi = c->esi; edi = c->edi;\n");
    P("    fo = FO_INIT; fr = c->eflags; fcf = fr & 1; fu = c->fundef; df = fr & RF_DF;");
}
/* special branches; returns -1 if d is not one */
static int emit_kind(Insn *d)
{
    char x[200];
    switch (d->kind) {
    case KD_TAIL: {
        Func *g = callee(d->tgt);
        P("/* tail jump */\n"); sync_out();
        if (g && (g->st == 1 || g == g_cur)) P("    rc_%08x(c); return;", g->a);
        else if (g && (g->st == 0 || g->st == -2)) P("    rc_dispatch(c, RA(0x%x), 0x%x); return;", d->tgt, d->a);   /* emitted later (recursion group): runtime lookup */
        else { P("    rc_off_call(c, RA(0x%x)); return;", d->tgt); n_native_calls++; }
        return 1; }
    case KD_JTAB: {
        addr_expr(x, &d->o[0]);
        P("switch (RD32(%s) - rc_delta) {", x);
        for (int e = 0; e < d->ntab; e++) {
            uint32_t t = fix_val[I(d->o[0].disp + 4 * e)]; int dup = 0;
            for (int q = 0; q < e; q++) if (fix_val[I(d->o[0].disp + 4 * q)] == t) dup = 1;
            if (!dup) P("\n    case 0x%x: goto L_%x;", t, t);
        }
        P("\n    default: rc_miss(RD32(%s), 0x%x); return;\n    }", x, d->a);
        return 1; }
    case KD_DISP:                                       /* jmp r/m32 (not a table): tail call through the dispatcher */
        rd_expr(x, &d->o[0]);
        P("{ uint32_t t_ = %s;\n", x); sync_out(); P("    rc_dispatch(c, t_, 0x%x); return; }", d->a);
        return 1;
    case KD_DYNJCC:                                     /* the game rewrites this jcc's opcode */
        P("{ uint32_t op_ = RD8(RA(0x%x)); if (op_ == 0xeb) goto L_%x; if (op_ - 0x70u > 15) { rc_miss(op_, 0x%x); return; } if (rc_cond(op_ & 15, fo, fa, fb, fr, fcf)) goto L_%x; }",
          d->a, d->tgt, d->a, d->tgt);
        return 1;
    case KD_DYNCALL:                                    /* lazy-binding slot: `jmp target` once patched */
        P("{ uint32_t op_ = RD8(RA(0x%x)), t_ = RA(0x%x) + RD32(RA(0x%x));\n", d->a, d->a + 5, d->a + 1);
        P("    if (op_ == 0xe8 && rc_live && !(rc_chk & 1)) { esp -= 4; WR32(esp, RA(0x%x));\n", d->a + 5); sync_out();
        /* `call binder` (e1acc): the binder pops the slot address, rewrites the slot into `jmp target` and
         * jumps there; the target returns to our caller. C binder if emitted, else the original code. */
        P("    { RcFn fn_ = rc_lookup(t_); if (fn_) fn_(c); else rc_guest_call(c, t_, esp + 4); } return; }\n");
        P("    if (op_ != 0xe9) { rc_miss(t_, 0x%x); return; }\n", d->a);
        sync_out(); P("    rc_dispatch(c, t_, 0x%x); return; }", d->a);
        return 1;
    }
    if (d->m == M_ICALL) {
        rd_expr(x, &d->o[0]);
        P("{ uint32_t t_ = %s; esp -= 4; WR32(esp, RA(0x%x));\n", x, d->a + d->len);
        sync_out(); P("    rc_dispatch(c, t_, 0x%x); if (rc_fault) return;\n", d->a);
        P("    RC_RETCHK(0x%x, 0x%x);\n", d->a + d->len, d->a); sync_in(); P(" }");
        return 1;
    }
    return -1;
}

static int emit_insn(Func *f, Insn *d)
{
    char x[200], y[200], z[200], a[200];
    int sz = d->sz; uint32_t m = szmask(sz), msb = sz == 1 ? 0x80 : sz == 2 ? 0x8000 : 0x80000000u;
    (void)f; (void)R16;
    { int r = emit_kind(d); if (r >= 0) return r; }
    switch (d->m) {
    case M_NOP: P(";"); break;
    case M_MOV: rd_expr(x, &d->o[1]); wr_stmt(&d->o[0], x); break;
    case M_LEA: addr_expr(x, &d->o[1]); wr_stmt(&d->o[0], x); break;
    case M_ADD: case M_SUB: case M_CMP: case M_AND: case M_OR: case M_XOR: case M_TEST: {
        rd_expr(x, &d->o[0]); rd_expr(y, &d->o[1]);
        if (d->a == 0x519ba && d->m == M_CMP) strcpy(y, "rc_wait_ticks(c, esp)");   /* frame wait: ticks per frame set at run time (patches.c), fluid display frames drawn while waiting (rc_runtime.c) */
        static const char *opc[] = { [M_ADD] = "+", [M_SUB] = "-", [M_CMP] = "-", [M_AND] = "&", [M_OR] = "|", [M_XOR] = "^", [M_TEST] = "&" };
        const char *fo = d->m == M_ADD ? "FO_ADD" : (d->m == M_SUB || d->m == M_CMP) ? "FO_SUB" : "FO_LOGIC";
        P("{ uint32_t a_ = %s, b_ = %s, r_ = (a_ %s b_) & 0x%xu; ", x, y, opc[d->m], m);
        if (d->m != M_CMP && d->m != M_TEST) wr_stmt(&d->o[0], "r_");
        fl_lazy(fo, sz); P(" }");
        break; }
    case M_ADC: case M_SBB:
        rd_expr(x, &d->o[0]); rd_expr(y, &d->o[1]);
        P("{ uint32_t a_ = %s, b_ = %s, c_ = %s, r_ = (a_ %s b_ %s c_) & 0x%xu; ", x, y, CF, d->m == M_ADC ? "+" : "-", d->m == M_ADC ? "+" : "-", m);
        wr_stmt(&d->o[0], "r_");
        if (LO & ALLF) P(" fo = %s + %d; fa = a_; fb = b_; fr = r_; fcf = c_; fu = 0;", d->m == M_ADC ? "FO_ADC" : "FO_SBB", szc(sz));
        P(" }");
        break;
    case M_INC: case M_DEC:
        rd_expr(x, &d->o[0]);
        P("{ uint32_t a_ = %s, r_ = (a_ %s 1) & 0x%xu; ", x, d->m == M_INC ? "+" : "-", m);
        wr_stmt(&d->o[0], "r_");
        if (LO & ALLF & ~1u) {
            if (LO & 1) P(" fcf = %s;", CF);
            P(" fo = %s + %d; fa = a_; fb = 1; fr = r_; fu &= 1;", d->m == M_INC ? "FO_INC" : "FO_DEC", szc(sz));
        }
        P(" }");
        break;
    case M_NOT: rd_expr(x, &d->o[0]); snprintf(y, sizeof y, "~%s & 0x%xu", x, m); wr_stmt(&d->o[0], y); break;
    case M_NEG:
        rd_expr(x, &d->o[0]);
        P("{ uint32_t a_ = 0, b_ = %s, r_ = (0u - b_) & 0x%xu; ", x, m);
        wr_stmt(&d->o[0], "r_"); fl_lazy("FO_SUB", sz); P(" }");
        break;
    case M_PUSH:
        rd_expr(x, &d->o[0]);
        if (sz == 2) P("{ uint32_t v_ = %s; esp -= 2; WR16(esp, v_); }", x);
        else P("{ uint32_t v_ = %s; esp -= 4; WR32(esp, v_); }", x);
        break;
    case M_POP:
        P("{ uint32_t v_ = RD%d(esp); esp += %d; ", sz * 8, sz); wr_stmt(&d->o[0], "v_"); P(" }");
        break;
    case M_SHIFT: case M_SHLD: case M_SHRD: {
        const Op *c = d->m == M_SHIFT ? &d->o[1] : &d->o[2];
        if (c->k == K_IMM && !(c->imm & 31)) { P(";"); break; }
        if (d->m != M_SHIFT && sz != 4) return 0;
        rd_expr(x, &d->o[0]); rd_expr(y, c);
        P("{ uint32_t n_ = (%s) & 31; if (n_) { uint32_t f_, u_, r_ = ", y);
        if (d->m == M_SHIFT) P("rc_shift(%d, %d, %s, n_, %s, &f_, &u_); ", d->sub, sz, x, (d->sub == 2 || d->sub == 3) ? CF : "0");
        else { rd_expr(z, &d->o[1]); P("rc_shld(%d, %s, %s, n_, &f_, &u_); ", d->m == M_SHRD, x, z); }
        wr_stmt(&d->o[0], "r_");
        fl_eager("f_", "u_", d->m == M_SHIFT && d->sub < 4 ? 0x801u : ALLF);
        P(" } }");
        break; }
    case M_MUL: case M_IMUL1:
        rd_expr(x, &d->o[0]);
        P("{ uint32_t b_ = %s, f_; ", x);
        if (d->m == M_MUL) {
            if (sz == 1) P("uint32_t r_ = (uint8_t)eax * b_; eax = (eax & 0xffff0000u) | r_; f_ = (r_ > 0xff ? 0x801u : 0) | rc_szp(r_ & 0xff, 0x80);");
            else if (sz == 2) P("uint32_t r_ = (uint16_t)eax * b_; eax = (eax & 0xffff0000u) | (r_ & 0xffff); edx = (edx & 0xffff0000u) | (r_ >> 16); f_ = (r_ > 0xffff ? 0x801u : 0) | rc_szp(r_ & 0xffff, 0x8000);");
            else P("uint64_t p_ = (uint64_t)eax * b_; eax = (uint32_t)p_; edx = (uint32_t)(p_ >> 32); f_ = (edx ? 0x801u : 0) | rc_szp(eax, 0x80000000u);");
        } else {
            if (sz == 1) P("int32_t r_ = (int8_t)eax * (int8_t)b_; eax = (eax & 0xffff0000u) | ((uint32_t)r_ & 0xffff); f_ = (r_ != (int8_t)r_ ? 0x801u : 0) | rc_szp((uint32_t)r_ & 0xff, 0x80);");
            else if (sz == 2) P("int32_t r_ = (int16_t)eax * (int16_t)b_; eax = (eax & 0xffff0000u) | ((uint32_t)r_ & 0xffff); edx = (edx & 0xffff0000u) | ((uint32_t)r_ >> 16); f_ = (r_ != (int16_t)r_ ? 0x801u : 0) | rc_szp((uint32_t)r_ & 0xffff, 0x8000);");
            else P("int64_t p_ = (int64_t)(int32_t)eax * (int32_t)b_; eax = (uint32_t)p_; edx = (uint32_t)((uint64_t)p_ >> 32); f_ = (p_ != (int32_t)p_ ? 0x801u : 0) | rc_szp(eax, 0x80000000u);");
        }
        fl_eager("f_", "0xd4u", ALLF); P(" }");
        break;
    case M_IMUL: {
        const Op *s1 = d->o[2].k ? &d->o[1] : &d->o[0], *s2 = d->o[2].k ? &d->o[2] : &d->o[1];
        rd_expr(x, s1); rd_expr(y, s2);
        if (sz == 4) P("{ int64_t p_ = (int64_t)(int32_t)%s * (int32_t)%s; uint32_t r_ = (uint32_t)p_, f_ = (p_ != (int32_t)p_ ? 0x801u : 0) | rc_szp(r_, 0x80000000u); ", x, y);
        else P("{ int32_t p_ = (int16_t)%s * (int16_t)%s; uint32_t r_ = (uint32_t)p_ & 0xffff, f_ = (p_ != (int16_t)p_ ? 0x801u : 0) | rc_szp(r_, 0x8000); ", x, y);
        wr_stmt(&d->o[0], "r_"); fl_eager("f_", "0xd4u", ALLF); P(" }");
        break; }
    case M_DIV: case M_IDIV:
        rd_expr(x, &d->o[0]);
        P("{ uint32_t d_ = %s; ", x);
        if (d->m == M_DIV) {
            if (sz == 1) P("uint32_t n_ = (uint16_t)eax; if (!d_ || n_ / d_ > 0xff) RC_DIVFAULT(0x%x); eax = (eax & 0xffff0000u) | (n_ / d_) | (n_ %% d_) << 8;", d->a);
            else if (sz == 2) P("uint32_t n_ = (edx << 16) | (uint16_t)eax; if (!d_ || n_ / d_ > 0xffff) RC_DIVFAULT(0x%x); eax = (eax & 0xffff0000u) | (n_ / d_); edx = (edx & 0xffff0000u) | (n_ %% d_);", d->a);
            else P("if (!d_ || edx >= d_) RC_DIVFAULT(0x%x); uint32_t r_; eax = rc_divu(edx, eax, d_, &r_); edx = r_;", d->a);
        } else {
            if (sz == 1) P("int32_t n_ = (int16_t)eax, s_ = (int8_t)d_; if (!s_) RC_DIVFAULT(0x%x); int32_t q_ = n_ / s_; if (q_ > 127 || q_ < -128) RC_DIVFAULT(0x%x); eax = (eax & 0xffff0000u) | ((uint32_t)q_ & 0xff) | ((uint32_t)(n_ %% s_) & 0xff) << 8;", d->a, d->a);
            else if (sz == 2) P("int32_t n_ = (int32_t)((edx << 16) | (uint16_t)eax), s_ = (int16_t)d_; if (!s_ || (n_ == (int32_t)0x80000000 && s_ == -1)) RC_DIVFAULT(0x%x); int32_t q_ = n_ / s_; if (q_ > 32767 || q_ < -32768) RC_DIVFAULT(0x%x); eax = (eax & 0xffff0000u) | ((uint32_t)q_ & 0xffff); edx = (edx & 0xffff0000u) | ((uint32_t)(n_ %% s_) & 0xffff);", d->a, d->a);
            else P("if (rc_idiv_bad(edx, eax, d_)) RC_DIVFAULT(0x%x); uint32_t r_; eax = rc_divs(edx, eax, d_, &r_); edx = r_;", d->a);
        }
        fl_eager("0", "0x8d5u", ALLF); P(" }");
        break;
    case M_MOVZX: rd_expr(x, &d->o[1]); wr_stmt(&d->o[0], x); break;
    case M_MOVSX: rd_expr(x, &d->o[1]); snprintf(y, sizeof y, "rc_sext(%s, %d)", x, d->o[1].sz); wr_stmt(&d->o[0], y); break;
    case M_SETCC: snprintf(y, sizeof y, "rc_cond(%d, fo, fa, fb, fr, fcf)", d->cond); wr_stmt(&d->o[0], y); break;
    case M_XCHG:
        rd_expr(x, &d->o[0]); rd_expr(y, &d->o[1]);
        P("{ uint32_t t0_ = %s, t1_ = %s; ", x, y); wr_stmt(&d->o[0], "t1_"); P(" "); wr_stmt(&d->o[1], "t0_"); P(" }");
        break;
    case M_CWDE: if (d->o16) set16("eax", "(int8_t)eax"); else P("eax = (uint32_t)(int16_t)eax;"); break;
    case M_CDQ: if (d->o16) set16("edx", "(eax & 0x8000u) ? 0xffffu : 0"); else P("edx = (uint32_t)((int32_t)eax >> 31);"); break;
    case M_LEAVE: P("esp = ebp; ebp = RD32(esp); esp += 4;"); break;
    case M_ENTER: P("esp -= 4; WR32(esp, ebp); ebp = esp; esp -= %u;", d->retn); break;
    case M_FLAGOP:
        if (d->sub == 0xfc) P("df = 0;");
        else if (d->sub == 0xfd) P("df = RF_DF;");
        else { snprintf(y, sizeof y, d->sub == 0xf8 ? "0" : d->sub == 0xf9 ? "1" : "(%s ^ 1)", CF); fl_eager(y, "0", 1); if (!(LO & 1)) P(";"); }
        break;
    case M_LAHF: P("eax = (eax & ~0xff00u) | (((%s & 0xd5u) | 2) << 8);", MAT); break;
    case M_SAHF: fl_eager("(eax >> 8) & 0xd5u", "0", 0xc5); P(";"); break;
    case M_PUSHF:
        if (d->o16) return 0;
        P("{ uint32_t v_ = (rc_eflags(c->eflags, fo, fa, fb, fr, fcf) & ~(uint32_t)RF_DF) | df; esp -= 4; WR32(esp, v_); }");
        break;
    case M_POPF:
        if (d->o16) return 0;
        P("{ uint32_t v_ = RD32(esp); esp += 4; fo = FO_INIT; fr = v_; fu = 0; df = v_ & RF_DF; }");
        break;
    case M_PUSHA:
        if (d->o16) return 0;
        P("{ uint32_t s_ = esp; esp -= 32; WR32(esp + 28, eax); WR32(esp + 24, ecx); WR32(esp + 20, edx); WR32(esp + 16, ebx); WR32(esp + 12, s_); WR32(esp + 8, ebp); WR32(esp + 4, esi); WR32(esp, edi); }");
        break;
    case M_POPA:
        if (d->o16) return 0;
        P("edi = RD32(esp); esi = RD32(esp + 4); ebp = RD32(esp + 8); ebx = RD32(esp + 16); edx = RD32(esp + 20); ecx = RD32(esp + 24); eax = RD32(esp + 28); esp += 32;");
        break;
    case M_BT: {
        int bits = sz * 8; Op mo = d->o[0];
        P("{ uint32_t b_, v_, ");
        if (d->o[1].k == K_IMM) P("o_ = 0x%xu & %d; ", d->o[1].imm, bits - 1);
        else { rd_expr(y, &d->o[1]); P("o_ = rc_sext(%s, %d); ", y, sz); }
        if (mo.k == K_MEM) {
            addr_expr(a, &mo);
            P("uint32_t ad_ = %s + (uint32_t)((int32_t)o_ >> %d) * %d; b_ = o_ & %d; v_ = RD%d(ad_); ", a, sz == 4 ? 5 : 4, sz, bits - 1, bits);
        } else { rd_expr(x, &mo); P("b_ = o_ & %d; v_ = %s; ", bits - 1, x); }
        P("uint32_t f_ = (v_ >> b_) & 1; ");
        if (d->sub) {
            P("v_ %s (1u << b_); ", d->sub == 1 ? "|=" : d->sub == 2 ? "&= ~" : "^=");
            if (mo.k == K_MEM) P("WR%d(ad_, v_);", bits); else wr_stmt(&mo, "v_");
        }
        fl_eager("f_", "0x894u", 0x885); P(" }");
        break; }
    case M_BSF: case M_BSR:
        rd_expr(x, &d->o[1]);
        P("{ uint32_t s_ = %s; if (s_) { ", x);
        wr_stmt(&d->o[0], d->m == M_BSF ? "__builtin_ctz(s_)" : "31 - __builtin_clz(s_)");
        P(" }"); fl_eager("s_ ? 0 : 0x40u", "0x895u", ALLF); P(" }");
        break;
    case M_BSWAP: P("%s = __builtin_bswap32(%s);", R32[d->o[0].reg], R32[d->o[0].reg]); break;
    case M_XLAT: P("eax = (eax & ~0xffu) | RD8(ebx + (uint8_t)eax);"); break;
    case M_LOOP:
        if (d->tgt <= d->a) P("RC_BACKEDGE(); ");
        if (d->sub == 3) P("if (!ecx) goto L_%x;", d->tgt);
        else P("ecx--; if (ecx%s) goto L_%x;", d->sub == 2 ? "" : d->sub == 1 ? " && rc_zf(fo, fr)" : " && !rc_zf(fo, fr)", d->tgt);
        break;
    case M_STR: {
        int k = d->op0 & ~1, cmp = k == 0xa6 || k == 0xae, bits = sz * 8;
        if (d->o16 && sz != 2) return 0;
        if (k != 0xac && g_cur->seges) P("RC_ESCHK(0x%x); ", d->a);   /* ES loaded in this function: must be flat */
        P("{ uint32_t st_ = df ? 0x%xu : %d; ", (uint32_t)-sz, sz);
        if (d->rep) P("while (ecx) { ");
        if (k == 0xa4) P("WR%d(edi, RD%d(esi)); esi += st_; edi += st_; ", bits, bits);
        else if (k == 0xaa) P("WR%d(edi, eax); edi += st_; ", bits);
        else if (k == 0xac) {
            P("uint32_t v_ = RD%d(esi); esi += st_; ", bits);
            if (sz == 4) P("eax = v_; "); else P("eax = (eax & ~0x%xu) | v_; ", m);
        } else {
            if (k == 0xa6) P("uint32_t a_ = RD%d(esi), b_ = RD%d(edi); esi += st_; edi += st_; ", bits, bits);
            else P("uint32_t a_ = eax & 0x%xu, b_ = RD%d(edi); edi += st_; ", m, bits);
            P("uint32_t r_ = (a_ - b_) & 0x%xu;", m);
            if (d->rep) LO |= ALLF;          /* the loop reads ZF: keep the flags exact */
            fl_lazy("FO_SUB", sz); P(" ");
        }
        if (d->rep) {
            P("ecx--; ");
            if (cmp) P("if (%sr_) break; ", d->rep == 0xf3 ? "" : "!");
            P("} ");
        }
        P("}");
        (void)msb;
        break; }
    case M_FPU: return emit_fpu(d);
    case M_TRAP:                                      /* int3 */
        sync_out(); P("    rc_trap(c, 0x%x); return;", d->a);
        break;
    case M_HOSTINT:                                   /* int Fx: direct call of the host handler (rt_interrupt) */
        sync_out(); P("    rc_hostint(c, 0x%x); if (rc_fault) return;\n", mem[I(d->a) + 1]); sync_in();
        break;
    case M_SEGLD: {                                   /* pop ds / mov ds, r/m16 / lds r32, m (cs: ds: ss: prefixes only) */
        const uint8_t *b = mem + I(d->a); int q = 0; while (b[q] == 0x2e || b[q] == 0x3e || b[q] == 0x36 || b[q] == 0x66 || b[q] == 0x26) q++;
        int es_ = 0; for (int k = 0; k < q; k++) if (b[k] == 0x26) es_ = 1;   /* es: operand: + the virtual ES base (rc_esbase) */
        Op op; int reg; char s[200]; memset(&op, 0, sizeof op);
        /* SS (pop ss, mov ss, lss): the stack stays flat, only esp matters (lss); rc_ssld logs a non-flat SS */
        if (b[q] == 0x1f || b[q] == 0x17) { P("%s(RD16(esp), 0x%x); esp += 4;", b[q] == 0x17 ? "rc_ssld" : "rc_segld", d->a); break; }
        if (b[q] == 0x8e) { parse_modrm(b + q + 1, d->a + q + 1, 0, 2, &op, &reg); if (es_ && op.k == K_MEM) op.sb = 3; rd_expr(s, &op); P("%s(%s, 0x%x);", reg == 2 ? "rc_ssld" : "rc_segld", s, d->a); break; }
        int ls = b[q] == 0x0f; const char *fn = ls ? "rc_ssld" : "rc_segld";   /* lss / lds */
        parse_modrm(b + q + 1 + ls, d->a + q + 1 + ls, 0, 4, &op, &reg); if (op.k != K_MEM) return 0; if (es_) op.sb = 3;
        addr_expr(s, &op); P("{ uint32_t a_ = %s; %s(RD16(a_ + 4), 0x%x); %s = RD32(a_); }", s, fn, d->a, R32[reg]);
        break; }
    case M_NATIVE: {
        {   /* step 7d: int N, in / out, cli / sti become direct calls to the host's emulation */
            const uint8_t *b = mem + I(d->a); int q = 0, o16 = 0, other = 0;
            while (q < d->len - 1 && (b[q] == 0x66 || b[q] == 0x2e || b[q] == 0x3e || b[q] == 0x26 || b[q] == 0x36 || b[q] == 0x64 || b[q] == 0x65 || b[q] == 0xf3 || b[q] == 0xf2 || b[q] == 0x67)) { if (b[q] == 0x66) o16 = 1; else if (b[q] == 0xf3 || b[q] == 0xf2 || b[q] == 0x67) other = 1; q++; }
            uint8_t o = b[q]; int sz = (o & 1) ? (o16 ? 2 : 4) : 1;
            if (!other && o == 0xcd && b[q + 1] != 0xf1 && !getenv("S2RCNATINT")) {
                P("/* int %02x */\n", b[q + 1]); sync_out();
                P("    rc_int(c, 0x%x, RA(0x%x), 0x%x); if (rc_fault) return;\n", b[q + 1], d->a + d->len, d->a); sync_in(); break;
            }
            if (!other && (o == 0xe4 || o == 0xe5 || o == 0xec || o == 0xed)) {
                char port[32]; if (o < 0xe8) sprintf(port, "0x%x", b[q + 1]); else sprintf(port, "(edx & 0xffff)");
                P("/* in */ { uint32_t v_ = rc_in(%s, %d); ", port, sz);
                if (sz == 1) P("eax = (eax & ~0xffu) | (v_ & 0xff); }"); else if (sz == 2) P("eax = (eax & ~0xffffu) | (v_ & 0xffff); }"); else P("eax = v_; }");
                P(" if (rc_fault) return;");
                break;
            }
            if (!other && (o == 0xe6 || o == 0xe7 || o == 0xee || o == 0xef)) {
                char port[32]; if (o < 0xe8) sprintf(port, "0x%x", b[q + 1]); else sprintf(port, "(edx & 0xffff)");
                P("/* out */ rc_out(%s, %s, %d); if (rc_fault) return;", port, sz == 1 ? "eax & 0xff" : sz == 2 ? "eax & 0xffff" : "eax", sz);
                break;
            }
            if (!other && (o == 0xfa || o == 0xfb)) { P("/* %s */ rc_vif(%d); if (rc_fault) return;", o == 0xfa ? "cli" : "sti", o == 0xfb); break; }
            /* call far m16:32 (DOS/4GW style): flat model, the selector is dropped; callee ends with retf */
            if (!other && o == 0xff && ((b[q + 1] >> 3) & 7) == 3 && (b[q + 1] >> 6) != 3 && !o16) {
                Op op; int reg; char a_[200]; memset(&op, 0, sizeof op);
                int a16_ = 0; for (int k = 0; k < q; k++) if (b[k] == 0x67) a16_ = 1;
                if (!a16_) {
                    parse_modrm(b + q + 1, d->a + q + 1, 0, 4, &op, &reg);
                    for (int k = 0; k < q; k++) { if (b[k] == 0x26) op.sb = 4; else if (b[k] == 0x64) op.sb = 5; else if (b[k] == 0x65) op.sb = 6; }
                    addr_expr(a_, &op);
                    P("/* call far */ { uint32_t t_ = RD32(%s); esp -= 8; WR32(esp + 4, 0x23); WR32(esp, RA(0x%x));\n", a_, d->a + d->len); sync_out();
                    P("    rc_dispatch(c, t_, 0x%x); if (rc_fault) return;\n", d->a); P("    RC_RETCHK(0x%x, 0x%x); }\n", d->a + d->len, d->a); sync_in();
                    break;
                }
            }
            /* lea r16, [16-bit address] */
            if (o == 0x8d && o16 && (b[q + 1] >> 6) != 3) {
                int a16_ = 0, oth = 0; for (int k = 0; k < q; k++) { if (b[k] == 0x67) a16_ = 1; else if (b[k] != 0x66) oth = 1; }
                int mod = b[q + 1] >> 6, reg = (b[q + 1] >> 3) & 7, rm = b[q + 1] & 7;
                static const char *ea16[8] = { "ebx + esi", "ebx + edi", "ebp + esi", "ebp + edi", "esi", "edi", "ebp", "ebx" };
                if (a16_ && !oth && !(mod == 0 && rm == 6)) {
                    int disp = mod == 1 ? (int8_t)b[q + 2] : mod == 2 ? (int16_t)rd16(b + q + 2) : 0;
                    P("/* lea r16, a16 */ %s = (%s & 0xffff0000u) | ((%s + 0x%xu) & 0xffffu);", R32[reg], R32[reg], ea16[rm], (uint32_t)disp);
                    break;
                }
            }
            if (!other && o == 0xd4 && b[q + 1]) {   /* aam imm8: flags from al (CF / OF / AF cleared) */
                P("/* aam */ { uint32_t f_ = rc_eflags(c->eflags, fo, fa, fb, fr, fcf); uint32_t al_ = eax & 0xff, r_ = al_ %% %u; eax = (eax & ~0xffffu) | ((al_ / %u) << 8) | r_;\n", b[q + 1], b[q + 1]);
                P("    fo = FO_INIT; fr = (f_ & ~0x8d5u) | (r_ ? 0 : 0x40) | (r_ & 0x80) | (__builtin_parity(r_) ? 0 : 4); fcf = 0; }");
                break;
            }
            if (!other && o == 0x0f && b[q + 1] == 0x03 && (b[q + 2] >> 6) == 3 && !o16) {   /* lsl r32, r32: rc_lsl */
                int reg = (b[q + 2] >> 3) & 7, rm = b[q + 2] & 7;
                P("/* lsl */ { uint32_t f_ = rc_eflags(c->eflags, fo, fa, fb, fr, fcf); uint32_t l_; if (rc_lsl(%s, &l_)) { %s = l_; f_ |= 0x40; } else f_ &= ~0x40u; fo = FO_INIT; fr = f_; fcf = fr & 1; }", R32[rm], R32[reg]);
                break;
            }
            if (!other && o == 0x0f && b[q + 1] == 0x01 && ((b[q + 2] >> 3) & 7) == 0 && (b[q + 2] >> 6) != 3 && !o16) {   /* sgdt m: rc_sgdt */
                Op op; int reg; char a_[200]; memset(&op, 0, sizeof op);
                parse_modrm(b + q + 2, d->a + q + 2, 0, 4, &op, &reg); addr_expr(a_, &op);
                P("/* sgdt */ rc_sgdt(%s); if (rc_fault) return;", a_);
                break;
            }
            /* segment registers (software model, rc_sget / rc_sset: 0 es 1 cs 2 ss 3 ds 4 fs 5 gs) */
            if (!other && !getenv("S2RCNATSEG")) {
                int s = -1, push = 0, pop = 0;
                uint8_t o2 = o == 0x0f ? b[q + 1] : 0;
                if (o == 0x06 || o == 0x0e || o == 0x16 || o == 0x1e) { s = o >> 3; push = 1; }
                if (o == 0x07) { s = 0; pop = 1; }
                if (o2 == 0xa0 || o2 == 0xa8) { s = o2 == 0xa0 ? 4 : 5; push = 1; }
                if (o2 == 0xa1 || o2 == 0xa9) { s = o2 == 0xa1 ? 4 : 5; pop = 1; }
                if (push) { P("/* push sreg */ esp -= %d; WR16(esp, rc_sget(%d));", o16 ? 2 : 4, s); break; }
                if (pop) { P("/* pop sreg */ rc_sset(%d, RD16(esp), 0x%x); esp += %d; if (rc_fault) return;", s, d->a, o16 ? 2 : 4); break; }
                int sp_ = 0; for (int k = 0; k < q; k++) { if (b[k] == 0x26) sp_ = 4; else if (b[k] == 0x64) sp_ = 5; else if (b[k] == 0x65) sp_ = 6; }
                Op op; int reg; char a_[200], v_[220]; memset(&op, 0, sizeof op);
                if (o == 0x8c || o == 0x8e) {
                    parse_modrm(b + q + 1, d->a + q + 1, 0, o16 || o == 0x8e ? 2 : 4, &op, &reg);
                    if (op.k == K_MEM) { op.sz = 2; if (sp_) op.sb = sp_; }
                    if (reg > 5 || (o == 0x8e && (reg == 1 || reg == 2 || reg == 3))) goto nat_generic;
                    if (o == 0x8c) { sprintf(v_, "rc_sget(%d)", reg); P("/* mov r/m, sreg */ "); wr_stmt(&op, v_); break; }
                    rd_expr(v_, &op); P("/* mov sreg, r/m */ rc_sset(%d, %s, 0x%x); if (rc_fault) return;", reg, v_, d->a); break;
                }
                if (o == 0xc4 || (o == 0x0f && (o2 == 0xb4 || o2 == 0xb5))) {   /* les / lfs / lgs r32, m16:32 */
                    int l2 = o == 0x0f; s = o == 0xc4 ? 0 : o2 == 0xb4 ? 4 : 5;
                    parse_modrm(b + q + 1 + l2, d->a + q + 1 + l2, 0, 4, &op, &reg); if (op.k != K_MEM || o16) goto nat_generic;
                    if (sp_) op.sb = sp_;
                    addr_expr(a_, &op); P("/* l%cs */ { uint32_t a_ = %s; uint32_t o_ = RD32(a_); rc_sset(%d, RD16(a_ + 4), 0x%x); if (rc_fault) return; %s = o_; }", "e   fg"[s], a_, s, d->a, R32[reg]);
                    break;
                }
            }
        }
        nat_generic:
        P("/* native:"); for (int k = 0; k < d->len; k++) P(" %02x", mem[I(d->a + k)]); P(" */\n");
        sync_out(); P("    rc_native(c, %d); if (rc_fault) return;\n", nnat); sync_in();
        if (nnat == nnat_cap) { nnat_cap = nnat_cap ? 2 * nnat_cap : 1024; nat = realloc(nat, nnat_cap * sizeof *nat); }
        nat[nnat++] = *d;
        break; }
    case M_CALL: {
        Func *g = callee(d->tgt);
        if (g && g != g_cur && (g->st == 0 || g->st == -2)) {   /* recursion group: emitted after this caller, or not at all: runtime lookup */
            P("esp -= 4; WR32(esp, RA(0x%x));\n", d->a + d->len); sync_out();
            P("    rc_dispatch(c, RA(0x%x), 0x%x); if (rc_fault) return;\n", d->tgt, d->a);
            P("    RC_RETCHK(0x%x, 0x%x);\n", d->a + d->len, d->a); sync_in();
            break;
        }
        if (!g || (g->st != 1 && g != g_cur)) {      /* not emitted: the original code */
            if (d->tgt == SOS_EXIT) {   /* SOS timer IRQ exit (rc_de068: longjmp to the C frame of the handler) */
                P("esp -= 4; WR32(esp, RA(0x%x));\n", d->a + d->len); sync_out();
                P("    rc_de068(c); if (rc_fault) return;\n"); sync_in(); break;
            }
            P("esp -= 4; WR32(esp, RA(0x%x));\n", d->a + d->len); sync_out();
            P("    rc_off_call(c, RA(0x%x)); if (rc_fault) return;\n", d->tgt); sync_in(); n_native_calls++;
            break;
        }
        P("esp -= 4; WR32(esp, RA(0x%x));\n", d->a + d->len);
        P("    c->eax = eax; c->ecx = ecx; c->edx = edx; c->ebx = ebx; c->esp = esp; c->ebp = ebp; c->esi = esi; c->edi = edi;\n");
        P("    c->eflags = (rc_eflags(c->eflags, fo, fa, fb, fr, fcf) & ~(uint32_t)RF_DF) | df; c->fundef = fu;\n");
        P("    rc_%08x(c); if (rc_fault) return;\n", g->a);
        P("    RC_RETCHK(0x%x, 0x%x);\n", d->a + d->len, d->a);
        P("    eax = c->eax; ecx = c->ecx; edx = c->edx; ebx = c->ebx; esp = c->esp; ebp = c->ebp; esi = c->esi; edi = c->edi;\n");
        P("    fo = FO_INIT; fr = c->eflags; fcf = fr & 1; fu = c->fundef; df = fr & RF_DF;");
        break; }
    case M_JCC:
        if (d->tgt <= d->a) P("RC_BACKEDGE(); ");
        P("if (rc_cond(%d, fo, fa, fb, fr, fcf)) goto L_%x;", d->cond, d->tgt);
        break;
    case M_JMP:
        if (d->tgt <= d->a) P("RC_BACKEDGE(); ");
        P("goto L_%x;", d->tgt);
        break;
    case M_RET:
        if (d->sub == 2) {                              /* iretd: flags from the frame (as host_win32.c emulates it) */
            P("{ uint32_t fl_ = RD32(esp + 8); rc_ret = RD32(esp); esp += 12;\n"); sync_out();
            P("    c->eflags = (c->eflags & ~0x8d5u) | (fl_ & 0x8d5u); return; }");
            break;
        }
        P("rc_ret = RD32(esp); ");      /* popped return address, checked by a C caller (RC_RETCHK) */
        if (d->sub == 1) P("/* retf: the selector is dropped (flat model) */ esp += 4; ");
        P("esp += %u; c->eax = eax; c->ecx = ecx; c->edx = edx; c->ebx = ebx; c->esp = esp; c->ebp = ebp; c->esi = esi; c->edi = edi;\n"
                     "    c->eflags = (rc_eflags(c->eflags, fo, fa, fb, fr, fcf) & ~(uint32_t)RF_DF) | df; c->fundef = fu;", 4 + d->retn);
        P(" return;");
        break;
    default: return 0;
    }
    return 1;
}

/* ---- x87 emission: the original instruction on the real FPU */
static int emit_fpu(const Insn *d)
{
    int o = 0xd8 + d->sub, mr = d->op1, n = fpu_mem(d);
    char A[200];
    if (n == 99) return 0;
    if (!n) {
        if (o == 0xdf && mr == 0xe0) P("{ uint16_t sw_; __asm__ volatile(\".byte 0xdf,0xe0\" : \"=a\"(sw_)); eax = (eax & 0xffff0000u) | sw_; }");
        else P("__asm__ volatile(\".byte 0x%02x,0x%02x\" ::: \"memory\");", o, mr);
        return 1;
    }
    addr_expr(A, &d->o[0]);
    int reg = (mr >> 3) & 7;
    if ((o == 0xd9 && (reg == 4 || reg == 5)) || (o == 0xdd && reg == 4))   /* fldenv / fldcw / frstor: in test mode a faulted */
        P("if (rc_chk && rc_fault) return; ");                              /* run must not load a control word from bad data */
    P("{ uint8_t *p_ = rc_fp(%s, %d, %d); __asm__ volatile(\".byte 0x%02x,0x%02x\" :: \"S\"(p_) : \"memory\"); }",
      A, n < 0 ? -n : n, n < 0, o, (mr & 0x38) | 6);
    return 1;
}

static int n_flag_skipped;
static int emit_func(Func *f)
{
    Insn *v = f->ins; int n = f->ninsn;
    uint8_t *lab = calloc(n, 1); int *nxt = malloc(n * sizeof(int)), *tgt = malloc(n * sizeof(int));
    uint32_t *lin = calloc(n, 4), *lout = calloc(n, 4);
    int **jt = calloc(n, sizeof(int *));                /* KD_JTAB: instruction index of each table entry */
    #define FIND(t) ({ int r_ = -1; for (int j_ = 0; j_ < n; j_++) if (v[j_].a == (t)) { r_ = j_; break; } r_; })
    #define FAIL() do { if (getenv("S2RCWHY")) printf("  fail line %d\n", __LINE__); for (int q_ = 0; q_ < n; q_++) free(jt[q_]); free(jt); free(lab); free(nxt); free(tgt); free(lin); free(lout); return 0; } while (0)
    for (int i = 0; i < n; i++) {
        nxt[i] = tgt[i] = -1;
        int k = v[i].kind, term = v[i].flow == F_RET || v[i].flow == F_JMP || v[i].flow == F_IJMP || v[i].flow == F_STOP || k == KD_DYNCALL || k == KD_TAIL;
        if ((v[i].flow == F_JCC || v[i].flow == F_JMP) && k != KD_TAIL && k != KD_DYNCALL) { int j = FIND(v[i].tgt); if (j < 0) FAIL(); lab[j] = 1; tgt[i] = j; }
        if (k == KD_JTAB) {
            jt[i] = malloc(v[i].ntab * sizeof(int));
            for (int e = 0; e < v[i].ntab; e++) { int j = FIND(fix_val[I(v[i].o[0].disp + 4 * e)]); if (j < 0) FAIL(); lab[j] = 1; jt[i][e] = j; }
        }
        if (!term) {
            int j = (i + 1 < n && v[i + 1].a == v[i].a + v[i].len) ? i + 1 : FIND(v[i].a + v[i].len);
            if (j < 0) FAIL();
            if (j != i + 1) lab[j] = 1;
            nxt[i] = j;
        }
    }
    /* backward flags liveness to a fixpoint */
    for (int changed = 1; changed; ) {
        changed = 0;
        for (int i = n - 1; i >= 0; i--) {
            uint32_t o = 0, use, kill, def;
            if (nxt[i] >= 0) o |= lin[nxt[i]];
            if (tgt[i] >= 0) o |= lin[tgt[i]];
            if (jt[i]) for (int e = 0; e < v[i].ntab; e++) o |= lin[jt[i][e]];
            flag_info(&v[i], &use, &kill, &def);
            uint32_t in = use | (o & ~kill);
            if (o != lout[i] || in != lin[i]) { lout[i] = o; lin[i] = in; changed = 1; }
        }
    }
    for (int i = 0; i < n; i++) if ((v[i].flow == F_CALL && v[i].kind != KD_DYNCALL) || v[i].kind == KD_TAIL) { Func *g = callee(v[i].tgt); if (g && g->st == 0 && g != f) FAIL(); }
    g_cur = f;
    f->fpu = 0; for (int i = 0; i < n; i++) if (v[i].m == M_FPU) f->fpu = 1;
    size_t pos = obn; int nnat0 = nnat, nnc0 = n_native_calls;
    P("\nuint8_t rc_off_%08x;\n/* LE %08x, %d instructions */\nvoid rc_%08x(RcCpu *c)\n{\n", f->a, f->a, n, f->a);
    P("    uint32_t eax = c->eax, ecx = c->ecx, edx = c->edx, ebx = c->ebx, esp = c->esp, ebp = c->ebp, esi = c->esi, edi = c->edi;\n");
    P("    uint32_t fo = FO_INIT, fa = 0, fb = 0, fr = c->eflags, fcf = c->eflags & 1, fu = 0, df = c->eflags & RF_DF;\n");
    P("    RC_ENTRY(rc_off_%08x, 0x%x);\n", f->a, f->a);
    if (v[0].a != f->a) P("    goto L_%x;\n", f->a);
    for (int i = 0; i < n; i++) {
        Insn *d = &v[i];
        if (lab[i] || d->a == f->a || d->a == SOS_RESUME) P("L_%x:\n", d->a);
        if (d->a == SOS_CALL) P("{ void **jb_ = rc_sos_enter(); if (RC_SETJMP(jb_)) { rc_sos_leave(); esp = RD32(RA(" SOS_SAVED_ESP ")); rc_sos_chain = 1; goto L_%x; } }\n    ", SOS_RESUME);
        if (d->a == SOS_IRET) { P("if (rc_sos_chain) { rc_sos_chain = 0;\n"); sync_out(); P("    if (rc_sos_chain_to(c)) return; }\n    "); }
        P("    ");
        LO = lout[i];
        { uint32_t use, kill, def; flag_info(d, &use, &kill, &def); if (def && !(LO & def)) n_flag_skipped++; }
        for (int h = 0; h < (int)(sizeof host_hooks / sizeof host_hooks[0]); h++) if (host_hooks[h].a == d->a) {
            P("/* host hook %d */\n", host_hooks[h].id); sync_out(); P("    rc_hook(c, %d);\n", host_hooks[h].id); sync_in(); P("\n    ");
        }
        { static FILE *li; if (!li && getenv("S2RCLISTINSN")) li = fopen(getenv("S2RCLISTINSN"), "w"); if (li) fprintf(li, "%x %d\n", d->a, d->len); }   /* test: emitted instruction list */
        if (getenv("S2RCTICKSITES")) for (int o = 0; o < 3; o++) if (d->o[o].k == K_MEM && d->o[o].base < 0 && d->o[o].index < 0 && (d->o[o].disp == 0x519ee || d->o[o].disp == 0x519ea)) { P("rc_ticksite(0x%x); ", d->a); break; }   /* test: which code reads the 100 Hz counters */
        if (!insn_smc_ok(d) || !emit_insn(f, d)) { if (getenv("S2RCWHY")) printf("  insn %08x %s kind %d smc_ok %d\n", d->a, mname[d->m], d->kind, insn_smc_ok(d)); obn = pos; nnat = nnat0; n_native_calls = nnc0; FAIL(); }
        if (d->a == SOS_CALL) P(" rc_sos_leave();");
        if (d->a == 0x51903) P(" if (rc_dt_cap && RD32(RA(0x519ea)) > rc_dt_cap) { WR32(RA(0x519ea), rc_dt_cap); rc_dt_dropped++; }");   /* timer tick: frame dt cap (rc_runtime.h rc_dt_cap) */
        P("\n");
        if (nxt[i] >= 0 && nxt[i] != i + 1) P("    goto L_%x;\n", v[nxt[i]].a);
    }
    P("}\n");
    for (int q_ = 0; q_ < n; q_++) free(jt[q_]);
    free(jt); free(lab); free(nxt); free(tgt); free(lin); free(lout);
    return 1;
}

/* --split: <dir>\rc_gen.c becomes rc_gen0.c (tables) and rc_gen1.c..8.c (functions), which compile side by side, and the data of the
 * game program goes into <dir>\s2_3dfx_data.c (le_loader.c reads it from there: the game needs no S2_3DFX.EXE) */
static void put_file(const char *dir, const char *name, const char *a, size_t na, const char *b, size_t nb)
{
    char p[600]; snprintf(p, sizeof p, "%s%s", dir, name); FILE *f = fopen(p, "wb"); if (!f || fwrite(a, 1, na, f) != na || fwrite(b, 1, nb, f) != nb || fclose(f)) { printf("cannot write %s\n", p); exit(1); }
}
static int split_out(const char *exe, const char *out)
{
    enum { PARTS = 8 }; char dir[500], nm[32]; snprintf(dir, sizeof dir, "%s", out); { char *z = dir; for (char *q = dir; *q; q++) if (*q == '\\' || *q == '/') z = q + 1; *z = 0; }
    FILE *f = fopen(out, "rb"); if (!f) return 1; fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f); char *raw = malloc(n + 1), *s = malloc(n + 1); n = (long)fread(raw, 1, n, f); fclose(f);
    long m = 0; for (long i = 0; i < n; i++) if (raw[i] != '\r') s[m++] = raw[i]; s[m] = 0; free(raw);
    char *fun = strstr(s, "\nuint8_t rc_off_"), *tab = strstr(s, "\nconst RcFunc "); if (!fun || !tab || tab < fun) { printf("--split: unexpected layout\n"); return 1; }
    size_t head = (size_t)(++fun - s), tl = 0; tab++; char *t = malloc(m + 1);
    for (char *v = strstr(fun - 1, "\nuint8_t rc_off_"); v && v < tab; v = strstr(v + 1, "\nuint8_t rc_off_")) { char *e = strchr(v, ';'); tl += (size_t)sprintf(t + tl, "extern %.*s\n", (int)(e - v), v + 1); }
    { size_t k = strlen(tab); char *u = malloc(tl + k + 1); memcpy(u, t, tl); memcpy(u + tl, tab, k); put_file(dir, "rc_gen0.c", s, head, u, tl + k); free(u); }
    char *at = fun;
    for (int k = 1; k <= PARTS; k++) {
        char *end = tab; if (k < PARTS) { char *want = fun + (tab - fun) / PARTS * k; if (want < at) want = at; end = strstr(want, "\nuint8_t rc_off_"); end = end && end < tab ? end + 1 : tab; }
        sprintf(nm, "rc_gen%d.c", k); put_file(dir, nm, s, head, at, (size_t)(end - at)); at = end; }
    f = fopen(exe, "rb"); if (!f) return 1; fseek(f, 0, SEEK_END); n = ftell(f); rewind(f); unsigned char *d = calloc(n + 8, 1); if (fread(d, 1, n, f) != (size_t)n) return 1; fclose(f);
    char *o = malloc((size_t)n * 3 + 1000); size_t ol = 0;
    for (long i = 0; i < n; i += 8) { unsigned long long v = 0; for (int k = 7; k >= 0; k--) v = v << 8 | d[i + k]; ol += (size_t)sprintf(o + ol, "0x%llx,%s", v, i % 48 == 40 ? "\n" : ""); }
    char h[400]; int hl = snprintf(h, sizeof h, "/* Generated by tools/s2rc.c from S2_3DFX.EXE - do not edit. The free 3Dfx update of Screamer 2 as data (its tables and\n * constants, used by the converted code in rc_gen*.c). */\nconst unsigned s2_3dfx_size = %ld;\nconst unsigned long long s2_3dfx_image[] = {\n", n);
    memcpy(o + ol, "\n};\n", 5); ol += 4; put_file(dir, "s2_3dfx_data.c", h, (size_t)hl, o, ol); remove(out);
    printf("split into %src_gen0.c .. rc_gen%d.c and s2_3dfx_data.c\n", dir, PARTS); return 0;
}
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3) { printf("usage: s2rc S2_3DFX.EXE out.c [--check] [--list]\n"); return 1; }
    int check = 0, list = 0;
    for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--check")) check = 1; if (!strcmp(argv[i], "--list")) list = 1; }
    if (load(argv[1])) { printf("cannot load %s\n", argv[1]); return 1; }
    pristine_mem = malloc(hi - lo); memcpy(pristine_mem, mem, hi - lo);
    for (size_t i = 0; i < sizeof func_patches / sizeof func_patches[0]; i++) {   /* the patched stubs (patch_funcs.h) */
        const FuncPatch *p = &func_patches[i];
        if (!in_img(p->va) || (p->olen && memcmp(mem + I(p->va), p->orig, p->olen))) { printf("func patch %s: bytes differ\n", p->what); continue; }
        memcpy(mem + I(p->va), p->repl, p->rlen);
    }
    printf("loaded %08x-%08x entry %08x\n", lo, hi, entry);
    for (int i = 0; i < nobj; i++) printf("  obj %d base %08x size %08x flags %04x\n", i + 1, obj[i].base, obj[i].vsize, obj[i].flags);
    if (argc > 4 && !strcmp(argv[3], "--dis")) {            /* s2rc exe - --dis <LE addr hex> [count] */
        if (getenv("S2RCORIG")) memcpy(mem, pristine_mem, hi - lo);   /* the bytes before patch_funcs.h */
        LLVMInitializeX86TargetInfo(); LLVMInitializeX86TargetMC(); LLVMInitializeX86Disassembler();
        LLVMDisasmContextRef dc = LLVMCreateDisasm("i386-unknown-unknown", NULL, 0, NULL, NULL);
        LLVMSetDisasmOptions(dc, 4);
        uint32_t a = (uint32_t)strtoul(argv[4], NULL, 16); int cnt = argc > 5 ? atoi(argv[5]) : 20; char txt[256];
        for (int i = 0; i < cnt && code_obj(a) >= 0; i++) {
            size_t l = LLVMDisasmInstruction(dc, mem + I(a), 16, a, txt, sizeof txt); if (!l) l = 1;
            printf("%08x %s%s\n", a, fixed(a + l - 4) ? "R " : "  ", txt); a += l;
        }
        return 0;
    }
    if (argc > 4 && !strcmp(argv[3], "--refs")) {           /* s2rc exe - --refs <text>: where the text is, and the dwords pointing at it */
        if (argv[4][0] == '0' && argv[4][1] == 'x') {         /* a number: the dwords equal to it */
            uint32_t want = (uint32_t)strtoul(argv[4], NULL, 16);
            for (uint32_t r = lo; r + 4 <= hi; r++) { uint32_t v; memcpy(&v, mem + I(r), 4); if (v == want) printf("  dword at %08x%s\n", r, code_obj(r) >= 0 ? " (code)" : ""); }
            return 0;
        }
        size_t sl = strlen(argv[4]);
        for (uint32_t a = lo; a + sl <= hi; a++) if (!memcmp(mem + I(a), argv[4], getenv("S2RCRAW") ? sl : sl + 1)) {
            printf("string at %08x\n", a);
            for (uint32_t r = lo; r + 4 <= hi; r++) { uint32_t v; memcpy(&v, mem + I(r), 4); if (v == a) printf("  dword at %08x%s\n", r, code_obj(r) >= 0 ? " (code)" : ""); }
        }
        return 0;
    }
    discover();
    find_smc();
    if (getenv("S2RCCODEDIFF")) {           /* test: S2RCCODEDIFF=load.bin,race.bin (patches.c code_dump): rewritten instruction bytes not in smc[] */
        char fa[512], *fb; snprintf(fa, sizeof fa, "%s", getenv("S2RCCODEDIFF")); fb = strchr(fa, ','); if (!fb) return 1; *fb++ = 0;
        FILE *x = fopen(fa, "rb"), *y = fopen(fb, "rb"); if (!x || !y) return 1;
        static uint8_t A[0xd0ae0], B[0xd0ae0]; fread(A, 1, sizeof A, x); fread(B, 1, sizeof B, y);
        int nd = 0, nu = 0; uint32_t last = 0;
        for (uint32_t i = 0; i < sizeof A; i++) if (A[i] != B[i]) { uint32_t a = 0x20000 + i; if (a < lo || a >= hi || !is_insn[I(a)]) continue; nd++;
            if (smc[I(a)]) continue; nu++;
            if (a - last > 8) { uint32_t s = a; while (s > lo && is_insn[I(s)] != 1) s--; printf("unhandled SMC: byte %08x (insn %08x) %02x -> %02x\n", a, s, A[i], B[i]); } last = a; }
        printf("rewritten instruction bytes: %d, not read from memory by the generated code: %d\n", nd, nu); return 0;
    }
    find_smc();
    printf("decoded %d instructions (%d undecodable stops), %d instructions address code bytes (SMC)\n", n_insn, n_bad, n_smc_sites);
    if (check) check_lengths();
    if (getenv("S2RCX87")) {                 /* x87 inventory: opcode / reg (memory forms) or opcode / modrm (register forms) */
        static int h[8][2][256]; Insn d;
        for (uint32_t a = lo; a < hi; a++) if (is_insn[I(a)] == 1 && decode(a, &d) && d.op0 >= 0xd8 && d.op0 <= 0xdf) {
            const uint8_t *p = mem + I(a); int k = 0; while (p[k] != d.op0) k++;
            uint8_t mr = p[k + 1];
            if (mr >= 0xc0) h[d.op0 - 0xd8][1][mr]++; else h[d.op0 - 0xd8][0][(mr >> 3) & 7]++;
            if (d.op0 == 0xd9 && mr < 0xc0 && ((mr >> 3) & 7) == 5 && d.o[0].fix && d.o[0].base < 0 && d.o[0].index < 0)
                printf("fldcw [%08x] = %04x at %08x\n", d.o[0].disp, rd16(mem + I(d.o[0].disp)), a);
        }
        for (int o = 0; o < 8; o++) for (int r = 0; r < 2; r++) for (int x = 0; x < 256; x++) if (h[o][r][x])
            printf("x87 %02x %s %02x: %d\n", 0xd8 + o, r ? "reg" : "mem/", x, h[o][r][x]);
    }


    int nf = 0; for (uint32_t a = lo; a < hi; a++) if (is_func[I(a)] && is_insn[I(a)] == 1) nf++;
    Func *fs = calloc(nf, sizeof *fs); int k = 0;
    for (uint32_t a = lo; a < hi; a++) if (is_func[I(a)] && is_insn[I(a)] == 1) fs[k++].a = a;
    int nleaf = 0, nok = 0, nemit = 0, nhook = 0, ncall = 0, nfpu = 0, ndep = 0, nefail = 0;
    for (int i = 0; i < nf; i++) {
        collect(&fs[i]);
        if (fs[i].leaf) nleaf++;
        if (!fs[i].ok && fs[i].why_op >= 0) unsup_hist[fs[i].why_op]++;
        if (fs[i].ok) nok++;
    }
    FILE *out = fopen(argv[2], "w"); if (!out) { printf("cannot write %s\n", argv[2]); return 1; }
    P("/* Generated by tools/s2rc.c from S2_3DFX.EXE - do not edit. */\n#include \"rc_runtime.h\"\n"
                 "/* placed after the 1 MB DOS window (.text$zdos), which must stay near the image start */\n"
                 "#pragma clang section text=\".text$zrc\"\n");
    size_t hdr = obn;
    /* emission in call order: a function is emitted once every function it
     * calls is (direct calls only; recursion is never emitted) */
    g_fs = fs; g_nf = nf;
    for (int i = 0; i < nf; i++) fs[i].st = fs[i].ok ? 0 : -1;
    /* text decoded as code (import names etc. are pointed to by relocations in the code object): a
     * function whose first 12 bytes are printable ASCII is not emitted (its hook would corrupt the text) */
    for (int i = 0; i < nf; i++) { int k = 0; while (k < 12 && mem[I(fs[i].a) + k] >= 0x20 && mem[I(fs[i].a) + k] < 0x7f) k++;
        if (k == 12) { if (fs[i].st == 0 && getenv("S2RCWHY")) printf("text: %08x %.12s\n", fs[i].a, (const char *)mem + I(fs[i].a)); fs[i].st = -1; } }
    for (int pass = 0, changed = 1; changed; pass++) {
        changed = 0;
        for (int i = 0; i < nf; i++) if (fs[i].st == 0) {
            int ready = 1;
            for (int j = 0; j < fs[i].ninsn; j++) if ((fs[i].ins[j].flow == F_CALL && fs[i].ins[j].kind != KD_DYNCALL) || fs[i].ins[j].kind == KD_TAIL) {
                Func *g = callee(fs[i].ins[j].tgt);
                if (g && g->st == 0 && g != &fs[i]) ready = 0;
            }
            if (!ready) continue;
            fs[i].st = emit_func(&fs[i]) ? 1 : -1; changed = 1;
            if (fs[i].st < 0) { nefail++; if (getenv("S2RCWHY")) printf("emit failed: %08x\n", fs[i].a); }
            if (fs[i].st == 1) { nemit++; if (!fs[i].leaf) ncall++; if (fs[i].fpu) nfpu++; }
        }
    }
    for (int i = 0; i < nf; i++) if (fs[i].st == 0) {         /* recursive groups: break the cycle */
        for (int j = 0; j < fs[i].ninsn; j++) if ((fs[i].ins[j].flow == F_CALL && fs[i].ins[j].kind != KD_DYNCALL) || fs[i].ins[j].kind == KD_TAIL) {
            Func *g = callee(fs[i].ins[j].tgt); if (g && g->st == 0 && g != &fs[i]) g->st = -2; }
        int st = emit_func(&fs[i]) ? 1 : -1;
        for (int j = 0; j < nf; j++) if (fs[j].st == -2) fs[j].st = 0;
        fs[i].st = st; if (st == 1) { nemit++; if (!fs[i].leaf) ncall++; if (fs[i].fpu) nfpu++; } else nefail++;
    }
    int *emitted = calloc(nf, sizeof(int));
    for (int i = 0; i < nf; i++) emitted[i] = fs[i].st == 1;
    { int pend = 0; for (int i = 0; i < nf; i++) if (fs[i].st == 0) pend++;
      printf("not emitted: %d failed in the emitter, %d waiting; %d native instruction sites, %d calls / tail jumps to original code\n", nefail, pend, nnat, n_native_calls); (void)ndep; }
    P("\nconst RcFunc rc_funcs[] = {\n");
    for (int i = 0; i < nf; i++) if (emitted[i]) { P("    { 0x%x, 0x%x, %d, rc_%08x, &rc_off_%08x },\n", fs[i].a, fs[i].span_hi - fs[i].span_lo, fs[i].hooklen, fs[i].a, fs[i].a); nhook++; }
    P("    { 0, 0, 0, 0, 0 }\n};\nconst int rc_nfuncs = %d;\n", nhook);
    P("\nconst RcNative rc_natives[] = {\n");
    for (int i = 0; i < nnat; i++) P("    { 0x%x, %d },\n", nat[i].a, nat[i].len);
    P("    { 0, 0 }\n};\nconst int rc_nnatives = %d;\n", nnat);
    fwrite(ob, 1, hdr, out);
    for (int i = 0; i < nf; i++) if (emitted[i]) fprintf(out, "void rc_%08x(RcCpu *c);\n", fs[i].a);   /* prototypes */
    fwrite(ob + hdr, 1, obn - hdr, out); fclose(out);
    printf("functions %d (leaf %d), all instructions supported %d, emitted %d (%d with calls, %d with x87) -> %s\n", nf, nleaf, nok, nemit, ncall, nfpu, argv[2]);
    for (int i = 3; i < argc; i++) if (!strcmp(argv[i], "--split")) return split_out(argv[1], argv[2]);
    printf("first unsupported opcode per function (top 25):\n");
    for (int t = 0; t < 25; t++) {
        int best = -1; for (int o = 0; o < 512; o++) if (unsup_hist[o] && (best < 0 || unsup_hist[o] > unsup_hist[best])) best = o;
        if (best < 0) break;
        printf("  %s%02x: %d\n", best & 0x100 ? "0f " : "", best & 0xff, unsup_hist[best]); unsup_hist[best] = 0;
    }
    /* --who <S2N log>: map the original-code addresses logged by the S2RCNX tracer
     * ("rc: nx: <LE> <count>") to their functions, with the reason each is not C */
    for (int i = 3; i + 1 < argc; i++) if (!strcmp(argv[i], "--who")) {
        FILE *lf = fopen(argv[i + 1], "r"); if (!lf) { printf("cannot read %s\n", argv[i + 1]); break; }
        uint32_t *tot = calloc(nf, 4), *nad = calloc(nf, 4), *first = calloc(nf, 4); char ln[512]; int nun = 0;
        printf("who: original code executed (S2RCNX), by function:\n");
        while (fgets(ln, sizeof ln, lf)) {
            char *p = strstr(ln, "rc: nx: "); unsigned le, cnt;
            if (!p || sscanf(p + 8, "%x %u", &le, &cnt) != 2 || strchr(p + 8, ',')) continue;
            int best = -1;
            for (int f = 0; f < nf && best < 0; f++) for (int j = 0; j < fs[f].ninsn; j++)
                if (le >= fs[f].ins[j].a && le < fs[f].ins[j].a + (uint32_t)fs[f].ins[j].len) { best = f; break; }
            if (best < 0) { printf("  unowned %08x x%u\n", le, cnt); nun++; continue; }
            if (!nad[best]++) first[best] = le;
            tot[best] += cnt;
        }
        fclose(lf);
        int nfun = 0, by[8] = {0};
        for (int f = 0; f < nf; f++) if (nad[f]) {
            const char *why; char wb[32]; int k;
            if (emitted[f]) { why = "emitted (patched/off, hook entry, or slot)"; k = 0; }
            else if (fs[f].segds) { why = "loads SS (or DS in an unusual form)"; k = 1; }
            else if (!fs[f].ok && fs[f].why_op >= 0) { sprintf(wb, "unsupported opcode %s%02x", fs[f].why_op & 0x100 ? "0f " : "", fs[f].why_op & 0xff); why = wb; k = 2; }
            else if (!fs[f].ok) { why = "decode stop / leaves code object / jump table"; k = 3; }
            else { why = "emitter failure or text"; k = 4; }
            by[k]++; nfun++;
            printf("  %08x x%-9u %3u addr (first %08x) %s\n", fs[f].a, tot[f], nad[f], first[f], why);
        }
        printf("who: %d functions (emitted %d, DS/SS %d, opcode %d, decode/jtab %d, emitter %d), %d unowned addresses\n",
               nfun, by[0], by[1], by[2], by[3], by[4], nun);
    }
    if (list) for (int i = 0; i < nf; i++) if (emitted[i]) printf("  %08x %d insns span %u hook %d\n", fs[i].a, fs[i].ninsn, fs[i].span_hi - fs[i].span_lo, fs[i].hooklen);
    return 0;
}
