/* World dump (new-renderer feasibility, 2026-12-05). Reads the loaded track from guest memory
 * and writes it as a Wavefront .obj plus a statistics file, to see how much world there is and
 * whether the format can feed a renderer that draws the world itself.
 *
 * Off by default. env S2DUMPWORLD=1: dump every newly loaded world once, 150 frames after its
 * grid appears (the demo track, then each race's), as world_NN.obj / world_NN.txt in the game
 * folder. The remote command "world" (in <exe>.cmd) dumps the current one at the next frame.
 *
 * Layout (same engine as Screamer Rally; offsets confirmed there, addresses found in S2_3DFX.EXE
 * by the loaders 54e6b (models) and 5501a / 55085 (grid)):
 *   [0x133710] grid: 256 row pointers (-1 = none), row = 256 cell pointers; cell =
 *     (coord + 0x100000) >> 13, rows z, columns x. Cell: +00 list 0 (track sections), +04 list 1
 *     (scenery), objects 0x40 bytes, counts +14 / +18; +10 visible cells, count +24.
 *   object: +00 model index, +04 flags (0x8000 faces the camera), +08 x, +0C y, +10 z (y up),
 *     +14 / +18 / +1C angles (11 bits).
 *   [0x154760] model pointer table (-1 ends it). model: +14 part count, +18 + 0x34 L + 4 i =
 *     offset of part slot i at level L (0 = most detailed) from the model, +B4 material base.
 *   part: +0C placement offset (model-relative, read from the level-0 part), +1C vertex list
 *     (int16 x y z, ends with x = 0x7FFF), +28 16 polygon orders (part-relative; int16 polygon
 *     offsets from the part, end <= 0), +68 name.
 *   polygon: +04 material word, +06 vertex count, +08 int16 vertex offsets (6 per vertex).
 *   placement: angles +04 / +08 / +0C, position +10 / +14 / +18.
 *   world = Ro (Rp v + tp) + to. */
#include "runtime.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#define _mkdir(p) mkdir((p), 0755)
#endif

uint32_t va_to_lin_pub(uint32_t va);
extern char shot_dir[];
int sim_in_race(void);

volatile int world_dump_request;

static int okr(uint32_t lin, uint32_t len)
{
    uint32_t e = lin + len;
    if (e < lin) return 0;
    if (lin >= 0x10000 && e <= 0x110000) return 1;
    if (lin >= rt.img.lo && e <= rt.img.hi) return 1;
    if (lin >= rt_heap_base && e <= rt_heap_base + HEAP_SIZE) return 1;
    return 0;
}
static uint32_t r32(uint32_t lin) { uint32_t v = 0; if (okr(lin, 4)) memcpy(&v, LIN(lin), 4); return v; }
static int16_t r16(uint32_t lin) { int16_t v = 0; if (okr(lin, 2)) memcpy(&v, LIN(lin), 2); return v; }

/* sine without libm: 2048 steps per turn, Taylor series on [-pi/2, pi/2] */
static double sintab[2048];
static void sin_init(void)
{
    if (sintab[512] != 0) return;
    for (int i = 0; i < 2048; i++) {
        double x = (double)i * 6.283185307179586 / 2048.0;
        if (x > 3.141592653589793) x -= 6.283185307179586;
        if (x > 1.5707963267948966) x = 3.141592653589793 - x;
        if (x < -1.5707963267948966) x = -3.141592653589793 - x;
        double t = x, s = x, x2 = x * x;
        for (int k = 1; k < 12; k++) { t *= -x2 / ((2 * k) * (2 * k + 1)); s += t; }
        sintab[i] = s;
    }
}
static void rot(int a0, int a1, int a2, double r[9])
{
    double A = sintab[a0 & 2047], B = sintab[(a0 + 512) & 2047], C = sintab[a1 & 2047], D = sintab[(a1 + 512) & 2047];
    double E = sintab[a2 & 2047], F = sintab[(a2 + 512) & 2047];
    r[0] = F * D - A * C * E; r[1] = B * E; r[2] = A * D * E + C * F;
    r[3] = -(A * C * F + D * E); r[4] = B * F; r[5] = A * D * F - C * E;
    r[6] = -B * C; r[7] = -A; r[8] = B * D;
}
static void xf(const double r[9], const double t[3], const double v[3], double o[3])
{
    o[0] = r[0] * v[0] + r[3] * v[1] + r[6] * v[2] + t[0];
    o[1] = r[1] * v[0] + r[4] * v[1] + r[7] * v[2] + t[1];
    o[2] = r[2] * v[0] + r[5] * v[1] + r[8] * v[2] + t[2];
}

#define MAXV 4096
#define MAXP 4096
#define MAXMODELS 8192
typedef struct { int used, nobj, list, cell_r, cell_c; char name[24]; int npoly[3], nvert[3], parts, multi, placed; } ModelStat;
static ModelStat *ms;


/* polygons of a part = union of its 16 orders; returns the count, offsets in out[] */
static int part_polys(uint32_t part, uint16_t *out, int *bad)
{
    int n = 0;
    for (int k = 0; k < 16; k++) {
        uint32_t ord = part + r32(part + 0x28 + 4 * k);
        for (int j = 0; j < 4096 && n < MAXP; j++) {
            int16_t off = r16(ord + 2 * j);
            if (off <= 0) break;
            out[n++] = (uint16_t)off;
        }
    }
    for (int i = 1; i < n; i++) { uint16_t x = out[i]; int j = i - 1; while (j >= 0 && out[j] > x) { out[j + 1] = out[j]; j--; } out[j + 1] = x; }
    int m = 0;
    for (int i = 0; i < n; i++) if (!m || out[m - 1] != out[i]) out[m++] = out[i];
    (void)bad;
    return m;
}
static int part_verts(uint32_t model, uint32_t part, int16_t (*v)[3])
{
    uint32_t vl = model + r32(part + 0x1c);
    int n = 0;
    while (n < MAXV) {
        int16_t x = r16(vl + 6 * n);
        if (x == 0x7fff || !okr(vl + 6 * n, 6)) break;
        v[n][0] = x; v[n][1] = r16(vl + 6 * n + 2); v[n][2] = r16(vl + 6 * n + 4);
        n++;
    }
    return n;
}

/* ---- NR1: materials and textures (2026-12-05). Same layout as Screamer Rally (textures.md):
 *   material entry = material base (model +B4, at draw time in [0x15476c]) + (polygon word & ~0xF);
 *     the low 4 bits pick a variant: draw routine = [0x7b310 + entry type + (word & 0xF)] (7d43c).
 *   entry (20h): +00 type (10h opaque, 40h colour key, 80h no texture, A0h reflection, 100h alpha,
 *     120h alpha + special colours), +04 frame list offset from the base (0 = none), +08 / +0C size.
 *   frame list: {count, word1, id[count]}; frame = count * p >> 14 (p = [0x7d5c4]), see cc354.
 *   texture record table [0x154da4], 38h bytes per id, BF8h ids (loader 557fd): +00 in use,
 *     +04 TMU slot, +0C palette (P8: 256 dwords 0x00RRGGBB), +14 chroma key 0x00RRGGBB,
 *     +18 GrTexInfo {small LOD, large LOD, aspect, format, data}, +2C / +30 s / t scale.
 *   uv: per vertex, int16 s, t at model + part[+24h] + vertex offset (6 bytes per vertex, d0a68);
 *     u = s / 256, v = t / 256 of the texture (Glide spans 0..256 on the larger side). */
#define REC_TAB 0x154da4u
#define NREC 0xbf8
typedef struct { uint32_t addr, flist; int type, id, frames, c565, timed; long npoly; } Mat;   /* timed: used by an object whose frame runs on the race time (+20h < 0) */   /* c565: flat colour of a type 80h polygon, else -1 */
#define MAXMAT 4096
static Mat *mats; static int nmat;
typedef struct { int w, h, fmt, ok; uint32_t key; uint8_t *rgba; int keyed, nr3key; uint32_t sig; unsigned vgen; } Tex;
static Tex *texs;

/* frame of a material's frame list as the game picks it for the object being drawn (83ee4 + cc354): phase = object +20h >> 2
 * (+20h >= 80000h: tunnel light flags, phase & FFFFh); frame = count * phase >> 14. A negative +20h runs on the race time
 * ([0x154770] & 3FFFh): animated, decoded at its first frame. Screamer 1 tracks pick lit / unlit pictures this way (8 frames,
 * 0-3 one picture, 4-7 the other): the tunnel road lines (2026-12-21). One material entry per (material, frame). */
static int32_t mat_phase;   /* of the current object; 0 = first frame */
static int mat_timed;       /* the current object's frame runs on the race time */
static int32_t obj_phase(uint32_t o)
{
    int32_t v = (int32_t)r32(o + 0x20);
    mat_timed = v < 0;
    if (v < 0) return 0;
    int32_t p = v >> 2;
    if (p & 0x60000) p &= 0xffff;
    return p;
}
/* poly: the polygon; a type 80h (untextured) polygon is drawn in the RGB565 colour of its word +2 (d1fec stores it in the
 * draw parameters +0Ch, cd110 sets it as the constant colour): one material entry per colour. */
static int mat_find(uint32_t mb, int word, uint32_t poly)
{
    uint32_t a = mb + (uint32_t)(word & ~15);
    int c565 = okr(a, 4) && r32(a) == 0x80 && poly ? (int)(uint16_t)r16(poly + 2) : -1;
    int id = -1, cnt = 0; uint32_t flo = r32(a + 4);
    if (flo && okr(mb + flo, 12)) {
        cnt = (int)r32(mb + flo);
        if (cnt > 0 && cnt < 4096) {
            int fr = (int)(((int64_t)cnt * mat_phase) >> 14); if (fr >= cnt) fr = cnt - 1; if (fr < 0) fr = 0;
            if (!okr(mb + flo + 8 + 4 * (uint32_t)fr, 4)) fr = 0;
            uint32_t v = r32(mb + flo + 8 + 4 * (uint32_t)fr); if (v < NREC) id = (int)v;
        }
    }
    for (int i = 0; i < nmat; i++) if (mats[i].addr == a && mats[i].id == id && mats[i].c565 == c565) { if (mat_timed && cnt > 1) mats[i].timed = 1; return i; }
    if (nmat >= MAXMAT) return -1;
    Mat *m = &mats[nmat]; memset(m, 0, sizeof *m);
    m->addr = a; m->type = (int)r32(a); m->id = id; m->frames = cnt; m->c565 = c565; m->timed = mat_timed && cnt > 1; m->flist = flo ? mb + flo : 0;
    return nmat++;
}

/* decode a texture record to RGBA (no chroma key applied) */
static int tex_ncrop;
unsigned world_tex_gen;   /* bumped when a new world / scene is decoded */
/* content signature of a texture record: its words and its source texels (+ palette). The game reuses ids with new
 * content between screens; a decode is kept as long as this matches (user 2026-12-20, garage stutter: every rebuild of
 * the garage scene threw all decodes away, and the cars re-decoded and reloaded their HD pictures). */
static uint32_t tex_rec_sig(uint32_t rec)
{
    uint32_t h = 2166136261u;
    static const uint8_t words[] = { 0x0c, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30 };   /* not +04 (texture memory slot: changes as the game uploads) */
    for (unsigned q = 0; q < sizeof words; q++) { uint32_t v = r32(rec + words[q]); for (int k = 0; k < 4; k++) h = (h ^ (v >> (8 * k) & 255)) * 16777619u; }
    int lod = (int)r32(rec + 0x1c), asp = (int)r32(rec + 0x20), fmt = (int)r32(rec + 0x24);
    if (lod < 0 || lod > 8 || asp < 0 || asp > 6) return h;
    int big = 256 >> lod, w = asp <= 3 ? big : big >> (asp - 3), hh = asp >= 3 ? big : big >> (3 - asp);
    uint32_t n = (uint32_t)((w < 1 ? 1 : w) * (hh < 1 ? 1 : hh) * (fmt < 8 ? 1 : 2)), data = r32(rec + 0x28), pal = r32(rec + 0x0c);
    if (okr(data, n)) { const uint8_t *p = LIN(data); for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u; }
    if (fmt == 5 && okr(pal, 1024)) { const uint8_t *p = LIN(pal); for (uint32_t i = 0; i < 1024; i++) h = (h ^ p[i]) * 16777619u; }
    return h;
}
long world_sig_calls, world_decodes;
/* 1 when the game's record or texels of id changed since its decode (menus load texture pages after the world) */
int world_tex_stale(int id)
{
    if (id < 0 || id >= NREC || !texs || !texs[id].ok) return 0;
    uint32_t rec = va_to_lin_pub(REC_TAB) + 0x38u * (uint32_t)id;
    return okr(rec, 0x38) && tex_rec_sig(rec) != texs[id].sig;
}
uint32_t world_tex_sig(int id) { return id >= 0 && id < NREC && texs && texs[id].ok > 0 ? texs[id].sig : 0; }
static Tex *tex_get(int id)
{
    if (id < 0 || id >= NREC) return 0;
    Tex *t = &texs[id];
    uint32_t rec = va_to_lin_pub(REC_TAB) + 0x38u * (uint32_t)id;
    if (t->ok && t->vgen == world_tex_gen) return t->ok > 0 ? t : 0;
    uint32_t sig = okr(rec, 0x38) ? tex_rec_sig(rec) : 0; world_sig_calls++;
    if (t->ok && t->sig == sig) { t->vgen = world_tex_gen; return t->ok > 0 ? t : 0; }   /* unchanged since its decode */
    free(t->rgba); memset(t, 0, sizeof *t); t->sig = sig; t->vgen = world_tex_gen; world_decodes++;
    t->ok = -1;
    if (!okr(rec, 0x38) || r32(rec) == 0) return 0;
    int lod = (int)r32(rec + 0x1c), asp = (int)r32(rec + 0x20), fmt = (int)r32(rec + 0x24);
    uint32_t pal = r32(rec + 0x0c), data = r32(rec + 0x28);
    if (lod < 0 || lod > 8 || asp < 0 || asp > 6) { static int lg; if (lg++ < 30) LOG("texfail: id %d use %u lod %d asp %d fmt %d data %08x", id, r32(rec), lod, asp, fmt, r32(rec + 0x28)); return 0; }
    int big = 256 >> lod, w = asp <= 3 ? big : big >> (asp - 3), h = asp >= 3 ? big : big >> (3 - asp);
    if (w < 1) w = 1; if (h < 1) h = 1;
    int bpp = fmt < 8 ? 1 : 2;
    if (!okr(data, (uint32_t)(w * h * bpp)) || (fmt == 5 && !okr(pal, 1024))) { static int lg; if (lg++ < 30) LOG("texfail2: id %d %dx%d fmt %d data %08x pal %08x", id, w, h, fmt, data, pal); return 0; }
    const uint8_t *s = LIN(data);
    t->w = w; t->h = h; t->fmt = fmt; t->key = r32(rec + 0x14) & 0xffffff;
    t->rgba = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h; i++) {
        uint32_t r = 255, g = 0, b = 255, a = 255, p;
        switch (fmt) {
        case 5: memcpy(&p, LIN(pal + 4u * s[i]), 4); r = (p >> 16) & 255; g = (p >> 8) & 255; b = p & 255; break;
        case 10: p = s[2 * i] | s[2 * i + 1] << 8; r = (p >> 11) << 3; g = ((p >> 5) & 63) << 2; b = (p & 31) << 3; break;
        case 11: p = s[2 * i] | s[2 * i + 1] << 8; r = ((p >> 10) & 31) << 3; g = ((p >> 5) & 31) << 3; b = (p & 31) << 3; a = p & 0x8000 ? 255 : 0; break;
        case 12: p = s[2 * i] | s[2 * i + 1] << 8; a = (p >> 12) * 17; r = ((p >> 8) & 15) * 17; g = ((p >> 4) & 15) * 17; b = (p & 15) * 17; break;
        default: break;   /* unknown format: magenta */
        }
        t->rgba[4 * i] = (uint8_t)r; t->rgba[4 * i + 1] = (uint8_t)g; t->rgba[4 * i + 2] = (uint8_t)b; t->rgba[4 * i + 3] = (uint8_t)a;
    }
    {   /* the part the game samples (user 2026-12-20, green strip in a garage): a picture that is no Glide shape (128x8)
         * sits in the next one (128x16, aspect 8:1) and the record's s / t scale (+2C / +30, 1/16 here) keeps the game's
         * texture coordinates (0..256) inside it; the rest of the box is the next picture's data. uv = s / 256 spans the
         * used part: keep only that part. */
        float ss = 1, ts = 1; uint32_t a2c = r32(rec + 0x2c), a30 = r32(rec + 0x30); memcpy(&ss, &a2c, 4); memcpy(&ts, &a30, 4);
        int big2 = w > h ? w : h, uw = w, uh = h;
        if (ss > 0 && ss < 4) { uw = (int)(ss * big2 + 0.5f); if (uw > w || uw < 1) uw = w; }
        if (ts > 0 && ts < 4) { uh = (int)(ts * big2 + 0.5f); if (uh > h || uh < 1) uh = h; }
        if (uw < w || uh < h) {
            for (int y = 0; y < uh; y++) memmove(t->rgba + 4 * (size_t)y * uw, t->rgba + 4 * (size_t)y * w, 4 * (size_t)uw);
            void glide_tex_used(const uint8_t *, int, int, int, int, int); glide_tex_used(s, w, h, fmt, uw, uh);
            t->w = uw; t->h = uh; if (tex_ncrop++ < 20) LOG("texture %d: %dx%d box, the game samples %dx%d (record scale %g %g)", id, w, h, uw, uh, ss, ts);
        } }
    t->ok = 1;
    return t;
}
static int tex_keyhit(const Tex *t, const uint8_t *px)
{
    /* the stored key is the 888 value of palette entry 0; texels went through 565 (low bits 0) */
    uint32_t k = t->key;
    return (px[0] & 0xf8) == ((k >> 16) & 0xf8) && (px[1] & 0xfc) == ((k >> 8) & 0xfc) && (px[2] & 0xf8) == (k & 0xf8);
}
static int mat_alpha(int type) { return type == 0x40 || type == 0x100 || type == 0x120; }

static void write_tga(const char *path, const Tex *t)
{
    FILE *f = fopen(path, "wb"); if (!f) return;
    uint8_t hd[18] = { 0, 0, 2 }; hd[12] = (uint8_t)t->w; hd[13] = (uint8_t)(t->w >> 8); hd[14] = (uint8_t)t->h; hd[15] = (uint8_t)(t->h >> 8);
    hd[16] = 32; hd[17] = 0x28;   /* top-left origin, 8 alpha bits */
    fwrite(hd, 1, 18, f);
    for (int i = 0; i < t->w * t->h; i++) {
        const uint8_t *p = t->rgba + 4 * i;
        uint8_t o[4] = { p[2], p[1], p[0], p[3] };
        if (t->keyed && tex_keyhit(t, p)) o[3] = 0;
        fwrite(o, 1, 4, f);
    }
    if (f) fclose(f);
}
static void write_bmp(const char *path, const uint8_t *rgb, int w, int h)
{
    FILE *f = fopen(path, "wb"); if (!f) return;
    int row = (w * 3 + 3) & ~3; uint32_t sz = 54u + (uint32_t)row * h;
    uint8_t hd[54] = { 'B', 'M' };
    memcpy(hd + 2, &sz, 4); hd[10] = 54; hd[14] = 40; memcpy(hd + 18, &w, 4); int nh = -h; memcpy(hd + 22, &nh, 4);
    hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, f);
    uint8_t *line = calloc(1, (size_t)row);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) { const uint8_t *p = rgb + 3 * ((size_t)y * w + x); line[3 * x] = p[2]; line[3 * x + 1] = p[1]; line[3 * x + 2] = p[0]; }
        fwrite(line, 1, (size_t)row, f);
    }
    free(line); fclose(f);
}

/* triangles kept for the textured top view: world x, y, z, u, v per corner + material */
typedef struct { float p[3][5]; int mat, cell, obj; } Tri;
/* NR3: one entry per cell object: address, placement at decode time (x y z, 3 angles), special =
 * left to the game (1 camera-facing, multi-part or animated model, 2 material other than 10h / 40h) */
typedef struct { uint32_t addr; int32_t snap[6]; int special; } WObj;
static WObj *wobj; static int nwobj, capwobj, cur_obj;
static Tri *tris; static long ntris, captris;
static void tri_add(const double w[3][3], const float uv[3][2], int mat, int cell)
{
    if (ntris == captris) { captris = captris ? captris * 2 : 65536; tris = realloc(tris, sizeof *tris * (size_t)captris); }
    Tri *t = &tris[ntris++];
    for (int k = 0; k < 3; k++) { t->p[k][0] = (float)w[k][0]; t->p[k][1] = (float)w[k][1]; t->p[k][2] = (float)w[k][2]; t->p[k][3] = uv[k][0]; t->p[k][4] = uv[k][1]; }
    t->mat = mat; t->cell = cell; t->obj = cur_obj;
}
/* NR2 (nrcam.c): decoded world triangles of the last dump, world space (y up) */
long world_tri_count(void) { return ntris; }
const float *world_tri_vertex(long i, int k) { return tris[i].p[k]; }
/* NR3: x, y, z, u, v of vertex k; material index; material type / texture; texture RGBA
 * (key texels set to the key colour with alpha 0 for colour-keyed types); world object ranges */
const float *world_tri_vert5(long i, int k) { return tris[i].p[k]; }
int world_tri_mat(long i) { return tris[i].mat; }
int world_tri_cell(long i) { return tris[i].cell; }   /* grid row (z) << 8 | column (x) */
int world_tri_obj(long i) { return tris[i].obj; }
int world_obj_count(void) { return nwobj; }
uint32_t world_obj_addr(int i, int32_t snap[6], int *special) { memcpy(snap, wobj[i].snap, sizeof wobj[i].snap); *special = wobj[i].special; return wobj[i].addr; }
int world_mat_count(void) { return nmat; }
int world_mat_info(int mi, int *type, int *tex) { if (mi < 0 || mi >= nmat) return 0; *type = mats[mi].type; *tex = mats[mi].id; return 1; }
/* animated material (frame list on the race time): its texture id now, as the game picks it (83ee4: phase = [0x154770] & 3FFFh,
 * cc354: frame = count * phase >> 14); -1 = not animated */
int world_mat_anim_id(int mi)
{
    if (mi < 0 || mi >= nmat || !mats[mi].timed || !mats[mi].flist) return -1;
    int cnt = mats[mi].frames; uint32_t fl = mats[mi].flist;
    int32_t phase = (int32_t)(r32(va_to_lin_pub(0x154770)) & 0x3fff);
    int fr = (int)(((int64_t)cnt * phase) >> 14); if (fr >= cnt) fr = cnt - 1; if (fr < 0) fr = 0;
    if (!okr(fl + 8 + 4 * (uint32_t)fr, 4)) return -1;
    uint32_t id = r32(fl + 8 + 4 * (uint32_t)fr); return id < NREC ? (int)id : -1;
}
int world_mat_flat(int mi) { return mi < 0 || mi >= nmat ? -1 : mats[mi].c565; }   /* RGB565 of a flat (80h) material, else -1 */
static int tex_keyhit(const Tex *t, const uint8_t *px);
/* model mi is the game's flat car shadow: one part, 4 vertices, all at the same height (model 711 on England, other numbers
 * on other tracks); cached per model */
int model_flat_quad(uint32_t mi)
{
    static int8_t memo[8192];
    if (mi >= 8192) return 0;
    if (memo[mi]) return memo[mi] > 0;
    memo[mi] = -1;
    uint32_t mtab = r32(va_to_lin_pub(0x154760));
    if (!okr(mtab + 4 * mi, 4)) return 0;
    uint32_t model = r32(mtab + 4 * mi);
    if (!okr(model, 0xc0) || r32(model + 0x14) != 1) return 0;
    uint32_t off = r32(model + 0x18); if (!off) return 0;
    static int16_t v[MAXV][3]; int nv = part_verts(model, model + off, v);
    if (nv != 4) return 0;
    for (int i = 1; i < 4; i++) if (v[i][1] != v[0][1]) return 0;
    memo[mi] = 1; LOG("nc3: model %u is the game's flat car shadow (1 part, 4 vertices at one height)", mi);
    return 1;
}
const uint8_t *world_tex_rgba(int id, int keyed, int *w, int *h, uint32_t *key)
{
    Tex *t = tex_get(id);
    if (!t) return 0;
    if (keyed && !t->nr3key) {
        for (int i = 0; i < t->w * t->h; i++) { uint8_t *p = t->rgba + 4 * i;
            if (tex_keyhit(t, p)) { p[0] = (uint8_t)(t->key >> 16); p[1] = (uint8_t)(t->key >> 8); p[2] = (uint8_t)t->key; p[3] = 0; } }
        t->nr3key = 1;
    }
    *w = t->w; *h = t->h; *key = t->key;
    return t->rgba;
}
void world_tex_bmp(int id, const char *path, uint32_t *info)   /* debug: a decoded texture as BMP; info = record words (fmt, lod, asp, data) */
{
    Tex *t = tex_get(id); if (!t) return;
    uint32_t rec = va_to_lin_pub(REC_TAB) + 0x38u * (uint32_t)id;
    if (info) { info[0] = r32(rec + 0x24); info[1] = r32(rec + 0x1c); info[2] = r32(rec + 0x20); info[3] = r32(rec + 0x28); }
    uint8_t *rgb = malloc((size_t)t->w * t->h * 3); for (int i = 0; i < t->w * t->h; i++) memcpy(rgb + 3 * i, t->rgba + 4 * i, 3);
    write_bmp(path, rgb, t->w, t->h); free(rgb);
}
#define MAXOBJR 8192
static uint32_t objr[MAXOBJR][2]; static int nobjr;
int world_obj_ranges(const uint32_t (**r)[2]) { *r = objr; return nobjr; }
#define wdpf(fp, ...) do { if (fp) fprintf(fp, __VA_ARGS__); } while (0)
/* orthographic top view (x right, z up on the image), highest surface wins, texture sampled
 * (affine = exact in an orthographic view), wrap, nearest texel, alpha / key tested.
 * x0, z0 = world corner (min x, max z), sc = pixels per world unit. */
static void top_view(const char *path, int S, double x0, double z0, double sc)
{
    uint8_t *img = malloc((size_t)S * S * 3); float *hb = malloc((size_t)S * S * 4);
    for (long i = 0; i < (long)S * S; i++) { hb[i] = -1e30f; img[3 * i] = 40; img[3 * i + 1] = 40; img[3 * i + 2] = 60; }
    for (long n = 0; n < ntris; n++) {
        const Tri *t = &tris[n]; const Mat *m = &mats[t->mat]; const Tex *tx = m->id >= 0 ? &texs[m->id] : 0;
        if (tx && tx->ok <= 0) tx = 0;
        float X[3], Z[3];
        for (int k = 0; k < 3; k++) { X[k] = (float)((t->p[k][0] - x0) * sc); Z[k] = (float)((z0 - t->p[k][2]) * sc); }
        float area = (X[1] - X[0]) * (Z[2] - Z[0]) - (X[2] - X[0]) * (Z[1] - Z[0]);
        if (area > -1e-6f && area < 1e-6f) continue;
        int xa = (int)(X[0] < X[1] ? (X[0] < X[2] ? X[0] : X[2]) : (X[1] < X[2] ? X[1] : X[2])), xb = (int)(X[0] > X[1] ? (X[0] > X[2] ? X[0] : X[2]) : (X[1] > X[2] ? X[1] : X[2])) + 1;
        int za = (int)(Z[0] < Z[1] ? (Z[0] < Z[2] ? Z[0] : Z[2]) : (Z[1] < Z[2] ? Z[1] : Z[2])), zb = (int)(Z[0] > Z[1] ? (Z[0] > Z[2] ? Z[0] : Z[2]) : (Z[1] > Z[2] ? Z[1] : Z[2])) + 1;
        if (xb < 0 || zb < 0 || xa >= S || za >= S) continue;
        if (xa < 0) xa = 0; if (za < 0) za = 0; if (xb > S) xb = S; if (zb > S) zb = S;
        for (int y = za; y < zb; y++) for (int x = xa; x < xb; x++) {
            float px = x + 0.5f, pz = y + 0.5f;
            float b0 = ((X[1] - px) * (Z[2] - pz) - (X[2] - px) * (Z[1] - pz)) / area;
            float b1 = ((X[2] - px) * (Z[0] - pz) - (X[0] - px) * (Z[2] - pz)) / area;
            float b2 = 1 - b0 - b1;
            if (b0 < 0 || b1 < 0 || b2 < 0) continue;
            float hgt = b0 * t->p[0][1] + b1 * t->p[1][1] + b2 * t->p[2][1];
            long o = (long)y * S + x;
            if (hgt <= hb[o]) continue;
            uint8_t c[3] = { 160, 160, 160 };
            if (tx) {
                float u = b0 * t->p[0][3] + b1 * t->p[1][3] + b2 * t->p[2][3], v = b0 * t->p[0][4] + b1 * t->p[1][4] + b2 * t->p[2][4];
                int tu = (int)(u * tx->w) % tx->w, tv = (int)(v * tx->h) % tx->h; if (tu < 0) tu += tx->w; if (tv < 0) tv += tx->h;
                const uint8_t *p = tx->rgba + 4 * ((size_t)tv * tx->w + tu);
                if (p[3] < 128) continue;
                if (m->type == 0x40 && tex_keyhit(tx, p)) continue;
                c[0] = p[0]; c[1] = p[1]; c[2] = p[2];
            }
            hb[o] = hgt; img[3 * o] = c[0]; img[3 * o + 1] = c[1]; img[3 * o + 2] = c[2];
        }
    }
    write_bmp(path, img, S, S);
    free(img); free(hb);
}

/* ---- watertight world (user 2026-12-20: "on aime pas les pansements, vraie correction"). The 1996 models are not
 * watertight: corners of neighbouring polygons differ by rounding, and many corners lie in the middle of a neighbour's
 * edge (T-junctions). The rasteriser then leaves sub-pixel cracks (the sky shows through). Once per decoded world:
 *   1 weld: corners closer than WELD_EPS take one position (the first seen);
 *   2 T-junctions: a corner within TJ_EPS of another triangle's edge (strictly inside it) splits that edge: the new
 *     corner takes the neighbour's exact position and the uv interpolated along the triangle's own edge; a triangle with
 *     splits on one edge is fanned from the opposite corner, on several edges from its centroid.
 * env S2WELD=0: off (A/B). Track sections, scenery and objects alike (one triangle list). */
#define WELD_EPS 0.75f
#define TJ_EPS 1.5f
#define WCELL 64.0f
typedef struct { float x, y, z; int next; } WPt;
static WPt *wpts; static int nwpts, capwpts; static int *whash; static int whsize;
static uint32_t whash_of(int32_t a, int32_t b, int32_t c) { return ((uint32_t)a * 73856093u ^ (uint32_t)b * 19349663u ^ (uint32_t)c * 83492791u) & (uint32_t)(whsize - 1); }
static int wcell(float v) { return (int)floorf(v / WCELL); }
/* the point index within eps of p, or -1; add = 1 adds p when none */
static int wpt_find(const float *p, float eps, int add)
{
    int cx = wcell(p[0]), cy = wcell(p[1]), cz = wcell(p[2]);
    for (int dx = -1; dx <= 1; dx++) for (int dy = -1; dy <= 1; dy++) for (int dz = -1; dz <= 1; dz++)
        for (int i = whash[whash_of(cx + dx, cy + dy, cz + dz)]; i >= 0; i = wpts[i].next) {
            if (wcell(wpts[i].x) != cx + dx || wcell(wpts[i].y) != cy + dy || wcell(wpts[i].z) != cz + dz) continue;
            float ex = wpts[i].x - p[0], ey = wpts[i].y - p[1], ez = wpts[i].z - p[2];
            if (ex * ex + ey * ey + ez * ez <= eps * eps) return i;
        }
    if (!add) return -1;
    if (nwpts == capwpts) { capwpts = capwpts ? capwpts * 2 : 65536; wpts = realloc(wpts, sizeof *wpts * (size_t)capwpts); }
    uint32_t h = whash_of(cx, cy, cz); wpts[nwpts].x = p[0]; wpts[nwpts].y = p[1]; wpts[nwpts].z = p[2]; wpts[nwpts].next = whash[h]; whash[h] = nwpts;
    return nwpts++;
}
typedef struct { float t; int pi; } WSplit;
static void world_weld(void)
{
    static int on = -1; if (on < 0) { const char *e = getenv("S2WELD"); on = e ? atoi(e) : 1; }
    if (!on || !ntris) return;
    extern uint32_t host_ticks_ms(void); uint32_t t0 = host_ticks_ms();
    whsize = 1; while (whsize < ntris * 4) whsize <<= 1;
    free(whash); whash = malloc(sizeof *whash * (size_t)whsize); for (int i = 0; i < whsize; i++) whash[i] = -1; nwpts = 0;
    /* 1 weld */
    long moved = 0; int *vi = malloc(sizeof *vi * (size_t)ntris * 3);
    for (long t = 0; t < ntris; t++) for (int k = 0; k < 3; k++) {
        float *p = tris[t].p[k]; int i = wpt_find(p, WELD_EPS, 1);
        if (wpts[i].x != p[0] || wpts[i].y != p[1] || wpts[i].z != p[2]) { p[0] = wpts[i].x; p[1] = wpts[i].y; p[2] = wpts[i].z; moved++; }
        vi[t * 3 + k] = i;
    }
    /* 2 T-junctions: for each edge, the points near its segment (cells walked along it) */
    long nt0 = ntris, nsplit_tris = 0, npts_in = 0, ndegen = 0;
    WSplit sp[3][64]; int nsp[3];
    for (long t = 0; t < nt0; t++) {
        int any = 0;
        for (int e = 0; e < 3; e++) {
            nsp[e] = 0;
            const float *a = tris[t].p[e], *b = tris[t].p[(e + 1) % 3];
            float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, L2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            if (L2 < 4 * TJ_EPS * TJ_EPS) continue;
            float L = (float)sqrt((double)L2); int steps = (int)(L / (WCELL * 0.5f)) + 1;
            int ia = vi[t * 3 + e], ib = vi[t * 3 + (e + 1) % 3], ic = vi[t * 3 + (e + 2) % 3];
            int lastc[3] = { 0x7fffffff, 0, 0 };
            for (int s_ = 0; s_ <= steps; s_++) {
                float q[3] = { a[0] + d[0] * s_ / steps, a[1] + d[1] * s_ / steps, a[2] + d[2] * s_ / steps };
                int cx = wcell(q[0]), cy = wcell(q[1]), cz = wcell(q[2]);
                if (cx == lastc[0] && cy == lastc[1] && cz == lastc[2]) continue;
                lastc[0] = cx; lastc[1] = cy; lastc[2] = cz;
                for (int dx = -1; dx <= 1; dx++) for (int dy = -1; dy <= 1; dy++) for (int dz = -1; dz <= 1; dz++)
                    for (int i = whash[whash_of(cx + dx, cy + dy, cz + dz)]; i >= 0; i = wpts[i].next) {
                        if (i == ia || i == ib || i == ic) continue;
                        if (wcell(wpts[i].x) != cx + dx || wcell(wpts[i].y) != cy + dy || wcell(wpts[i].z) != cz + dz) continue;
                        float w[3] = { wpts[i].x - a[0], wpts[i].y - a[1], wpts[i].z - a[2] };
                        float u = (w[0] * d[0] + w[1] * d[1] + w[2] * d[2]) / L2;
                        if (u * L <= TJ_EPS || (1 - u) * L <= TJ_EPS) continue;
                        float o[3] = { w[0] - u * d[0], w[1] - u * d[1], w[2] - u * d[2] };
                        if (o[0] * o[0] + o[1] * o[1] + o[2] * o[2] > TJ_EPS * TJ_EPS) continue;
                        int dup = 0; for (int j = 0; j < nsp[e]; j++) if (sp[e][j].pi == i) dup = 1;
                        if (!dup && nsp[e] < 64) { sp[e][nsp[e]].t = u; sp[e][nsp[e]].pi = i; nsp[e]++; }
                    }
            }
            if (nsp[e]) { for (int j = 1; j < nsp[e]; j++) { WSplit k_ = sp[e][j]; int m_ = j - 1; while (m_ >= 0 && sp[e][m_].t > k_.t) { sp[e][m_ + 1] = sp[e][m_]; m_--; } sp[e][m_ + 1] = k_; } any = 1; }
        }
        if (!any) continue;
        /* the boundary loop: corner e, its edge's split points, ... (positions = the points, uv along the edge) */
        float loop[3 * 65][5]; int nl = 0, edges_with = 0, which = -1;
        Tri src = tris[t];
        for (int e = 0; e < 3; e++) {
            memcpy(loop[nl++], src.p[e], sizeof loop[0]);
            if (nsp[e]) { edges_with++; which = e; }
            const float *a = src.p[e], *b = src.p[(e + 1) % 3];
            for (int j = 0; j < nsp[e]; j++) { float u = sp[e][j].t; WPt *q = &wpts[sp[e][j].pi];
                loop[nl][0] = q->x; loop[nl][1] = q->y; loop[nl][2] = q->z; loop[nl][3] = a[3] + u * (b[3] - a[3]); loop[nl][4] = a[4] + u * (b[4] - a[4]); nl++; npts_in++; }
        }
        nsplit_tris++;
        double tw[3][3]; float tuv[3][2]; int keep_obj = cur_obj; cur_obj = src.obj;
        #define WEMIT(A, B, C) do { const float *P_[3] = { (A), (B), (C) }; for (int q_ = 0; q_ < 3; q_++) { tw[q_][0] = P_[q_][0]; tw[q_][1] = P_[q_][1]; tw[q_][2] = P_[q_][2]; tuv[q_][0] = P_[q_][3]; tuv[q_][1] = P_[q_][4]; } \
            float e1_[3] = { P_[1][0] - P_[0][0], P_[1][1] - P_[0][1], P_[1][2] - P_[0][2] }, e2_[3] = { P_[2][0] - P_[0][0], P_[2][1] - P_[0][1], P_[2][2] - P_[0][2] }; \
            float cx_ = e1_[1] * e2_[2] - e1_[2] * e2_[1], cy_ = e1_[2] * e2_[0] - e1_[0] * e2_[2], cz_ = e1_[0] * e2_[1] - e1_[1] * e2_[0]; \
            if (cx_ * cx_ + cy_ * cy_ + cz_ * cz_ < 1e-6f) ndegen++; else tri_add(tw, tuv, src.mat, src.cell); } while (0)
        int first_new = 1;
        long slot = t;   /* the first piece replaces the triangle in place, the others go to the end */
        if (edges_with == 1) {   /* fan from the corner opposite the split edge: loop index of that corner */
            int opp = 0; { int idx = 0; for (int e = 0; e < 3; e++) { if (e == (which + 2) % 3) opp = idx; idx += 1 + nsp[e]; } }
            for (int j = 1; j + 1 < nl; j++) {
                int i1 = (opp + j) % nl, i2 = (opp + j + 1) % nl;
                long before = ntris; WEMIT(loop[opp], loop[i1], loop[i2]);
                if (first_new && ntris > before) { tris[slot] = tris[ntris - 1]; ntris--; first_new = 0; }
            }
        } else {   /* centroid fan */
            float c5[5] = { 0, 0, 0, 0, 0 }; for (int k = 0; k < 3; k++) for (int r_ = 0; r_ < 5; r_++) c5[r_] += src.p[k][r_] / 3.0f;
            for (int j = 0; j < nl; j++) {
                long before = ntris; WEMIT(c5, loop[j], loop[(j + 1) % nl]);
                if (first_new && ntris > before) { tris[slot] = tris[ntris - 1]; ntris--; first_new = 0; }
            }
        }
        if (first_new) tris[slot] = src;   /* (all pieces degenerate: keep the original) */
        #undef WEMIT
        cur_obj = keep_obj;
    }
    free(vi);
    LOG("world weld: %ld corners welded (%.2f), %ld triangles split at %ld T-junction points (%ld degenerate pieces dropped): %ld -> %ld triangles, %lu ms",
        moved, WELD_EPS, nsplit_tris, npts_in, ndegen, nt0, ntris, (unsigned long)(host_ticks_ms() - t0));
}


void world_decode(int files)
{
    static int seq;
    sin_init();
    uint32_t tab = r32(va_to_lin_pub(0x133710)), mtab = r32(va_to_lin_pub(0x154760));
    if (!okr(tab, 1024) || !okr(mtab, 4)) { LOG("world dump: no world loaded (grid %08x, models %08x)", tab, mtab); return; }
    int nmodels = 0;
    while (nmodels < MAXMODELS && okr(mtab + 4 * nmodels, 4) && r32(mtab + 4 * nmodels) != 0xffffffffu) nmodels++;
    if (!ms) ms = malloc(sizeof *ms * MAXMODELS);
    memset(ms, 0, sizeof *ms * MAXMODELS);

    char path[600], tpath[600], mpath[600], tdir[600];
    if (files) seq++;
    snprintf(path, sizeof path, "%s\\world_%02d.obj", shot_dir, seq);
    snprintf(tpath, sizeof tpath, "%s\\world_%02d.txt", shot_dir, seq);
    snprintf(mpath, sizeof mpath, "%s\\world_%02d.mtl", shot_dir, seq);
    snprintf(tdir, sizeof tdir, "%s\\world_%02d_tex", shot_dir, seq);
    FILE *f = files ? fopen(path, "w") : 0, *t = files ? fopen(tpath, "w") : 0;
    nobjr = 0;
    if (files && (!f || !t)) { LOG("world dump: cannot write %s", path); if (f) fclose(f); if (t) fclose(t); return; }
    if (!mats) mats = malloc(sizeof *mats * MAXMAT);
    if (!texs) texs = calloc(NREC, sizeof *texs);
    world_tex_gen++;   /* decoded textures are checked against the game's record at their next use (tex_get) */
    nmat = 0; ntris = 0; nwobj = 0;
    long uvmin[2] = { 99999, 99999 }, uvmax[2] = { -99999, -99999 }, nvariant[16] = { 0 };
    wdpf(f, "# Screamer 2 world dump %d (S2N world_dump). y up, game units. Level 0 (most detailed) parts.\n", seq);
    wdpf(f, "# one object per cell object; usemtl m<material entry address>; vt = uv / 256 (frame 0).\n");
    wdpf(f, "mtllib world_%02d.mtl\n", seq);

    static int16_t vv[MAXV][3]; static uint16_t pp[MAXP];
    long vbase = 1, nverts_out = 0, ntri = 0, nquad = 0, nother = 0, nbadpoly = 0, nbadobj = 0;
    int ncells = 0, nvis = 0, nobj[2] = { 0, 0 }, rmin = 999, rmax = -1, cmin = 999, cmax = -1;
    long lvl_poly[3] = { 0, 0, 0 }, lvl_vert[3] = { 0, 0, 0 };
    int nbill = 0, nrot = 0, nplaced = 0, nmulti = 0, nanim = 0;
    double bmin[3] = { 1e18, 1e18, 1e18 }, bmax[3] = { -1e18, -1e18, -1e18 };
    for (int row = 0; row < 256; row++) {
        uint32_t rp = r32(tab + 4 * row);
        if (rp == 0xffffffffu || !okr(rp, 1024)) continue;
        for (int col = 0; col < 256; col++) {
            uint32_t cell = r32(rp + 4 * col);
            if (cell == 0xffffffffu || !okr(cell, 0x28)) continue;
            ncells++;
            if (row < rmin) rmin = row; if (row > rmax) rmax = row; if (col < cmin) cmin = col; if (col > cmax) cmax = col;
            if ((int32_t)r32(cell + 0x24) > 0) nvis++;
            for (int list = 0; list < 2; list++) {
                uint32_t lst = r32(cell + 4 * list); int32_t cnt = (int32_t)r32(cell + 0x14 + 4 * list);
                if (cnt <= 0 || cnt > 4096 || !okr(lst, 0x40 * (uint32_t)cnt)) continue;
                if (nobjr < MAXOBJR) { objr[nobjr][0] = lst; objr[nobjr][1] = lst + 0x40u * (uint32_t)cnt; nobjr++; }
                for (int i = 0; i < cnt; i++) {
                    uint32_t o = lst + 0x40 * i;
                    uint32_t mi = r32(o), fl = r32(o + 4);
                    if (mi >= (uint32_t)nmodels) { nbadobj++; continue; }
                    nobj[list]++;
                    if (nwobj == capwobj) { capwobj = capwobj ? capwobj * 2 : 4096; wobj = realloc(wobj, sizeof *wobj * (size_t)capwobj); }
                    cur_obj = nwobj++; wobj[cur_obj].addr = o; for (int q = 0; q < 6; q++) wobj[cur_obj].snap[q] = (int32_t)r32(o + 8 + 4 * q);
                    mat_phase = obj_phase(o);
                    { uint32_t md = r32(mtab + 4 * mi); wobj[cur_obj].special = (fl & 0x8000) || (int32_t)r32(md + 0x14) > 1 || (int32_t)r32(md + 0x10) >= 0; }
                    double to[3] = { (int32_t)r32(o + 8), (int32_t)r32(o + 12), (int32_t)r32(o + 16) };
                    int a0 = (int)r32(o + 0x14), a1 = (int)r32(o + 0x18), a2 = (int)r32(o + 0x1c);
                    if (fl & 0x8000) nbill++;
                    if ((a0 & 2047) || (a2 & 2047)) nrot++;
                    double ro[9]; rot(a0, a1, a2, ro);
                    uint32_t model = r32(mtab + 4 * mi);
                    int parts = (int)r32(model + 0x14); if (parts < 0) parts = 0; if (parts > 13) parts = 13;
                    ModelStat *m = &ms[mi];
                    if (!m->used) {
                        m->used = 1; m->list = list; m->cell_r = row; m->cell_c = col; m->parts = parts;
                        if ((int32_t)r32(model + 0x10) >= 0) nanim++;
                        if (parts > 1) nmulti++;
                        for (int L = 0; L < 3; L++) for (int s = 0; s < parts; s++) {
                            uint32_t off = r32(model + 0x18 + 0x34 * L + 4 * s); if (!off) continue;
                            m->npoly[L] += part_polys(model + off, pp, 0); m->nvert[L] += part_verts(model, model + off, vv);
                        }
                        uint32_t off0 = r32(model + 0x18);
                        if (off0) { uint32_t nm = model + off0 + 0x68; for (int k = 0; k < 23 && okr(nm + k, 1); k++) { char ch = (char)*LIN(nm + k); if (ch < 32 || ch > 126) break; m->name[k] = ch; } }
                    }
                    m->nobj++;
                    wdpf(f, "o %s_%d_%d_%d\n", m->name[0] ? m->name : "noname", row, col, i);
                    for (int s = 0; s < parts; s++) {
                        uint32_t p0 = model + r32(model + 0x18 + 4 * s);       /* level-0 entry: placement */
                        uint32_t plc = model + r32(p0 + 0x0c);
                        double tp[3] = { (int32_t)r32(plc + 0x10), (int32_t)r32(plc + 0x14), (int32_t)r32(plc + 0x18) }, rp9[9];
                        int pa0 = (int)r32(plc + 4), pa1 = (int)r32(plc + 8), pa2 = (int)r32(plc + 12);
                        if (tp[0] || tp[1] || tp[2] || (pa0 & 2047) || (pa1 & 2047) || (pa2 & 2047)) { if (!m->placed) { m->placed = 1; nplaced++; } }
                        rot(pa0, pa1, pa2, rp9);
                        uint32_t off = 0; for (int L = 0; L < 3 && !off; L++) off = r32(model + 0x18 + 0x34 * L + 4 * s);
                        if (!off) continue;
                        uint32_t part = model + off;
                        int nv = part_verts(model, part, vv), np = part_polys(part, pp, 0);
                        uint32_t uvl = model + r32(part + 0x24), mb = r32(model + 0xb4);
                        static double wv[MAXV][3]; static float uvv[MAXV][2];
                        for (int k = 0; k < nv; k++) {
                            double v[3] = { vv[k][0], vv[k][1], vv[k][2] }, a[3], *w = wv[k];
                            xf(rp9, tp, v, a); xf(ro, to, a, w);
                            int s_ = r16(uvl + 6 * k), t_ = r16(uvl + 6 * k + 2);
                            if (s_ < uvmin[0]) uvmin[0] = s_; if (s_ > uvmax[0]) uvmax[0] = s_; if (t_ < uvmin[1]) uvmin[1] = t_; if (t_ > uvmax[1]) uvmax[1] = t_;
                            uvv[k][0] = s_ / 256.0f; uvv[k][1] = t_ / 256.0f;
                            wdpf(f, "v %.1f %.1f %.1f\nvt %.5f %.5f\n", w[0], w[1], w[2], uvv[k][0], 1.0f - uvv[k][1]);
                            for (int c = 0; c < 3; c++) { if (w[c] < bmin[c]) bmin[c] = w[c]; if (w[c] > bmax[c]) bmax[c] = w[c]; }
                        }
                        nverts_out += nv;
                        int lastmat = -1;
                        for (int k = 0; k < np; k++) {
                            uint32_t poly = part + pp[k];
                            int mat = (uint16_t)r16(poly + 4), n = r16(poly + 6);
                            if (n < 3 || n > 6) { nbadpoly++; continue; }
                            int idx[6], okp = 1;
                            for (int j = 0; j < n; j++) { int16_t vo = r16(poly + 8 + 2 * j); if (vo < 0 || vo % 6 || vo / 6 >= nv) okp = 0; idx[j] = vo / 6; }
                            if (!okp) { nbadpoly++; continue; }
                            if (n == 3) ntri++; else if (n == 4) nquad++; else nother++;
                            int mi_ = mat_find(mb, mat, poly);
                            nvariant[mat & 15]++;
                            if (mi_ >= 0) mats[mi_].npoly++;
                            if (mi_ >= 0 && mats[mi_].type != 0x10 && mats[mi_].type != 0x40 && mats[mi_].c565 < 0 && !wobj[cur_obj].special) wobj[cur_obj].special = 2;   /* flat (80h) polygons are drawn natively (their colour) */
                            if ((mat & ~15) != lastmat) { lastmat = mat & ~15; wdpf(f, "usemtl m%08x\n", (unsigned)(mb + (uint32_t)lastmat)); }
                            wdpf(f, "f");
                            for (int j = 0; j < n; j++) wdpf(f, " %ld/%ld", vbase + idx[j], vbase + idx[j]);
                            wdpf(f, "\n");
                            if (mi_ >= 0) for (int j = 1; j + 1 < n; j++) {
                                double tw[3][3]; float tuv[3][2]; int ix[3] = { idx[0], idx[j], idx[j + 1] };
                                for (int q = 0; q < 3; q++) { memcpy(tw[q], wv[ix[q]], sizeof tw[q]); tuv[q][0] = uvv[ix[q]][0]; tuv[q][1] = uvv[ix[q]][1]; }
                                tri_add(tw, tuv, mi_, row << 8 | col);
                            }
                        }
                        vbase += nv;
                    }
                }
            }
        }
    }
    if (f) fclose(f);
    world_weld();

    /* materials (.mtl) and textures (world_NN_tex\tNNNN.tga, frame 0) */
    if (files) _mkdir(tdir);
    long ntex = 0, nbadtex = 0, typecnt[8] = { 0 };
    for (int i = 0; i < nmat; i++) {
        Tex *x = tex_get(mats[i].id);
        if (!x && mats[i].id >= 0) nbadtex++;
        if (x && mats[i].type == 0x40) x->keyed = 1;
        int ty = mats[i].type; typecnt[ty == 0x10 ? 0 : ty == 0x40 ? 1 : ty == 0x80 ? 2 : ty == 0xa0 ? 3 : ty == 0x100 ? 4 : ty == 0x120 ? 5 : ty == 0xe0 ? 6 : 7]++;
    }
    FILE *mf = files ? fopen(mpath, "w") : 0;
    for (int i = 0; i < nmat && mf; i++) {
        Mat *m = &mats[i]; Tex *x = m->id >= 0 && texs[m->id].ok > 0 ? &texs[m->id] : 0;
        wdpf(mf, "newmtl m%08x\n# type %x, frames %d, texture %d, %ld polygons\n", m->addr, m->type, m->frames, m->id, m->npoly);
        if (x) {
            wdpf(mf, "Kd 1 1 1\nmap_Kd world_%02d_tex/t%04d.tga\n", seq, m->id);
            if (mat_alpha(m->type)) wdpf(mf, "map_d world_%02d_tex/t%04d.tga\n", seq, m->id);
        } else wdpf(mf, "Kd 0.6 0.6 0.6\n");
        wdpf(mf, "\n");
    }
    if (mf) fclose(mf);
    for (int i = 0; i < NREC && files; i++) if (texs[i].ok > 0) {
        char tp_[700]; snprintf(tp_, sizeof tp_, "%s\\t%04d.tga", tdir, i);
        write_tga(tp_, &texs[i]); ntex++;
    }
    /* textured top views: whole track, and an 8x crop around the first track section */
    if (ntris && files) {
        char vp[620]; double span = bmax[0] - bmin[0] > bmax[2] - bmin[2] ? bmax[0] - bmin[0] : bmax[2] - bmin[2];
        snprintf(vp, sizeof vp, "%s\\world_%02d_toptex.bmp", shot_dir, seq);
        top_view(vp, 2048, bmin[0], bmax[2], 2047.0 / span);
        double cx = tris[0].p[0][0], cz = tris[0].p[0][2], sc8 = 8 * 2047.0 / span;
        snprintf(vp, sizeof vp, "%s\\world_%02d_toptex_zoom.bmp", shot_dir, seq);
        top_view(vp, 1024, cx - 512 / sc8, cz + 512 / sc8, sc8);
    }

    int used = 0; for (int i = 0; i < nmodels; i++) if (ms[i].used) { used++; for (int L = 0; L < 3; L++) { lvl_poly[L] += (long)ms[i].npoly[L] * ms[i].nobj; lvl_vert[L] += (long)ms[i].nvert[L] * ms[i].nobj; } }
    wdpf(t, "Screamer 2 world dump %d (%s)\n", seq, sim_in_race() ? "in race" : "not in race");
    wdpf(t, "grid %08x, model table %08x: %d models, %d used by cell objects\n", tab, mtab, nmodels, used);
    wdpf(t, "cells: %d (rows %d..%d, columns %d..%d), %d with a visibility list\n", ncells, rmin, rmax, cmin, cmax, nvis);
    wdpf(t, "objects: list 0 (track sections) %d, list 1 (scenery) %d, bad model index %d\n", nobj[0], nobj[1], nbadobj);
    wdpf(t, "objects facing the camera (flag 8000) %d, with pitch/roll %d; models multi-part %d, with part placement %d, animated %d\n", nbill, nrot, nmulti, nplaced, nanim);
    wdpf(t, "exported (most detailed level present): %ld vertices, %ld triangles, %ld quads, %ld other, %ld bad polygons\n", nverts_out, ntri, nquad, nother, nbadpoly);
    wdpf(t, "placed polygons / vertices by level: L0 %ld / %ld, L1 %ld / %ld, L2 %ld / %ld\n", lvl_poly[0], lvl_vert[0], lvl_poly[1], lvl_vert[1], lvl_poly[2], lvl_vert[2]);
    wdpf(t, "bounds: x %.0f..%.0f, y %.0f..%.0f, z %.0f..%.0f\n", bmin[0], bmax[0], bmin[1], bmax[1], bmin[2], bmax[2]);
    wdpf(t, "materials: %d (types 10h %ld, 40h %ld, 80h %ld, A0h %ld, 100h %ld, 120h %ld, E0h %ld, other %ld); textures written %ld, unreadable %ld\n",
            nmat, typecnt[0], typecnt[1], typecnt[2], typecnt[3], typecnt[4], typecnt[5], typecnt[6], typecnt[7], ntex, nbadtex);
    wdpf(t, "uv range: s %ld..%ld, t %ld..%ld; polygons by word & 0xF:", uvmin[0], uvmax[0], uvmin[1], uvmax[1]);
    for (int i = 0; i < 16; i++) if (nvariant[i]) wdpf(t, " %x:%ld", i, nvariant[i]);
    wdpf(t, "\n\nmaterial  type  frames  texture  w x h  fmt  polygons\n");
    for (int i = 0; i < nmat; i++) { Mat *m = &mats[i]; Tex *x = m->id >= 0 && texs[m->id].ok > 0 ? &texs[m->id] : 0;
        wdpf(t, "%08x  %4x  %4d  %5d  %3dx%-3d  %2d  %ld\n", m->addr, m->type, m->frames, m->id, x ? x->w : 0, x ? x->h : 0, x ? x->fmt : -1, m->npoly); }
    wdpf(t, "\n");
    wdpf(t, "model  list  objects  parts  poly L0/L1/L2   vert L0/L1/L2   first cell  name\n");
    for (int i = 0; i < nmodels; i++) if (ms[i].used)
        wdpf(t, "%5d  %d  %6d  %4d  %5d/%5d/%5d  %5d/%5d/%5d  %3d,%3d  %s\n", i, ms[i].list, ms[i].nobj, ms[i].parts,
                ms[i].npoly[0], ms[i].npoly[1], ms[i].npoly[2], ms[i].nvert[0], ms[i].nvert[1], ms[i].nvert[2], ms[i].cell_r, ms[i].cell_c, ms[i].name);
    if (t) fclose(t);
    if (files) LOG("world dump %d: %d cells, %d + %d objects, %d models, %ld tris + %ld quads, %ld bad polys -> %s",
        seq, ncells, nobj[0], nobj[1], used, ntri, nquad, nbadpoly, path);
}

/* G1 garage (2026-12-20): a scene the game draws from placed objects, not from the world grid (the championship /
 * time attack garage, gfx\maps2.dat: walls, ceiling, barrels are untagged objects). Same placement and polygons as
 * world_decode, from the list of objects drawn (nrcam.c); replaces the decoded world (world_tri_* read it). */
int scene_decode(const uint32_t *objs, int nobjs)
{
    sin_init();
    uint32_t mtab = r32(va_to_lin_pub(0x154760));
    if (!okr(mtab, 4)) return 0;
    int nmodels = 0;
    while (nmodels < MAXMODELS && okr(mtab + 4 * nmodels, 4) && r32(mtab + 4 * nmodels) != 0xffffffffu) nmodels++;
    nobjr = 0;
    if (!mats) mats = malloc(sizeof *mats * MAXMAT);
    if (!texs) texs = calloc(NREC, sizeof *texs);
    world_tex_gen++;   /* decoded textures are checked against the game's record at their next use (tex_get) */
    nmat = 0; ntris = 0; nwobj = 0;
    static int16_t vv[MAXV][3]; static uint16_t pp[MAXP]; static double wv[MAXV][3]; static float uvv[MAXV][2];
    static int uvdbg = -1; if (uvdbg < 0) uvdbg = getenv("S2SCENEDUMP") != 0; static float uvmin[256][2], uvmax[256][2];
    for (int m = 0; m < 256; m++) { uvmin[m][0] = uvmin[m][1] = 1e9f; uvmax[m][0] = uvmax[m][1] = -1e9f; }
    for (int i = 0; i < nobjs; i++) {
        uint32_t o = objs[i];
        if (!okr(o, 0x40)) continue;
        uint32_t mi = r32(o);
        if (mi >= (uint32_t)nmodels) continue;
        if (nwobj == capwobj) { capwobj = capwobj ? capwobj * 2 : 4096; wobj = realloc(wobj, sizeof *wobj * (size_t)capwobj); }
        cur_obj = nwobj++; wobj[cur_obj].addr = o; for (int q = 0; q < 6; q++) wobj[cur_obj].snap[q] = (int32_t)r32(o + 8 + 4 * q); wobj[cur_obj].special = 0;
        mat_phase = obj_phase(o);
        double to[3] = { (int32_t)r32(o + 8), (int32_t)r32(o + 12), (int32_t)r32(o + 16) }, ro[9];
        rot((int)r32(o + 0x14), (int)r32(o + 0x18), (int)r32(o + 0x1c), ro);
        uint32_t model = r32(mtab + 4 * mi);
        int parts = (int)r32(model + 0x14); if (parts < 0) parts = 0; if (parts > 13) parts = 13;
        for (int sp = 0; sp < parts; sp++) {
            uint32_t p0 = model + r32(model + 0x18 + 4 * sp), plc = model + r32(p0 + 0x0c);
            double tp[3] = { (int32_t)r32(plc + 0x10), (int32_t)r32(plc + 0x14), (int32_t)r32(plc + 0x18) }, rp9[9];
            rot((int)r32(plc + 4), (int)r32(plc + 8), (int)r32(plc + 12), rp9);
            uint32_t off = 0; for (int L = 0; L < 3 && !off; L++) off = r32(model + 0x18 + 0x34 * L + 4 * sp);
            if (!off) continue;
            uint32_t part = model + off;
            int nv = part_verts(model, part, vv), np = part_polys(part, pp, 0);
            uint32_t uvl = model + r32(part + 0x24), mb = r32(model + 0xb4);
            for (int k = 0; k < nv; k++) {
                double v[3] = { vv[k][0], vv[k][1], vv[k][2] }, a3[3];
                xf(rp9, tp, v, a3); xf(ro, to, a3, wv[k]);
                uvv[k][0] = r16(uvl + 6 * k) / 256.0f; uvv[k][1] = r16(uvl + 6 * k + 2) / 256.0f;
            }
            for (int k = 0; k < np; k++) {
                uint32_t poly = part + pp[k];
                int mat = (uint16_t)r16(poly + 4), n = r16(poly + 6);
                if (n < 3 || n > 6) continue;
                int idx[6], okp = 1;
                for (int j = 0; j < n; j++) { int16_t vo = r16(poly + 8 + 2 * j); if (vo < 0 || vo % 6 || vo / 6 >= nv) okp = 0; idx[j] = vo / 6; }
                if (!okp) continue;
                int mi_ = mat_find(mb, mat, poly);
                if (mi_ >= 0) { mats[mi_].npoly++; for (int j = 1; j + 1 < n; j++) {
                    double tw[3][3]; float tuv[3][2]; int ix[3] = { idx[0], idx[j], idx[j + 1] };
                    for (int q = 0; q < 3; q++) { memcpy(tw[q], wv[ix[q]], sizeof tw[q]); tuv[q][0] = uvv[ix[q]][0]; tuv[q][1] = uvv[ix[q]][1];
                        if (uvdbg && mi_ < 256) { for (int c = 0; c < 2; c++) { if (tuv[q][c] < uvmin[mi_][c]) uvmin[mi_][c] = tuv[q][c]; if (tuv[q][c] > uvmax[mi_][c]) uvmax[mi_][c] = tuv[q][c]; } } }
                    tri_add(tw, tuv, mi_, 0);
                } }
            }
        }
    }
    if (uvdbg) for (int m = 0; m < nmat && m < 256; m++) if (uvmax[m][0] > -1e8f) LOG("scene uv: material %d u %.3f..%.3f v %.3f..%.3f", m, uvmin[m][0], uvmax[m][0], uvmin[m][1], uvmax[m][1]);
    world_weld();
    return (int)ntris;
}
void world_dump(void) { world_decode(1); }

/* called once per frame (glide swap) */
void world_dump_frame(void)
{
    static int env = -1, wait; static uint32_t last_tab, last_m;
    if (env < 0) { const char *e = getenv("S2DUMPWORLD"); env = e && atoi(e) != 0; if (env) LOG("world dump: on (S2DUMPWORLD)"); }
    if (world_dump_request) { world_dump_request = 0; world_dump(); return; }
    if (!env) return;
    uint32_t tab = r32(va_to_lin_pub(0x133710)), m = r32(va_to_lin_pub(0x154760));
    if (!okr(tab, 1024) || !okr(m, 4)) return;
    if (tab != last_tab || m != last_m) { last_tab = tab; last_m = m; wait = 150; }
    if (wait > 0 && --wait == 0) world_dump();
}

/* ---- NC1, native car renderer probe (2026-12-06). Dumps one model (any model of the table, used
 * for cars) in model space: every part of every level, each part through its own placement, as
 * <base>.obj (groups L<level>_p<part>_<name>) + <base>.mtl + <base>_tex\tNNNN.tga, and <base>.txt
 * (part slots, placements, polygon / vertex counts, materials). Returns the polygon count of L0. */
int model_dump(uint32_t model, const char *base)
{
    sin_init();
    if (!okr(model, 0xc0)) return -1;
    if (!mats) mats = malloc(sizeof *mats * MAXMAT);
    if (!texs) texs = calloc(NREC, sizeof *texs);
    char p[700], tdir[700], nb[300]; const char *bn = strrchr(base, '\\'); bn = bn ? bn + 1 : base;
    snprintf(nb, sizeof nb, "%s", bn);
    snprintf(p, sizeof p, "%s.obj", base); FILE *f = fopen(p, "w");
    snprintf(p, sizeof p, "%s.txt", base); FILE *t = fopen(p, "w");
    if (!f || !t) { if (f) fclose(f); if (t) fclose(t); return -1; }
    snprintf(tdir, sizeof tdir, "%s_tex", base); _mkdir(tdir);
    int parts = (int)r32(model + 0x14); if (parts < 0) parts = 0; if (parts > 13) parts = 13;
    uint32_t mb = r32(model + 0xb4);
    fprintf(f, "# Screamer 2 model %08x (S2N NC1 model_dump), model space, y up\nmtllib %s.mtl\n", model, nb);
    fprintf(t, "model %08x: parts %d, +10 %d, material base %08x\nheader:", model, parts, (int)r32(model + 0x10), mb);
    for (int i = 0; i < 0x18; i += 4) fprintf(t, " %08x", r32(model + (uint32_t)i));
    fprintf(t, "\n");
    static int16_t vv[MAXV][3]; static uint16_t pp[MAXP];
    int first = nmat, l0poly = 0; long vbase = 1; int used[MAXMAT] = { 0 };
    for (int L = 0; L < 3; L++) for (int s = 0; s < parts; s++) {
        uint32_t off = r32(model + 0x18 + 0x34 * L + 4 * s);
        if (!off) { fprintf(t, "L%d part %d: none\n", L, s); continue; }
        uint32_t part = model + off;
        uint32_t p0 = model + r32(model + 0x18 + 4 * s), plc = model + r32(p0 + 0x0c);
        double tp[3] = { (int32_t)r32(plc + 0x10), (int32_t)r32(plc + 0x14), (int32_t)r32(plc + 0x18) }, rp9[9];
        int pa0 = (int)r32(plc + 4), pa1 = (int)r32(plc + 8), pa2 = (int)r32(plc + 12);
        rot(pa0, pa1, pa2, rp9);
        char name[24] = { 0 };
        for (int k = 0; k < 23 && okr(part + 0x68 + k, 1); k++) { char ch = (char)*LIN(part + 0x68 + k); if (ch < 32 || ch > 126) break; name[k] = ch; }
        int nv = part_verts(model, part, vv), np = part_polys(part, pp, 0);
        if (L == 0) l0poly += np;
        double bmn[3] = { 1e9, 1e9, 1e9 }, bmx[3] = { -1e9, -1e9, -1e9 };
        for (int k = 0; k < nv; k++) for (int c = 0; c < 3; c++) { if (vv[k][c] < bmn[c]) bmn[c] = vv[k][c]; if (vv[k][c] > bmx[c]) bmx[c] = vv[k][c]; }
        fprintf(t, "L%d part %d '%s' at +%x: %d verts, %d polys, placement +%x angles %d %d %d pos %.0f %.0f %.0f, box %.0f..%.0f %.0f..%.0f %.0f..%.0f, hdr",
                L, s, name, off, nv, np, r32(p0 + 0x0c), pa0, pa1, pa2, tp[0], tp[1], tp[2], bmn[0], bmx[0], bmn[1], bmx[1], bmn[2], bmx[2]);
        for (int i = 0; i < 0x28; i += 4) fprintf(t, " %08x", r32(part + (uint32_t)i));
        fprintf(t, "\n");
        fprintf(f, "g L%d_p%d_%s\n", L, s, name[0] ? name : "noname");
        uint32_t uvl = model + r32(part + 0x24);
        for (int k = 0; k < nv; k++) {
            double v[3] = { vv[k][0], vv[k][1], vv[k][2] }, w[3]; xf(rp9, tp, v, w);
            fprintf(f, "v %.1f %.1f %.1f\nvt %.5f %.5f\n", w[0], w[1], w[2], r16(uvl + 6 * k) / 256.0, 1.0 - r16(uvl + 6 * k + 2) / 256.0);
        }
        int lastmat = -1;
        for (int k = 0; k < np; k++) {
            uint32_t poly = part + pp[k];
            int mat = (uint16_t)r16(poly + 4), n = r16(poly + 6);
            if (n < 3 || n > 6) continue;
            int idx[6], okp = 1;
            for (int j = 0; j < n; j++) { int16_t vo = r16(poly + 8 + 2 * j); if (vo < 0 || vo % 6 || vo / 6 >= nv) okp = 0; idx[j] = vo / 6; }
            if (!okp) continue;
            int mi = mat_find(mb, mat, poly);
            if (mi >= 0) { mats[mi].npoly++; used[mi] = 1; }
            if ((mat & ~15) != lastmat) { lastmat = mat & ~15; fprintf(f, "usemtl m%08x\n", (unsigned)(mb + (uint32_t)lastmat)); }
            fprintf(f, "f"); for (int j = 0; j < n; j++) fprintf(f, " %ld/%ld", vbase + idx[j], vbase + idx[j]); fprintf(f, "\n");
        }
        vbase += nv;
    }
    fclose(f);
    snprintf(p, sizeof p, "%s.mtl", base); FILE *mf = fopen(p, "w");
    fprintf(t, "\nmaterial  type  frames  texture  w x h  fmt  polygons\n");
    for (int i = 0; i < nmat; i++) if (used[i] || i >= first) {
        Mat *m = &mats[i]; Tex *x = tex_get(m->id);
        if (x && m->type == 0x40) x->keyed = 1;
        fprintf(t, "%08x  %4x  %4d  %5d  %3dx%-3d  %2d  %ld\n", m->addr, m->type, m->frames, m->id, x ? x->w : 0, x ? x->h : 0, x ? x->fmt : -1, m->npoly);
        if (mf) {
            fprintf(mf, "newmtl m%08x\n# type %x, texture %d\n", m->addr, m->type, m->id);
            if (x) { fprintf(mf, "Kd 1 1 1\nmap_Kd %s_tex/t%04d.tga\n", nb, m->id); if (mat_alpha(m->type)) fprintf(mf, "map_d %s_tex/t%04d.tga\n", nb, m->id); }
            else fprintf(mf, "Kd 0.6 0.6 0.6\n");
            fprintf(mf, "\n");
        }
        if (x) { snprintf(p, sizeof p, "%s\\t%04d.tga", tdir, m->id); write_tga(p, x); }
    }
    if (mf) fclose(mf);
    fclose(t);
    return l0poly;
}

/* NC2: world position of the vertices of part s at level L of a model placed like the engine does
 * (84028 / 8411c): world = Ro (Rp v + tp) + to, Ro / to from the object (angles +14.., position
 * +08..), Rp / tp from the part's placement record (model data: angles +04.., position +10..) or,
 * when rec is given, from the object's per-part record (cars: object pointer tagged 0x40000000,
 * records of 32 bytes at object +40h, angles +08.., position +14..; rec points at its +08).
 * Returns the vertex count (0 = no such part / level). */
int model_part_world(uint32_t model, int L, int s, const int32_t rec[6], const int32_t oang[3], const int32_t opos[3], float (*out)[3], int max)
{
    sin_init();
    if (!okr(model, 0xc0) || s < 0 || s >= 13 || L < 0 || L > 2) return 0;
    uint32_t off = r32(model + 0x18 + 0x34 * (uint32_t)L + 4 * (uint32_t)s);
    if (!off) return 0;
    uint32_t part = model + off;
    int32_t pr[6];
    if (rec) memcpy(pr, rec, sizeof pr);
    else { uint32_t plc = model + r32(part + 0x0c); for (int i = 0; i < 6; i++) pr[i] = (int32_t)r32(plc + 4 + 4 * (uint32_t)i); }
    double rp9[9], ro[9], tp[3] = { pr[3], pr[4], pr[5] }, to[3] = { opos[0], opos[1], opos[2] };
    rot(pr[0], pr[1], pr[2], rp9); rot(oang[0], oang[1], oang[2], ro);
    static int16_t vv[MAXV][3];
    int nv = part_verts(model, part, vv); if (nv > max) nv = max;
    for (int k = 0; k < nv; k++) {
        double v[3] = { vv[k][0], vv[k][1], vv[k][2] }, a[3], w[3];
        xf(rp9, tp, v, a); xf(ro, to, a, w);
        out[k][0] = (float)w[0]; out[k][1] = (float)w[1]; out[k][2] = (float)w[2];
    }
    return nv;
}

/* NC3: world-space triangles of a car object for the native renderer. The object must be tagged
 * (per-part records at +40h, NC2). Level 0 of every part (else the first level present), polygons
 * fanned; per triangle: x y z u v per corner, material type (10h, 40h, 80h, A0h, 100h, 120h), the
 * texture record id of the animation frame (frame = count * phase >> 14, as cc354; phase = the
 * object's +20h >> 2 like 83eef, or the global [0x1547f0] & 3FFFh when negative), part index.
 * Returns the triangle count. */
typedef struct { float p[3][5]; float n[3]; int type, tex, part, var; } CarTri;   /* n = the polygon's stored normal (poly +14h, int32 x3) in world space, for the game's back-face test */
/* the engine's order choice (838dc): d = camera offset from the part centre (int16 part +4 +6 +8) in
 * part space; k = 8 if d.y < 0, then the sector of (d.x, d.z) in 8 parts (signs, |z| vs |x|) */
static int order_sector(double X, double Y, double Z)
{
    int k = Y < 0 ? 8 : 0;
    if (X >= 0) { if (Z >= 0) { if (!(Z > X)) k += 1; } else { Z = -Z; k += 2; if (Z > X) k += 1; } }
    else { X = -X; if (Z < 0) { Z = -Z; k += 4; if (!(Z > X)) k += 1; } else { k += 6; if (Z > X) k += 1; } }
    return k;
}
static int order_polys(uint32_t part, int k, uint16_t *out)
{
    int n = 0; uint32_t ord = part + r32(part + 0x28 + 4 * (uint32_t)k);
    for (int j = 0; j < 4096 && n < MAXP; j++) { int16_t off = r16(ord + 2 * j); if (off <= 0) break; out[n++] = (uint16_t)off; }
    return n;
}
/* cam = camera position (world); ordmode 0 = every polygon of the part (union of the 16 orders),
 * +1 / -1 = only the order the engine picks, with d = camera - centre (+1) or centre - camera (-1);
 * stat[0..3] += polygons of the picked order passing the back-face test / total, for +1 then -1 */
/* the port's libc has no sin / cos / fabs: series after range reduction to [-pi, pi] (wheel geometry only) */
static double w_fabs(double x) { return x < 0 ? -x : x; }
static double w_sin(double x) { const double pi = 3.14159265358979323846; while (x > pi) x -= 2 * pi; while (x < -pi) x += 2 * pi;
    double t = x, s_ = x, x2 = x * x; for (int k = 1; k < 12; k++) { t *= -x2 / ((2 * k) * (2 * k + 1)); s_ += t; } return s_; }
static double w_cos(double x) { return w_sin(x + 1.57079632679489661923); }
/* the texture ids a car model can use (every part, every level, every animation frame), with "keyed" (material type
 * 40h): nrcam.c loads them ahead in the garage (user 2026-12-20: the cars popped in and the garage stuttered while each
 * texture was decoded and its HD picture read from disk at its first draw). Returns the count (no duplicates). */
int model_tex_list(uint32_t o, int *ids, uint8_t *keyed, int max)   /* o = a car object (its part models carry the material base) */
{
    if (!okr(o, 0x40 + 32 * 13)) return 0;
    uint32_t mi = r32(o), mt = r32(va_to_lin_pub(0x154760)); if (!okr(mt + 4 * mi, 4)) return 0;
    uint32_t model = r32(mt + 4 * mi); if (!okr(model, 0xc0)) return 0;
    int parts = (int)r32(model + 0x14); if (parts < 4 || parts > 13) return 0;
    int n = 0, npart = 0, npoly = 0, nmat = 0; static uint16_t pp[4096];
    for (int s = 0; s < parts; s++) for (int L = 0; L < 3; L++) {
        uint32_t pm = r32(o + 0x40 + 32 * (uint32_t)s); if (!okr(pm, 0xc0) || (int)r32(pm + 0x14) != parts) pm = model;
        uint32_t mbp = r32(pm + 0xb4);
        uint32_t off = r32(pm + 0x18 + 0x34 * (uint32_t)L + 4 * (uint32_t)s); if (!off || !okr(pm + off, 0x30)) continue;
        uint32_t part = pm + off; int np = part_polys(part, pp, 0); npart++; npoly += np;
        for (int k = 0; k < np; k++) {
            int word = (uint16_t)r16(part + pp[k] + 4); uint32_t a = mbp + (uint32_t)(word & ~15);
            if (!okr(a, 8)) continue;
            int type = (int)r32(a); uint32_t flo = r32(a + 4); nmat++;
            if (type == 0x80 || !flo || !okr(mbp + flo, 8)) continue;
            int cnt = (int)r32(mbp + flo); if (cnt < 1 || cnt > 4096 || !okr(mbp + flo + 8, 4 * (uint32_t)cnt)) continue;
            for (int f = 0; f < cnt; f++) { uint32_t id = r32(mbp + flo + 8 + 4 * (uint32_t)f); if (id >= NREC) continue;
                int d = 0; for (int q = 0; q < n; q++) if (ids[q] == (int)id && keyed[q] == (type == 0x40)) { d = 1; break; }
                if (!d && n < max) { ids[n] = (int)id; keyed[n] = type == 0x40; n++; } }
        }
    }
    { static int nl; if (nl++ < 20) LOG("model_tex_list: model %u: %d parts, %d part levels, %d polygons, %d materials -> %d textures", mi, parts, npart, npoly, nmat, n); }
    return n;
}
/* ground under a point (visual wheel contact, 2026-12-21, user: "pneus qui ne passent pas dans le sol"): the decoded world's
 * ground-like triangles (normal within ~50 degrees of vertical) in a 512-unit grid over x / z, built when the world changes.
 * Returns the highest surface y within [ylo, yhi] at (x, z). */
#define GG_BIN 512.0f
static int *gg_head, *gg_next, *gg_tri, gg_nx, gg_nz, gg_cap; static float gg_x0, gg_z0; static long gg_for = -1; static unsigned gg_gen;
static void gg_build(void)
{
    free(gg_head); free(gg_next); free(gg_tri); gg_head = gg_next = gg_tri = 0; gg_nx = gg_nz = 0; gg_cap = 0;
    if (ntris <= 0) return;
    float x0 = 1e30f, x1 = -1e30f, z0 = 1e30f, z1 = -1e30f;
    for (long i = 0; i < ntris; i++) for (int k = 0; k < 3; k++) { float x = tris[i].p[k][0], z = tris[i].p[k][2]; if (x < x0) x0 = x; if (x > x1) x1 = x; if (z < z0) z0 = z; if (z > z1) z1 = z; }
    gg_x0 = x0; gg_z0 = z0; gg_nx = (int)((x1 - x0) / GG_BIN) + 1; gg_nz = (int)((z1 - z0) / GG_BIN) + 1;
    if (gg_nx < 1 || gg_nz < 1 || (long)gg_nx * gg_nz > 4000000) { gg_nx = gg_nz = 0; return; }
    gg_head = malloc(sizeof *gg_head * (size_t)gg_nx * (size_t)gg_nz); for (long i = 0; i < (long)gg_nx * gg_nz; i++) gg_head[i] = -1;
    int n = 0;
    for (long i = 0; i < ntris; i++) {
        const float *a = tris[i].p[0], *b = tris[i].p[1], *c = tris[i].p[2];
        float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        float nx = e1[1] * e2[2] - e1[2] * e2[1], ny = e1[2] * e2[0] - e1[0] * e2[2], nz = e1[0] * e2[1] - e1[1] * e2[0];
        if (ny * ny < 0.4f * (nx * nx + ny * ny + nz * nz)) continue;
        float bx0 = fminf(a[0], fminf(b[0], c[0])), bx1 = fmaxf(a[0], fmaxf(b[0], c[0])), bz0 = fminf(a[2], fminf(b[2], c[2])), bz1 = fmaxf(a[2], fmaxf(b[2], c[2]));
        int ix0 = (int)((bx0 - gg_x0) / GG_BIN), ix1 = (int)((bx1 - gg_x0) / GG_BIN), iz0 = (int)((bz0 - gg_z0) / GG_BIN), iz1 = (int)((bz1 - gg_z0) / GG_BIN);
        for (int iz = iz0; iz <= iz1; iz++) for (int ix = ix0; ix <= ix1; ix++) {
            if (ix < 0 || iz < 0 || ix >= gg_nx || iz >= gg_nz) continue;
            if (n == gg_cap) { gg_cap = gg_cap ? gg_cap * 2 : 65536; gg_next = realloc(gg_next, sizeof *gg_next * (size_t)gg_cap); gg_tri = realloc(gg_tri, sizeof *gg_tri * (size_t)gg_cap); }
            long cell = (long)iz * gg_nx + ix; gg_tri[n] = (int)i; gg_next[n] = gg_head[cell]; gg_head[cell] = n; n++;
        }
    }
}
static int ground_y(float x, float z, float ylo, float yhi, float *gy)
{
    if (gg_for != ntris || gg_gen != world_tex_gen) { gg_build(); gg_for = ntris; gg_gen = world_tex_gen; }
    if (!gg_head) return 0;
    int ix = (int)((x - gg_x0) / GG_BIN), iz = (int)((z - gg_z0) / GG_BIN);
    if (ix < 0 || iz < 0 || ix >= gg_nx || iz >= gg_nz) return 0;
    int found = 0; float best = ylo;
    for (int e = gg_head[(long)iz * gg_nx + ix]; e >= 0; e = gg_next[e]) {
        const float *a = tris[gg_tri[e]].p[0], *b = tris[gg_tri[e]].p[1], *c = tris[gg_tri[e]].p[2];
        float d = (b[2] - c[2]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[2] - c[2]); if (fabsf(d) < 1e-6f) continue;
        float l1 = ((b[2] - c[2]) * (x - c[0]) + (c[0] - b[0]) * (z - c[2])) / d, l2 = ((c[2] - a[2]) * (x - c[0]) + (a[0] - c[0]) * (z - c[2])) / d, l3 = 1 - l1 - l2;
        if (l1 < -1e-4f || l2 < -1e-4f || l3 < -1e-4f) continue;
        float y = l1 * a[1] + l2 * b[1] + l3 * c[1];
        if (y >= ylo && y <= yhi && (!found || y > best)) { best = y; found = 1; }
    }
    if (found) *gy = best;
    return found;
}
int car_mesh(uint32_t o, CarTri *out, int max, const float cam[3], int ordmode, long stat[4])
{
    uint32_t mtab = r32(va_to_lin_pub(0x154760)), mi = r32(o);
    if (mi >= 8192 || !okr(mtab + 4 * mi, 4)) return 0;
    uint32_t model = r32(mtab + 4 * mi);
    if (!okr(model, 0xc0)) return 0;
    int parts = (int)r32(model + 0x14); if (parts < 1 || parts > 13) return 0;
    int32_t v20 = (int32_t)r32(o + 0x20);
    int phase = v20 < 0 ? (int)(r32(va_to_lin_pub(0x1547f0)) & 0x3fff) : v20 >> 2;   /* the frame index bits are car states (brake lights...) */
    if (phase & 0x60000) phase &= 0xffff;   /* as the game (cc354): bits 60000h (+20h >= 80000h in tunnels: light flags) masked off, else frame = count * phase >> 14 overflows to the last frame (every variant on) */
    int32_t oang[3] = { (int32_t)r32(o + 0x14), (int32_t)r32(o + 0x18), (int32_t)r32(o + 0x1c) }, opos[3] = { (int32_t)r32(o + 8), (int32_t)r32(o + 12), (int32_t)r32(o + 16) };
    static float wv[MAXV][3]; static uint16_t pp[MAXP];
    int n = 0; uint32_t pkey = 0;   /* the part models in use (damage): the weld pairs are found again when it changes */
    for (int s = 0; s < parts; s++) {
        uint32_t pm = r32(o + 0x40 + 32 * (uint32_t)s);   /* the part's own model (record +00; same as the object's in every car seen) */
        if (!okr(pm, 0xc0) || (int)r32(pm + 0x14) != parts) pm = model;
        uint32_t mbp = r32(pm + 0xb4); pkey = pkey * 31u + pm;
        int L = 0; uint32_t off = 0;
        for (; L < 3 && !off; L++) off = r32(pm + 0x18 + 0x34 * (uint32_t)L + 4 * (uint32_t)s);
        if (!off) continue;
        L--;
        int32_t rec[6]; for (int i = 0; i < 6; i++) rec[i] = (int32_t)r32(o + 0x40 + 32 * (uint32_t)s + 8 + 4 * (uint32_t)i);
        int nv = model_part_world(pm, L, s, rec, oang, opos, wv, MAXV);
        double ro9[9], rp9[9], zero[3] = { 0, 0, 0 }; rot(oang[0], oang[1], oang[2], ro9); rot(rec[0], rec[1], rec[2], rp9);
        double tp[3] = { rec[3], rec[4], rec[5] }, wc[3] = { cam[0] - opos[0], cam[1] - opos[1], cam[2] - opos[2] }, a[3], cp[3];
        for (int i = 0; i < 3; i++) a[i] = ro9[3 * i] * wc[0] + ro9[3 * i + 1] * wc[1] + ro9[3 * i + 2] * wc[2];
        for (int i = 0; i < 3; i++) a[i] -= tp[i];
        for (int i = 0; i < 3; i++) cp[i] = rp9[3 * i] * a[0] + rp9[3 * i + 1] * a[1] + rp9[3 * i + 2] * a[2];   /* camera in part space */
        uint32_t part = pm + off, uvl = pm + r32(part + 0x24);
        static int16_t pv[MAXV][3]; int npv = part_verts(pm, part, pv);
        double ce[3] = { r16(part + 4), r16(part + 6), r16(part + 8) };
        for (int sg = 0; sg < 2 && stat; sg++) {
            double f = sg ? -1 : 1; int kk = order_sector(f * (cp[0] - ce[0]), f * (cp[1] - ce[1]), f * (cp[2] - ce[2]));
            int no = order_polys(part, kk, pp);
            for (int q = 0; q < no; q++) { uint32_t py = part + pp[q]; int16_t vo = r16(py + 8); if (vo < 0 || vo % 6 || vo / 6 >= npv) continue;
                double d = (pv[vo / 6][0] - cp[0]) * (int32_t)r32(py + 0x14) + (pv[vo / 6][1] - cp[1]) * (int32_t)r32(py + 0x18) + (pv[vo / 6][2] - cp[2]) * (int32_t)r32(py + 0x1c);
                stat[2 * sg + 1]++; if (d >= 0) stat[2 * sg]++; }
        }
        int np = ordmode ? order_polys(part, order_sector(ordmode * (cp[0] - ce[0]), ordmode * (cp[1] - ce[1]), ordmode * (cp[2] - ce[2])), pp) : part_polys(part, pp, 0);
        for (int k = 0; k < np; k++) {
            uint32_t poly = part + pp[k];
            int word = (uint16_t)r16(poly + 4), m = r16(poly + 6);
            if (m < 3 || m > 6) continue;
            int idx[6], okp = 1;
            for (int j = 0; j < m; j++) { int16_t vo = r16(poly + 8 + 2 * j); if (vo < 0 || vo % 6 || vo / 6 >= nv) okp = 0; idx[j] = vo / 6; }
            if (!okp) continue;
            double nl[3] = { (int32_t)r32(poly + 0x14), (int32_t)r32(poly + 0x18), (int32_t)r32(poly + 0x1c) }, na[3], nw[3]; xf(rp9, zero, nl, na); xf(ro9, zero, na, nw);
            uint32_t a = mbp + (uint32_t)(word & ~15);
            int type = (int)r32(a), tex = -1; uint32_t flo = r32(a + 4);
            if (flo && okr(mbp + flo, 8)) {
                int cnt = (int)r32(mbp + flo);
                if (cnt > 0 && cnt < 4096) { int fr = (int)(((int64_t)cnt * phase) >> 14); if (fr >= cnt) fr = cnt - 1; if (fr < 0) fr = 0;
                    uint32_t id = r32(mbp + flo + 8 + 4 * (uint32_t)fr); if (id < NREC) tex = (int)id; }
            }
            for (int j = 1; j + 1 < m && n < max; j++) {
                CarTri *t = &out[n++]; int ix[3] = { idx[0], idx[j], idx[j + 1] };
                for (int q = 0; q < 3; q++) {
                    t->p[q][0] = wv[ix[q]][0]; t->p[q][1] = wv[ix[q]][1]; t->p[q][2] = wv[ix[q]][2];
                    t->p[q][3] = r16(uvl + 6 * ix[q]) / 256.0f; t->p[q][4] = r16(uvl + 6 * ix[q] + 2) / 256.0f;
                }
                t->type = type; t->var = word & 15; t->tex = tex; t->part = s; t->n[0] = (float)nw[0]; t->n[1] = (float)nw[1]; t->n[2] = (float)nw[2];
            }
        }
    }
    {   /* weld the seams between the body parts (MV_mauto, fauto, rauto, fai; never the wheels): their corners that nearly meet
         * (1-4 units, per-part placement) left cracks showing the black inside; the game's painter order hides them. A corner
         * takes the position of the nearest corner of a lower body part within S2NC3WELD units (default 6, 0 = off). The pairs
         * are found once per model, then copied every frame. */
        static int wd = -1; if (wd < 0) { const char *e = getenv("S2NC3WELD"); wd = e ? atoi(e) : 6; }
        enum { WSLOTS = 64 }; static int32_t *wmap[WSLOTS]; static int wn[WSLOTS], wmi[WSLOTS], wnext; static uint32_t wkey[WSLOTS];   /* pairs per (model, part models = damage, triangle count) */
        if (wd > 0 && mi < 8192) {
            int ws = -1; for (int k = 0; k < WSLOTS; k++) if (wmap[k] && wmi[k] == (int)mi && wkey[k] == pkey && wn[k] == n) { ws = k; break; }
            if (ws < 0) { ws = wnext; wnext = (wnext + 1) % WSLOTS; wkey[ws] = pkey; wmi[ws] = (int)mi;
                uint8_t body[13] = { 0 };
                for (int s = 0; s < parts && s < 13; s++) { uint32_t off = 0; for (int L = 0; L < 3 && !off; L++) off = r32(model + 0x18 + 0x34 * (uint32_t)L + 4 * (uint32_t)s);
                    if (off) { char nm[16]; for (int c = 0; c < 15; c++) { uint32_t a8 = model + off + 0x68 + (uint32_t)c; nm[c] = okr(a8, 1) ? (char)*LIN(a8) : 0; } nm[15] = 0; body[s] = strstr(nm, "auto") || !strncmp(nm, "fai", 3); } }
                free(wmap[ws]); wmap[ws] = malloc(sizeof(int32_t) * 3 * (size_t)n); wn[ws] = n; long nw = 0;
                for (int i = 0; i < n; i++) for (int a = 0; a < 3; a++) {
                    int32_t best = -1; double bd = (double)wd * wd; const float *p = out[i].p[a]; int pi = out[i].part;
                    /* within one part (any part): duplicated corners < TJ_EPS apart (yellow LX: two corners 0.93 apart left a
                     * dashed sliver under the rear window), to the earlier one */
                    for (int j = 0; j <= i; j++) if (out[j].part == pi) for (int b = 0; b < (j < i ? 3 : a); b++) { const float *q = out[j].p[b];
                        double d = (p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]);
                        if (d > 0 && d < TJ_EPS * TJ_EPS && d < bd) { bd = d; best = j * 3 + b; } }
                    if (best < 0 && pi < 13 && body[pi]) for (int j = 0; j < n; j++) { int pj = out[j].part; if (pj >= pi || !body[pj]) continue;
                        for (int b = 0; b < 3; b++) { const float *q = out[j].p[b]; double d = (p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]);
                            if (d > 0 && d < bd) { bd = d; best = j * 3 + b; } } }   /* also the near-equal ones (< 0.05 apart): a tiny offset leaves a dashed crack */
                    wmap[ws][i * 3 + a] = best; if (best >= 0) nw++;
                }
                LOG("nc3: model %u, %d triangles: %ld corners welded to a neighbouring body part (S2NC3WELD %d)", mi, n, nw, wd);
            }
            for (int i = 0; i < n; i++) for (int a = 0; a < 3; a++) { int32_t r = wmap[ws][i * 3 + a];
                if (r >= 0) { const float *q = out[r / 3].p[r % 3]; out[i].p[a][0] = q[0]; out[i].p[a][1] = q[1]; out[i].p[a][2] = q[2]; } }
        }
    }
    {   /* watertight car (user 2026-12-20, with the world weld above): corners lying inside another triangle's edge
         * (T-junctions) split that edge, as world_weld, so no crack shows the black inside (dashed lines under the rear
         * window). Only between triangles that move together: the body parts (names "auto" / "fai"), or within one other
         * part (a wheel turns). The recipe (pieces per split triangle) is found once per model, part models (damage) and
         * triangle count, then rebuilt every frame from the current corners. env S2NC3TJ=0: off. */
        static int tj = -1, wd2; if (tj < 0) { const char *e = getenv("S2NC3TJ"); tj = e ? atoi(e) : 1; e = getenv("S2NC3WELD"); wd2 = e ? atoi(e) : 6; }
        typedef struct { int8_t kind, e; int16_t c; int32_t ref; float t; } TjV;   /* kind 0 own corner c, 1 point ref (tri*3+corner) on own edge e at t, 2 centroid */
        typedef struct { int16_t tri; TjV v[3]; } TjP;
        enum { TSLOTS = 64 }; static TjP *tjr[TSLOTS]; static int tjn[TSLOTS], tjmi[TSLOTS], tjn0[TSLOTS], tjnext; static uint8_t tjok[TSLOTS]; static uint32_t tjkey[TSLOTS];
        if (tj > 0 && mi < 8192 && n > 0) {
            int ts = -1; for (int k = 0; k < TSLOTS; k++) if (tjok[k] && tjmi[k] == (int)mi && tjkey[k] == pkey && tjn0[k] == n) { ts = k; break; }
            if (ts < 0) {
                ts = tjnext; tjnext = (tjnext + 1) % TSLOTS; tjkey[ts] = pkey; tjmi[ts] = (int)mi; tjn0[ts] = n;
                uint8_t body[13] = { 0 };
                for (int s_ = 0; s_ < parts && s_ < 13; s_++) { uint32_t off = 0; for (int L = 0; L < 3 && !off; L++) off = r32(model + 0x18 + 0x34 * (uint32_t)L + 4 * (uint32_t)s_);
                    if (off) { char nm[16]; for (int c = 0; c < 15; c++) { uint32_t a8 = model + off + 0x68 + (uint32_t)c; nm[c] = okr(a8, 1) ? (char)*LIN(a8) : 0; } nm[15] = 0; body[s_] = strstr(nm, "auto") || !strncmp(nm, "fai", 3); } }
                int cap = 0, np_ = 0; TjP *rp = NULL; long nsplit = 0, npts = 0, ndeg = 0, nopen = 0;
                /* open edges: used by one triangle only (a closed body has none). Body parts are placed 1-4 units apart, so
                 * an open edge takes the open corners of the facing part within the weld distance (stitch), other edges
                 * only the corners lying on them (TJ_EPS) */
                static uint8_t eopen[4096][3], copen[4096][3];
                #define TJSAME(P, Q) ((P)[0] == (Q)[0] && (P)[1] == (Q)[1] && (P)[2] == (Q)[2])
                memset(copen, 0, sizeof copen[0] * (size_t)n);
                for (int i = 0; i < n; i++) for (int e = 0; e < 3; e++) {
                    const float *A = out[i].p[e], *B = out[i].p[(e + 1) % 3]; int used = 0;
                    for (int j = 0; j < n && !used; j++) if (j != i) for (int f = 0; f < 3; f++) { const float *C = out[j].p[f], *D = out[j].p[(f + 1) % 3];
                        if ((TJSAME(A, D) && TJSAME(B, C)) || (TJSAME(A, C) && TJSAME(B, D))) { used = 1; break; } }
                    eopen[i][e] = !used; if (!used) { copen[i][e] = copen[i][(e + 1) % 3] = 1; nopen++; }
                }
                #undef TJSAME
                for (int i = 0; i < n; i++) {
                    int gi = out[i].part < 13 && body[out[i].part] ? -1 : out[i].part;
                    struct { float t; int ref; } sp[3][32]; int nsp[3] = { 0, 0, 0 }, any = 0;
                    for (int e = 0; e < 3; e++) {
                        const float *A = out[i].p[e], *B = out[i].p[(e + 1) % 3];
                        float d[3] = { B[0] - A[0], B[1] - A[1], B[2] - A[2] }, L2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
                        if (L2 < 4 * TJ_EPS * TJ_EPS) continue;
                        float L = (float)sqrt((double)L2);
                        float tol = eopen[i][e] && wd2 > 0 ? (float)wd2 : TJ_EPS;
                        for (int j = 0; j < n; j++) { if (j == i) continue; int gj = out[j].part < 13 && body[out[j].part] ? -1 : out[j].part; if (gj != gi) continue;
                            for (int c = 0; c < 3; c++) { if (tol > TJ_EPS && !copen[j][c]) continue;
                                const float *q = out[j].p[c]; float w[3] = { q[0] - A[0], q[1] - A[1], q[2] - A[2] };
                                float u = (w[0] * d[0] + w[1] * d[1] + w[2] * d[2]) / L2; if (u * L <= TJ_EPS || (1 - u) * L <= TJ_EPS) continue;
                                float o[3] = { w[0] - u * d[0], w[1] - u * d[1], w[2] - u * d[2] }; if (o[0] * o[0] + o[1] * o[1] + o[2] * o[2] > tol * tol) continue;
                                int dup = 0; for (int k = 0; k < nsp[e]; k++) if ((sp[e][k].t - u) * L < 0.05f && (u - sp[e][k].t) * L < 0.05f) dup = 1;
                                if (!dup && nsp[e] < 32) { sp[e][nsp[e]].t = u; sp[e][nsp[e]].ref = j * 3 + c; nsp[e]++; } } }
                        for (int k = 1; k < nsp[e]; k++) { float tt = sp[e][k].t; int rr = sp[e][k].ref, m_ = k - 1; while (m_ >= 0 && sp[e][m_].t > tt) { sp[e][m_ + 1] = sp[e][m_]; m_--; } sp[e][m_ + 1].t = tt; sp[e][m_ + 1].ref = rr; }
                        if (nsp[e]) any = 1;
                    }
                    if (!any) continue;
                    TjV loop[3 * 33]; float lp[3 * 33][3]; int nl = 0, edges_with = 0, which = -1;
                    for (int e = 0; e < 3; e++) {
                        loop[nl].kind = 0; loop[nl].c = (int16_t)e; loop[nl].e = 0; loop[nl].ref = 0; loop[nl].t = 0; memcpy(lp[nl], out[i].p[e], 12); nl++;
                        if (nsp[e]) { edges_with++; which = e; }
                        for (int k = 0; k < nsp[e]; k++) { loop[nl].kind = 1; loop[nl].e = (int8_t)e; loop[nl].c = 0; loop[nl].ref = sp[e][k].ref; loop[nl].t = sp[e][k].t;
                            memcpy(lp[nl], out[sp[e][k].ref / 3].p[sp[e][k].ref % 3], 12); nl++; npts++; }
                    }
                    nsplit++;
                    TjV cen = { 2, 0, 0, 0, 0 }; float cp_[3] = { 0, 0, 0 }; for (int k = 0; k < 3; k++) for (int r_ = 0; r_ < 3; r_++) cp_[r_] += out[i].p[k][r_] / 3.0f;
                    #define TJADD(V0, P0, V1, P1, V2, P2) do { float e1_[3] = { (P1)[0] - (P0)[0], (P1)[1] - (P0)[1], (P1)[2] - (P0)[2] }, e2_[3] = { (P2)[0] - (P0)[0], (P2)[1] - (P0)[1], (P2)[2] - (P0)[2] }; \
                        float x_ = e1_[1] * e2_[2] - e1_[2] * e2_[1], y_ = e1_[2] * e2_[0] - e1_[0] * e2_[2], z_ = e1_[0] * e2_[1] - e1_[1] * e2_[0]; \
                        if (x_ * x_ + y_ * y_ + z_ * z_ < 1e-6f) { ndeg++; break; } \
                        if (np_ == cap) { cap = cap ? cap * 2 : 256; rp = realloc(rp, sizeof *rp * (size_t)cap); } rp[np_].tri = (int16_t)i; rp[np_].v[0] = (V0); rp[np_].v[1] = (V1); rp[np_].v[2] = (V2); np_++; } while (0)
                    if (edges_with == 1) { int opp = 0; { int idx = 0; for (int e = 0; e < 3; e++) { if (e == (which + 2) % 3) opp = idx; idx += 1 + nsp[e]; } }
                        for (int j = 1; j + 1 < nl; j++) { int i1 = (opp + j) % nl, i2 = (opp + j + 1) % nl; TJADD(loop[opp], lp[opp], loop[i1], lp[i1], loop[i2], lp[i2]); } }
                    else for (int j = 0; j < nl; j++) { int j2 = (j + 1) % nl; TJADD(cen, cp_, loop[j], lp[j], loop[j2], lp[j2]); }
                    #undef TJADD
                }
                free(tjr[ts]); tjr[ts] = rp; tjn[ts] = np_; tjok[ts] = 1;
                LOG("nc3: model %u, %d triangles, %ld open edges: %ld split at %ld T-junction / stitch points (%ld degenerate pieces dropped) -> %d pieces (S2NC3TJ)", mi, n, nopen, nsplit, npts, ndeg, np_);
            }
            if (tjn[ts]) {   /* rebuild: the first piece of each split triangle takes its place, the others go to the end */
                static CarTri snap[4096]; int n0 = n; memcpy(snap, out, sizeof *out * (size_t)n0);
                int last = -1;
                for (int k = 0; k < tjn[ts]; k++) {
                    const TjP *q = &tjr[ts][k]; const CarTri *src = &snap[q->tri];
                    CarTri *dst; if (q->tri != last) { dst = &out[q->tri]; last = q->tri; } else { if (n >= max) break; dst = &out[n++]; }
                    *dst = *src;
                    for (int c = 0; c < 3; c++) { const TjV *v = &q->v[c]; float *P = dst->p[c];
                        if (v->kind == 0) memcpy(P, src->p[v->c], sizeof src->p[0]);
                        else if (v->kind == 1) { const float *A = src->p[v->e], *B = src->p[(v->e + 1) % 3], *X = snap[v->ref / 3].p[v->ref % 3];
                            P[0] = X[0]; P[1] = X[1]; P[2] = X[2]; P[3] = A[3] + v->t * (B[3] - A[3]); P[4] = A[4] + v->t * (B[4] - A[4]); }
                        else for (int r_ = 0; r_ < 5; r_++) P[r_] = (src->p[0][r_] + src->p[1][r_] + src->p[2][r_]) / 3.0f; }
                }
            }
        }
    }
    {   /* real wheels (user 2026-12-20: "on dirait un bloc avec une feuille collee dessus qui spin"). The 1996 wheel = a tyre
         * part (only untextured 80h polygons: an octagonal prism) + a rim part (2 textured triangles: a square quad in the
         * wheel plane carrying the wheel picture, spinning). Both are replaced by a round tyre (S2WHEELSEG segments,
         * rounded shoulders, black) and a disc on the outer face textured with the same picture (uv = the quad's own
         * affine mapping, so it spins and steers with it); the inner face black. env S2WHEEL=0: the original pieces. */
        static int wh = -1, seg; static double wkr, wkw, wko, wkow, wkop; static char offnames[256];
        if (wh < 0) { const char *e = getenv("S2WHEEL"); wh = e ? atoi(e) : 1; e = getenv("S2WHEELSEG"); seg = e ? atoi(e) : 32; if (seg < 8) seg = 8; if (seg > 64) seg = 64;
            /* proportions (user 2026-12-20 "exagere"): the 1996 block is 0.53 of the car's height across and 48 % as wide as tall
             * (real cars ~0.45 and 30-35 %): radius x S2WHEELR (0.9, the centre lowered as much: still on the ground), width x
             * S2WHEELW (0.65, the outer face kept, the tyre narrows inward) */
            e = getenv("S2WHEELR"); wkr = e ? atof(e) : 0.9; e = getenv("S2WHEELW"); wkw = e ? atof(e) : 0.65;
            if (wkr < 0.5 || wkr > 1.2) wkr = 0.9; if (wkw < 0.2 || wkw > 1.2) wkw = 0.65;
            /* off-road tyres (user 2026-12-20, the yellow team's SUV and the blue team's pick-up only): the tyre grows past the
             * wheel picture (black sidewall around it), wider. Found by the big rim (quad half side >= 120: the SUV) or a part
             * name prefix in S2WHEELOFFNAMES (comma list). S2WHEELOFF = tyre / picture radius (1.15), S2WHEELOFFW = width (0.9) */
            e = getenv("S2WHEELOFF"); wko = e ? atof(e) : 1.0; e = getenv("S2WHEELOFFW"); wkow = e ? atof(e) : 0.9;
            if (wko < 1 || wko > 1.6) wko = 1.0; if (wkow < 0.2 || wkow > 1.2) wkow = 0.9;
            /* user: the bigger tyre scraped the frame -> normal diameter (S2WHEELOFF 1.0), the picture shrinks instead
             * (S2WHEELOFFPIC 0.72 of the tyre radius: a tall black sidewall), lugged tread (S2WHEELOFFSEG 24 blocks a row) */
            e = getenv("S2WHEELOFFPIC"); wkop = e ? atof(e) : 0.72; if (wkop < 0.4 || wkop > 0.9) wkop = 0.72;
            e = getenv("S2WHEELOFFNAMES"); snprintf(offnames, sizeof offnames, ",%s,", e ? e : ""); }
        if (wh > 0 && n > 0) {
            uint8_t only80[13], has[13]; int cnt[13]; memset(only80, 1, sizeof only80); memset(has, 0, sizeof has); memset(cnt, 0, sizeof cnt);
            for (int i = 0; i < n; i++) { int pt = out[i].part; if (pt >= 13) continue; has[pt] = 1; cnt[pt]++; if (out[i].type != 0x80) only80[pt] = 0; }
            double cc[3] = { 0, 0, 0 }; for (int i = 0; i < n; i++) for (int k = 0; k < 3; k++) for (int q = 0; q < 3; q++) cc[q] += out[i].p[k][q] / (3.0 * n);
            static CarTri keep[4096]; int nk = 0; uint8_t drop[13] = { 0 };
            typedef struct { int tyre, rim; } WPair; WPair wp[8]; int nwp = 0;
            for (int tp = 0; tp < 13 && nwp < 8; tp++) if (has[tp] && only80[tp] && cnt[tp] >= 8) {
                double tc[3] = { 0, 0, 0 }; int m3 = 0; for (int i = 0; i < n; i++) if (out[i].part == tp) for (int k = 0; k < 3; k++) { for (int q = 0; q < 3; q++) tc[q] += out[i].p[k][q]; m3++; }
                for (int q = 0; q < 3; q++) tc[q] /= m3;
                int best = -1; double bd = 1e30;
                for (int rp = 0; rp < 13; rp++) if (has[rp] && cnt[rp] == 2 && !only80[rp]) { double rc[3] = { 0, 0, 0 };
                    for (int i = 0; i < n; i++) if (out[i].part == rp) for (int k = 0; k < 3; k++) for (int q = 0; q < 3; q++) rc[q] += out[i].p[k][q] / 6.0;
                    double d = (rc[0] - tc[0]) * (rc[0] - tc[0]) + (rc[1] - tc[1]) * (rc[1] - tc[1]) + (rc[2] - tc[2]) * (rc[2] - tc[2]); if (d < bd) { bd = d; best = rp; } }
                if (best >= 0) { int dup = 0; for (int k = 0; k < nwp; k++) if (wp[k].rim == best) dup = 1; if (!dup) { wp[nwp].tyre = tp; wp[nwp].rim = best; nwp++; } }
            }
            enum { WGMAX = 64 * 20 }; static CarTri gen[8][WGMAX]; int ngen[8] = { 0 };
            int offroad = 0;
            {   char nm0[16] = { 0 }; uint32_t off0 = 0; for (int L = 0; L < 3 && !off0; L++) off0 = r32(model + 0x18 + 0x34 * (uint32_t)L);
                if (off0) for (int c = 0; c < 15; c++) { uint32_t a8 = model + off0 + 0x68 + (uint32_t)c; nm0[c] = okr(a8, 1) ? (char)*LIN(a8) : 0; }
                if (offnames[1] && nm0[0]) { char key[24]; for (int pl = 2; pl <= 6; pl++) { snprintf(key, sizeof key, ",%.*s,", pl, nm0); if (strstr(offnames, key)) offroad = 1; } }
                for (int w = 0; w < nwp && !offroad; w++) {   /* a tyre part that is not round (the blue team's pick-up: radii 57-145) */
                    double tc_[3] = { 0, 0, 0 }; int m_ = 0; for (int i = 0; i < n; i++) if (out[i].part == wp[w].tyre) for (int k = 0; k < 3; k++) { for (int q = 0; q < 3; q++) tc_[q] += out[i].p[k][q]; m_++; }
                    if (!m_) continue; for (int q = 0; q < 3; q++) tc_[q] /= m_; double dmin = 1e30, dmax = 0;
                    for (int i = 0; i < n; i++) if (out[i].part == wp[w].tyre) for (int k = 0; k < 3; k++) { double d = 0; for (int q = 0; q < 3; q++) d += (out[i].p[k][q] - tc_[q]) * (out[i].p[k][q] - tc_[q]); d = sqrt(d); if (d < dmin) dmin = d; if (d > dmax) dmax = d; }
                    if (dmin > 0 && dmax / dmin > 1.4) offroad = 1; }
                for (int w = 0; w < nwp && !offroad; w++) for (int i = 0; i < n; i++) if (out[i].part == wp[w].rim) { const CarTri *t = &out[i];
                    for (int k = 0; k < 3; k++) { int k2 = (k + 1) % 3; double d[3] = { t->p[k][0] - t->p[k2][0], t->p[k][1] - t->p[k2][1], t->p[k][2] - t->p[k2][2] };
                        if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] >= 4.0 * 120 * 120 * 1.9) offroad = 1; } break; } }
            for (int w = 0; w < nwp; w++) {
                const CarTri *rt = NULL; for (int i = 0; i < n && !rt; i++) if (out[i].part == wp[w].rim) rt = &out[i];
                if (!rt) continue;
                double q0[3], e1[3], e2[3]; for (int q = 0; q < 3; q++) { q0[q] = rt->p[0][q]; e1[q] = rt->p[1][q] - q0[q]; e2[q] = rt->p[2][q] - q0[q]; }
                double ax[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] }, al = sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
                if (al < 1e-6) continue; for (int q = 0; q < 3; q++) ax[q] /= al;
                double tc[3] = { 0, 0, 0 }; int m3 = 0; for (int i = 0; i < n; i++) if (out[i].part == wp[w].tyre) for (int k = 0; k < 3; k++) { for (int q = 0; q < 3; q++) tc[q] += out[i].p[k][q]; m3++; }
                for (int q = 0; q < 3; q++) tc[q] /= m3;
                double hw = 0, rad = 0; int nr_ = 0;
                for (int i = 0; i < n; i++) if (out[i].part == wp[w].tyre) for (int k = 0; k < 3; k++) { double d[3] = { out[i].p[k][0] - tc[0], out[i].p[k][1] - tc[1], out[i].p[k][2] - tc[2] }, t = d[0] * ax[0] + d[1] * ax[1] + d[2] * ax[2];
                    if (w_fabs(t) > hw) hw = w_fabs(t); double pr[3] = { d[0] - t * ax[0], d[1] - t * ax[1], d[2] - t * ax[2] }; rad += sqrt(pr[0] * pr[0] + pr[1] * pr[1] + pr[2] * pr[2]); nr_++; }
                rad /= nr_; (void)rad;
                /* the picture's radius: half the quad's side (the picture covers the square) */
                double side = sqrt(e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]), side2 = sqrt(e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2]); double qr = (side < side2 ? side : side2) * 0.5;
                for (int k = 0; k < 3; k++) for (int k2 = k + 1; k2 < 3; k2++) { double d[3] = { rt->p[k][0] - rt->p[k2][0], rt->p[k][1] - rt->p[k2][1], rt->p[k][2] - rt->p[k2][2] }, l = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]); if (l * 0.5 < qr) qr = l * 0.5; }
                if (hw < 1 || rad < 1 || qr < 1) continue;
                /* outward = minus the rim's stored normal (the game shows the picture from the side it points away from; stored
                 * normals point inward: 0 % agree with the winding). The centre-to-wheel test flipped on front wheels steered
                 * past ~25 deg (picture on the inner face: black wheel in fast tight turns) */
                double sn = rt->n[0] * ax[0] + rt->n[1] * ax[1] + rt->n[2] * ax[2];
                double out_s = sn != 0 ? (sn < 0 ? 1 : -1) : ((tc[0] - cc[0]) * ax[0] + (tc[1] - cc[1]) * ax[1] + (tc[2] - cc[2]) * ax[2] >= 0 ? 1 : -1);   /* +ax = outward */
                double oa[3] = { ax[0] * out_s, ax[1] * out_s, ax[2] * out_s };
                /* in-plane frame from the quad (spins with the wheel) */
                double U[3] = { e1[0], e1[1], e1[2] }; double ul = sqrt(U[0] * U[0] + U[1] * U[1] + U[2] * U[2]); for (int q = 0; q < 3; q++) U[q] /= ul;
                double V[3] = { oa[1] * U[2] - oa[2] * U[1], oa[2] * U[0] - oa[0] * U[2], oa[0] * U[1] - oa[1] * U[0] };
                /* uv of a point in the quad plane: the affine map of the first rim triangle */
                double g11 = e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2], g12 = e1[0] * e2[0] + e1[1] * e2[1] + e1[2] * e2[2], g22 = e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2], det = g11 * g22 - g12 * g12;
                if (w_fabs(det) < 1e-9) continue;
                /* the wheel centre = the tyre's centre (the picture quad lies on the OUTER face: offset = half width, measured) */
                double qc[3] = { tc[0], tc[1], tc[2] };   /* (in-plane position replaced by the picture's centre below: a non-round tyre part skews its mean) */
                CarTri *G = gen[w]; int ng = 0; CarTri base = *rt;
                #define WUV(P, UV) do { double d_[3] = { (P)[0] - q0[0], (P)[1] - q0[1], (P)[2] - q0[2] }, b1 = d_[0] * e1[0] + d_[1] * e1[1] + d_[2] * e1[2], b2 = d_[0] * e2[0] + d_[1] * e2[1] + d_[2] * e2[2]; \
                    double al_ = (b1 * g22 - b2 * g12) / det, be_ = (b2 * g11 - b1 * g12) / det; \
                    (UV)[0] = (float)(rt->p[0][3] + al_ * (rt->p[1][3] - rt->p[0][3]) + be_ * (rt->p[2][3] - rt->p[0][3])); \
                    (UV)[1] = (float)(rt->p[0][4] + al_ * (rt->p[1][4] - rt->p[0][4]) + be_ * (rt->p[2][4] - rt->p[0][4])); } while (0)
                /* rings across the tread: (axial offset in half widths, radius factor) */
                static const double ring[6][2] = { { -1, 0.90 }, { -0.88, 0.975 }, { -0.62, 1.0 }, { 0.62, 1.0 }, { 0.88, 0.975 }, { 1, 0.90 } };
                /* the picture's centre = the quad's centre (mean of the rim part's 6 corners = the square's centre) */
                double pm[3] = { 0, 0, 0 }; for (int i = 0; i < n; i++) if (out[i].part == wp[w].rim) for (int k = 0; k < 3; k++) for (int q = 0; q < 3; q++) pm[q] += out[i].p[k][q] / 6.0;
                { double t_ = (tc[0] - pm[0]) * ax[0] + (tc[1] - pm[1]) * ax[1] + (tc[2] - pm[2]) * ax[2]; for (int q = 0; q < 3; q++) qc[q] = pm[q] + t_ * ax[q]; }
                double R = qr * wkr * (offroad ? wko : 1);   /* the tyre's outer radius */
                double Rp = offroad ? R * wkop : qr * wkr;    /* the picture's radius on the face */
                { double dn = qr - R; qc[1] -= dn; }   /* the bottom stays where it was (world y up): lowered, or raised for off-road tyres */
                /* narrower: axial offsets a in [-1, 1] map to [1 - 2 wkw, 1] (outer face kept) */
                double kw_ = offroad ? wkow : wkw, ao = 1 - kw_, as = kw_;
                #define WPT(OUT, AXOFF, RF, TH) do { double c_ = w_cos(TH), s_ = w_sin(TH); for (int q_ = 0; q_ < 3; q_++) (OUT)[q_] = (float)(qc[q_] + oa[q_] * (ao + as * (AXOFF)) * hw + R * (RF) * (c_ * U[q_] + s_ * V[q_])); } while (0)
                #define WTRI(A, B, C, TY, TEX, UVA, UVB, UVC) do { if (ng < WGMAX) { CarTri *t_ = &G[ng++]; *t_ = base; t_->type = (TY); t_->tex = (TEX); \
                    memcpy(t_->p[0], (A), 12); memcpy(t_->p[1], (B), 12); memcpy(t_->p[2], (C), 12); \
                    t_->p[0][3] = (UVA)[0]; t_->p[0][4] = (UVA)[1]; t_->p[1][3] = (UVB)[0]; t_->p[1][4] = (UVB)[1]; t_->p[2][3] = (UVC)[0]; t_->p[2][4] = (UVC)[1]; \
                    float f1_[3] = { t_->p[1][0] - t_->p[0][0], t_->p[1][1] - t_->p[0][1], t_->p[1][2] - t_->p[0][2] }, f2_[3] = { t_->p[2][0] - t_->p[0][0], t_->p[2][1] - t_->p[0][1], t_->p[2][2] - t_->p[0][2] }; \
                    float gx_ = f1_[1] * f2_[2] - f1_[2] * f2_[1], gy_ = f1_[2] * f2_[0] - f1_[0] * f2_[2], gz_ = f1_[0] * f2_[1] - f1_[1] * f2_[0], gl_ = (float)sqrt((double)(gx_ * gx_ + gy_ * gy_ + gz_ * gz_)); \
                    if (gl_ > 0) { t_->n[0] = -gx_ / gl_; t_->n[1] = -gy_ / gl_; t_->n[2] = -gz_ / gl_; } t_->part = (TY) == 0x80 ? wp[w].tyre : wp[w].rim; t_->var = 0; } } while (0)
                static const float zuv[2] = { 0, 0 };
                #define WTRI0(A, B, C) do { int b_ = ng; WTRI(A, B, C, 0x80, -1, zuv, zuv, zuv); if (ng > b_) { G[ng - 1].n[0] = G[ng - 1].n[1] = G[ng - 1].n[2] = 0; } } while (0)   /* walls: both sides (no back-face test) */
                /* axial offset for a depth below the outer face, in units */
                #define WAX(DEPTH) (1 - (DEPTH) / (as * hw))
                int sg = offroad ? (int)(seg * 0.75) : seg; if (sg < 12) sg = 12;
                double dth = 2 * 3.14159265358979 / sg;
                /* the face: a dished wheel (picture radius fractions, depth in tyre radii) */
                static const double dishN[5][2] = { { 0, 0.07 }, { 0.50, 0.065 }, { 0.62, 0.015 }, { 0.72, 0 }, { 1.0, 0 } };
                static const double dishO[5][2] = { { 0, 0.11 }, { 0.45, 0.10 }, { 0.58, 0.025 }, { 0.68, 0 }, { 1.0, 0.0 } };
                const double (*dish)[2] = offroad ? dishO : dishN;
                double rf = ring[5][1], rpf = Rp / R < rf ? Rp / R : rf;
                for (int k = 0; k < sg; k++) {
                    double t0 = k * dth, t1 = (k + 1) * dth;
                    if (!offroad) {   /* smooth tread with rounded shoulders */
                        for (int rr = 0; rr + 1 < 6; rr++) { float a0[3], a1[3], b0[3], b1[3];
                            WPT(a0, ring[rr][0], ring[rr][1], t0); WPT(a1, ring[rr][0], ring[rr][1], t1); WPT(b0, ring[rr + 1][0], ring[rr + 1][1], t0); WPT(b1, ring[rr + 1][0], ring[rr + 1][1], t1);
                            WTRI(a0, a1, b1, 0x80, -1, zuv, zuv, zuv); WTRI(a0, b1, b0, 0x80, -1, zuv, zuv, zuv); }
                    } else {   /* lugged tread: two staggered rows of blocks, grooves 5 % deep; the shoulders carry the lugs */
                        static const double rl[4][2] = { { -1, 0.90 }, { -0.84, 0.975 }, { -0.5, 1.0 }, { 0, 1.0 } };   /* left half; the right half mirrors it */
                        for (int h = 0; h < 2; h++) {
                            double sc = ((k + h) & 1) ? 0.95 : 1.0, scp = ((k + h + 1) & 1) ? 0.95 : 1.0, sgn = h ? -1 : 1;
                            float P0[4][3], P1[4][3], Q0[4][3];
                            for (int i = 0; i < 4; i++) { double f = i == 0 ? rl[i][1] : rl[i][1] * sc, fp = i == 0 ? rl[i][1] : rl[i][1] * scp;
                                WPT(P0[i], sgn * rl[i][0], f, t0); WPT(P1[i], sgn * rl[i][0], f, t1); WPT(Q0[i], sgn * rl[i][0], fp, t0); }
                            for (int i = 0; i + 1 < 4; i++) { if (!h) { WTRI(P0[i], P1[i], P1[i + 1], 0x80, -1, zuv, zuv, zuv); WTRI(P0[i], P1[i + 1], P0[i + 1], 0x80, -1, zuv, zuv, zuv); }
                                                              else { WTRI(P0[i], P1[i + 1], P1[i], 0x80, -1, zuv, zuv, zuv); WTRI(P0[i], P0[i + 1], P1[i + 1], 0x80, -1, zuv, zuv, zuv); } }
                            /* block side at t0 (towards the previous segment, whose height differs) */
                            WTRI0(P0[0], Q0[1], P0[1]); for (int i = 1; i + 1 < 4; i++) { WTRI0(Q0[i], Q0[i + 1], P0[i + 1]); WTRI0(Q0[i], P0[i + 1], P0[i]); }
                        }
                        { float L0[3], L1[3], R0[3], R1[3]; double sl = (k & 1) ? 0.95 : 1.0, sr = ((k + 1) & 1) ? 0.95 : 1.0;   /* the step between the rows */
                          WPT(L0, 0, sl, t0); WPT(L1, 0, sl, t1); WPT(R0, 0, sr, t0); WPT(R1, 0, sr, t1); WTRI0(L0, L1, R1); WTRI0(L0, R1, R0); }
                    }
                    /* outer face: the dished picture (uv: the picture's own circle, quad centre, full picture radius qr) */
                    { double c0_ = w_cos(t0), s0_ = w_sin(t0), c1_ = w_cos(t1), s1_ = w_sin(t1);
                      float A0[5][3], A1[5][3]; float UA0[5][2], UA1[5][2];
                      for (int i = 0; i < 5; i++) { double fr = dish[i][0], ax_ = WAX(dish[i][1] * R);
                          WPT(A0[i], ax_, rpf * fr, t0); WPT(A1[i], ax_, rpf * fr, t1);
                          float f0[3], f1[3]; for (int q = 0; q < 3; q++) { f0[q] = (float)(pm[q] + qr * fr * (c0_ * U[q] + s0_ * V[q])); f1[q] = (float)(pm[q] + qr * fr * (c1_ * U[q] + s1_ * V[q])); }
                          WUV(f0, UA0[i]); WUV(f1, UA1[i]); }
                      WTRI(A0[0], A0[1], A1[1], rt->type, rt->tex, UA0[0], UA0[1], UA1[1]);
                      for (int i = 1; i + 1 < 5; i++) { WTRI(A0[i], A0[i + 1], A1[i + 1], rt->type, rt->tex, UA0[i], UA0[i + 1], UA1[i + 1]); WTRI(A0[i], A1[i + 1], A1[i], rt->type, rt->tex, UA0[i], UA1[i + 1], UA1[i]); }
                      if (rpf < rf) { float s0[3], s1[3], m0[3], m1[3]; double rm = (rpf + rf) / 2;   /* black sidewall, bulging a little */
                          WPT(m0, WAX(-0.02 * R), rm, t0); WPT(m1, WAX(-0.02 * R), rm, t1); WPT(s0, 1, rf, t0); WPT(s1, 1, rf, t1);
                          WTRI(A0[4], m0, m1, 0x80, -1, zuv, zuv, zuv); WTRI(A0[4], m1, A1[4], 0x80, -1, zuv, zuv, zuv);
                          WTRI(m0, s0, s1, 0x80, -1, zuv, zuv, zuv); WTRI(m0, s1, m1, 0x80, -1, zuv, zuv, zuv); } }
                    { float c0[3], p0[3], p1[3]; double rf0 = ring[0][1]; WPT(c0, -1, 0, 0); WPT(p0, -1, rf0, t0); WPT(p1, -1, rf0, t1); WTRI(c0, p1, p0, 0x80, -1, zuv, zuv, zuv); }
                }
                #undef WTRI0
                #undef WAX
                #undef WUV
                #undef WPT
                #undef WTRI
                ngen[w] = ng; drop[wp[w].tyre] = drop[wp[w].rim] = 1;
            }
            if (nwp) {
                for (int i = 0; i < n; i++) if (out[i].part >= 13 || !drop[out[i].part]) keep[nk++] = out[i];
                {   /* visual wheel contact: a tyre that went into the ground (the 1996 wheel's bottom, kept above, was often below the
                     * road surface) is lifted onto it, as a suspension compressing; at most half the tyre radius, and only ground
                     * between the tyre's bottom (minus a radius) and its centre counts (not a wall, a bridge above). S2WHEELGROUND=0 off */
                    static int wg = -1; if (wg < 0) { const char *e = getenv("S2WHEELGROUND"); wg = e ? atoi(e) : 1; }
                    for (int w = 0; w < nwp && wg; w++) {
                        if (!ngen[w]) continue;
                        float y0 = 1e30f, y1 = -1e30f; double sx = 0, sz = 0; int nv_ = 0;
                        for (int k = 0; k < ngen[w]; k++) for (int q = 0; q < 3; q++) { float y = gen[w][k].p[q][1]; if (y < y0) y0 = y; if (y > y1) y1 = y; sx += gen[w][k].p[q][0]; sz += gen[w][k].p[q][2]; nv_++; }
                        float R = (y1 - y0) * 0.5f, cy = (y0 + y1) * 0.5f, gy; static long nw_, nf_; nw_++;
                        int hit = R >= 1 && ground_y((float)(sx / nv_), (float)(sz / nv_), y0 - R, cy, &gy); if (hit) nf_++;
                        if (nw_ == 2000 || nw_ % 50000 == 0) LOG("nc3: wheel contact: %ld wheels seen, ground found under %ld", nw_, nf_);
                        if (!hit || gy <= y0) continue;
                        float lift = gy - y0; if (lift > 0.5f * R) lift = 0.5f * R;
                        for (int k = 0; k < ngen[w]; k++) for (int q = 0; q < 3; q++) gen[w][k].p[q][1] += lift;
                        { static long nl_, nlc; static double sf; nl_++; sf += lift / R; if (lift >= 0.5f * R) nlc++;
                          if (nl_ == 1000 || nl_ % 20000 == 0) LOG("nc3: wheel contact: %ld wheels lifted onto the ground, mean %.0f %% of the radius, %ld at the limit", nl_, 100.0 * sf / nl_, nlc); }
                    }
                }
                for (int w = 0; w < nwp; w++) for (int k = 0; k < ngen[w] && nk < max; k++) keep[nk++] = gen[w][k];
                memcpy(out, keep, sizeof *out * (size_t)nk); n = nk;
                static uint8_t wl[8192]; if (mi < 8192 && !wl[mi]) { wl[mi] = 1; LOG("nc3: model %u: %d wheels rebuilt (%d segments%s) -> %d triangles (S2WHEEL)", mi, nwp, seg, offroad ? ", off-road tyres" : "", n);
                    char names[13 * 16 + 1] = { 0 }; int ln = 0;
                    for (int s_ = 0; s_ < parts && s_ < 13; s_++) { uint32_t off = 0; for (int L = 0; L < 3 && !off; L++) off = r32(model + 0x18 + 0x34 * (uint32_t)L + 4 * (uint32_t)s_);
                        if (!off) continue; for (int c = 0; c < 15; c++) { uint32_t a8 = model + off + 0x68 + (uint32_t)c; char ch = okr(a8, 1) ? (char)*LIN(a8) : 0; if (!ch) break; if (ln < 13 * 16 - 1 && ch > 32 && ch < 127) names[ln++] = ch; } if (ln < 13 * 16 - 1) names[ln++] = ' '; }
                    names[ln] = 0; LOG("nc3: model %u parts: %s", mi, names); }
            }
        }
    }
    {   /* probe (env S2NC3DUMP): the repaired triangles of each model once, to shot_dir\\car_<model>.txt (part x y z u v x3) */
        static int dm = -1; static uint8_t dd[8192]; if (dm < 0) { const char *e = getenv("S2NC3DUMP"); dm = e && atoi(e); }
        if (dm && mi < 8192 && !dd[mi] && n > 50) { dd[mi] = 1; char fp[700]; snprintf(fp, sizeof fp, "%s\\car_%u.txt", shot_dir, mi); FILE *df = fopen(fp, "w");
            if (df) { for (int i = 0; i < n; i++) { fprintf(df, "%d %d", out[i].part, out[i].type); for (int k = 0; k < 3; k++) fprintf(df, " %.4f %.4f %.4f %.4f %.4f", out[i].p[k][0], out[i].p[k][1], out[i].p[k][2], out[i].p[k][3], out[i].p[k][4]); fprintf(df, "\n"); } fclose(df); } }
    }
    {   /* probe (once per model, env S2NC3SEAM): vertices of different parts that nearly meet: seams between parts (body / front / rear) */
        static int seam = -1; static uint8_t done[8192]; if (seam < 0) { const char *e = getenv("S2NC3SEAM"); seam = e && atoi(e); }
        if (seam && mi < 8192 && !done[mi] && n > 50) { done[mi] = 1; long eq = 0, near[5] = { 0 }; double mx = 0;
            for (int i = 0; i < n; i++) for (int a = 0; a < 3; a++) { const float *p = out[i].p[a]; double best = 1e9;
                for (int j = 0; j < n; j++) if (out[j].part != out[i].part && out[j].part < 13 && out[i].part < 13) for (int b = 0; b < 3; b++) {
                    const float *q = out[j].p[b]; double d = (p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]); if (d < best) best = d; }
                best = sqrt(best); if (best < 0.05) eq++; else if (best < 12) { near[best < 1 ? 0 : best < 2 ? 1 : best < 4 ? 2 : best < 8 ? 3 : 4]++; if (best > mx) mx = best; } }
            LOG("nc3 seam: model %u, %d tris: corners shared with another part %ld, near-miss <1 %ld, 1-2 %ld, 2-4 %ld, 4-8 %ld, 8-12 %ld units (max %.1f)", mi, n, eq, near[0], near[1], near[2], near[3], near[4], mx); }
    }
    return n;
}

/* NC4 (HD car models, 2026-12-07): the car object's transform (model space of the dumps -> world: w = R v + T, R in the
 * column order of xf) and its model signature (L0 vertex / polygon counts of every part, e.g. "86/48 4/1 14/9 ..."),
 * which names a car type whatever its index in the track's model table. */
int car_object_xform(uint32_t o, double R[9], double T[3])
{
    sin_init();
    int32_t a[3] = { (int32_t)r32(o + 0x14), (int32_t)r32(o + 0x18), (int32_t)r32(o + 0x1c) };
    rot(a[0], a[1], a[2], R);
    for (int i = 0; i < 3; i++) T[i] = (int32_t)r32(o + 8 + 4 * (uint32_t)i);
    return 1;
}
int car_signature(uint32_t o, char *buf, int n)
{
    uint32_t mtab = r32(va_to_lin_pub(0x154760)), mi = r32(o);
    buf[0] = 0;
    if (mi >= 8192 || !okr(mtab + 4 * mi, 4)) return 0;
    uint32_t model = r32(mtab + 4 * mi);
    if (!okr(model, 0xc0)) return 0;
    int parts = (int)r32(model + 0x14); if (parts < 1 || parts > 13) return 0;
    int k = 0;
    for (int s = 0; s < parts && k < n - 24; s++) {
        uint32_t off = r32(model + 0x18 + 4 * (uint32_t)s);
        if (!off || !okr(model + off, 0x18)) { k += snprintf(buf + k, (size_t)(n - k), "%s-", s ? " " : ""); continue; }
        k += snprintf(buf + k, (size_t)(n - k), "%s%u/%u", s ? " " : "", r32(model + off + 0x10), r32(model + off + 0x14));
    }
    return 1;
}
