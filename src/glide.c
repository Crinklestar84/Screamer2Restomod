/* Glide 2.x (SST-1 / Voodoo Graphics) implementation on top of render.h.
 * Only the API surface Screamer 2 imports is provided. Arguments arrive as
 * raw 32-bit stack slots from the game (stdcall); pointers are linear. */
#include "runtime.h"
#include "glide.h"
#include "render.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#define _mkdir(d) mkdir(d, 0755)
#endif

#ifdef _WIN32
extern const RBackend render_gl, render_d3d12;
extern int host_renderer;
const RBackend *render = &render_gl;
#else
const RBackend *render = &render_sw;
extern const RBackend render_gl;
#endif

#define F(i) (*(const float *)&a[i])
#define P(i) LIN(a[i])

/* ------------------------------------------------------------ Glide state */
static RState st;
static int win_w = 640, win_h = 480, color_format;   /* GR_COLORFORMAT_* */
static int lfb_locked;
static uint32_t lfb_lin, lfb_buf_type, lfb_write_mode;
static uint16_t *lfb_snapshot;
static int lfb_origin_lower;
static uint32_t tex_min_addr = 0, tex_max_addr = 0x200000;  /* 2 MB TMU */
static uint8_t tmu_mem[0x1000000];   /* room for env S2TMUMB up to 16 */
static uint32_t ncc_dummy;
static uint8_t fog_table[64];
static float snap_bias = 0;

/* palette for P_8 / AP_88 textures */
static uint32_t tex_palette[256];
static uint32_t palette_gen = 1, tmu_gen = 1;
static uint64_t palette_hash;
static void palette_rehash(void)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 256; i++) { h ^= tex_palette[i]; h *= 1099511628211ull; }
    palette_hash = h;
}

/* current texture source */
typedef struct { uint32_t addr; int small_lod, large_lod, aspect, format; } TexSrc;
static TexSrc cur_tex;
static int cur_tex_valid;

/* ---------------------------------------------------------- color helpers */
/* 5/6-bit -> 8-bit by bit replication, as the Voodoo does */
#define X5(x) ((uint32_t)(((x) << 3) | ((x) >> 2)))
#define X6(x) ((uint32_t)(((x) << 2) | ((x) >> 4)))
static uint32_t to_argb(uint32_t c)
{
    switch (color_format) {
    case 1: /* ABGR */ return (c & 0xff00ff00u) | ((c & 0xff) << 16) | ((c >> 16) & 0xff);
    case 2: /* RGBA */ return (c >> 8) | (c << 24);
    case 3: /* BGRA */ return ((c & 0xff) << 24) | ((c & 0xff00) << 8) | ((c >> 8) & 0xff00) | (c >> 24);
    default: return c;
    }
}

/* ------------------------------------------------------- texture formats */
static int lod_dim(int lod) { int d = 256 >> lod; return d < 1 ? 1 : d; }
static void lod_wh(int lod, int aspect, int *w, int *h)
{
    int d = lod_dim(lod);
    *w = *h = d;
    if (aspect < 3) { *h = d >> (3 - aspect); }      /* 8x1, 4x1, 2x1 */
    else if (aspect > 3) { *w = d >> (aspect - 3); } /* 1x2, 1x4, 1x8 */
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
}
static int fmt_bpp(int fmt) { return fmt >= 8 ? 2 : 1; }
static uint32_t level_bytes(int lod, int aspect, int fmt)
{
    int w, h; lod_wh(lod, aspect, &w, &h);
    uint32_t b = (uint32_t)w * h * fmt_bpp(fmt);
    return (b + 7) & ~7u;
}
static uint32_t mem_required(int small_lod, int large_lod, int aspect, int fmt)
{
    uint32_t t = 0;
    for (int l = large_lod; l <= small_lod; l++) t += level_bytes(l, aspect, fmt);
    return t;
}

static uint32_t texel(const uint8_t *p, int fmt)
{
    uint32_t v = fmt_bpp(fmt) == 2 ? (p[0] | p[1] << 8) : p[0];
    uint32_t r, g, b, al = 255;
    switch (fmt) {
    case 0: r = (v >> 5) * 255 / 7; g = ((v >> 2) & 7) * 255 / 7; b = (v & 3) * 255 / 3; break;      /* RGB332 */
    case 2: return (v << 24) | 0xffffff;                                                            /* A8 */
    case 3: return 0xff000000u | v << 16 | v << 8 | v;                                               /* I8 */
    case 4: { uint32_t i = (v & 15) * 17; al = (v >> 4) * 17; return al << 24 | i << 16 | i << 8 | i; } /* AI44 */
    case 5: return tex_palette[v] | 0xff000000u;                                                     /* P8 */
    case 8: al = v >> 8; v &= 0xff; r = (v >> 5) * 255 / 7; g = ((v >> 2) & 7) * 255 / 7; b = (v & 3) * 255 / 3; break;
    case 10: r = X5(v >> 11); g = X6((v >> 5) & 63); b = X5(v & 31); break; /* 565 */
    case 11: al = (v & 0x8000) ? 255 : 0; r = X5((v >> 10) & 31); g = X5((v >> 5) & 31); b = X5(v & 31); break;
    case 12: al = (v >> 12) * 17; r = ((v >> 8) & 15) * 17; g = ((v >> 4) & 15) * 17; b = (v & 15) * 17; break;
    case 13: { uint32_t i = v & 0xff; al = v >> 8; return al << 24 | i << 16 | i << 8 | i; }
    case 14: return (tex_palette[v & 0xff] & 0xffffff) | ((v >> 8) << 24);
    default: r = g = b = v & 0xff; break;
    }
    return al << 24 | r << 16 | g << 8 | b;
}

/* used part of a texture box (user 2026-12-20, green line at the top of two garage walls): a 128x8 picture sits in a
 * 128x16 box (the nearest Glide shape) whose other half holds the next picture; the game's texture coordinates stay in
 * the used part, but bilinear filtering at its edge mixed in the next picture's first row. worlddump.c tells (from the
 * record's s / t scale) which part is used; the copy for the GPU repeats the used part's edge rows / columns into the
 * rest of the box (texture memory itself is not changed). Downloads note source pointer -> address to find the box. */
typedef struct { const uint8_t *src; uint32_t addr; } DlNote;
static DlNote dl_note_tab[1024];
static struct { uint32_t addr; int w, h, fmt, uw, uh; uint32_t hash; } tex_used[64]; static int tex_used_n;
/* the picture a note is about (user 2026-12-21, "mauvaises textures" in the Time Attack 3D maps and the championship cards):
 * menus load other pictures at the same texture memory address with the same shape; the note of a world texture then cropped
 * them and repeated their edge rows (streaks). A note now holds its picture's hash and applies only to that picture. */
static uint32_t tex_hash(const uint8_t *p, size_t n) { uint32_t h = 2166136261u; for (size_t i = 0; i < n; i += 7) h = (h ^ p[i]) * 16777619u; return h ^ (uint32_t)n; }
static unsigned dl_slot(const uint8_t *p) { return (unsigned)(((uintptr_t)p >> 3) * 2654435761u) & 1023; }
static void tex_invalidate(uint32_t lo, uint32_t hi);
void glide_tex_used(const uint8_t *src, int w, int h, int fmt, int uw, int uh)
{
    DlNote *d = &dl_note_tab[dl_slot(src)]; if (d->src != src) return;
    uint32_t hs = tex_hash(src, (size_t)w * h * (fmt >= 8 ? 2 : 1));
    for (int i = 0; i < tex_used_n; i++) if (tex_used[i].addr == d->addr && tex_used[i].w == w && tex_used[i].h == h && tex_used[i].fmt == fmt && tex_used[i].hash == hs) { tex_used[i].uw = uw; tex_used[i].uh = uh; return; }
    int i = tex_used_n < 64 ? tex_used_n++ : (int)(d->addr % 64);
    tex_used[i].addr = d->addr; tex_used[i].w = w; tex_used[i].h = h; tex_used[i].fmt = fmt; tex_used[i].uw = uw; tex_used[i].uh = uh; tex_used[i].hash = hs;
    tex_invalidate(d->addr, d->addr + (uint32_t)(w * h * (fmt >= 8 ? 2 : 1)));
}
static void tex_used_fill(uint32_t *buf, uint32_t addr, int w, int h, int fmt)
{
    static int on = -1; if (on < 0) { const char *e = getenv("S2TEXEDGE"); on = e ? atoi(e) : 1; }
    if (!on) return;
    for (int i = 0; i < tex_used_n; i++) {
        if (tex_used[i].addr != addr || tex_used[i].w != w || tex_used[i].h != h || tex_used[i].fmt != fmt) continue;
        {   size_t n = (size_t)w * h * (fmt >= 8 ? 2 : 1); uint32_t a = addr & (uint32_t)(sizeof tmu_mem - 1);
            if (a + n > sizeof tmu_mem || tex_hash(tmu_mem + a, n) != tex_used[i].hash) continue; }   /* another picture there now */
        int uw = tex_used[i].uw, uh = tex_used[i].uh;
        for (int y = uh; y < h; y++) memcpy(buf + (size_t)y * w, buf + (size_t)(y < (uh + h) / 2 ? uh - 1 : 0) * w, 4 * (size_t)w);   /* below: last row, then the first (wrap) */
        for (int y = 0; y < h; y++) for (int x = uw; x < w; x++) buf[y * w + x] = buf[y * w + (x < (uw + w) / 2 ? uw - 1 : 0)];
        return;
    }
}
/* texture cache: key = source description + generations */
typedef struct { TexSrc src; uint64_t pal_hash; uint32_t pal_gen, mem_gen; int handle; uint32_t used; uint32_t lo, hi; } TexCache;
#define TEXCACHE 512
static TexCache tcache[TEXCACHE];
static uint32_t tcache_clock;

static int texture_for(const TexSrc *s)
{
    for (int i = 0; i < TEXCACHE; i++) {
        TexCache *e = &tcache[i];
        if (e->used && !memcmp(&e->src, s, sizeof *s) &&
            (e->pal_hash == palette_hash || (s->format != 5 && s->format != 14))) { e->used = ++tcache_clock; return e->handle; }
    }
    int w, h; lod_wh(s->large_lod, s->aspect, &w, &h);
    uint32_t *buf = malloc(w * h * 4);
    const uint8_t *src = tmu_mem + (s->addr & (sizeof tmu_mem - 1));
    int bpp = fmt_bpp(s->format);
    for (int i = 0; i < w * h; i++) {
        if ((s->addr & (sizeof tmu_mem - 1)) + (i + 1) * bpp > sizeof tmu_mem) { buf[i] = 0; continue; }
        buf[i] = texel(src + i * bpp, s->format);
    }
    tex_used_fill(buf, s->addr, w, h, s->format);
    /* bleed colour into fully transparent texels so bilinear filtering does
     * not drag a dark halo around alpha-tested/blended sprites (trees, birds) */
    {
        int any = 0;
        for (int i = 0; i < w * h && !any; i++) if (!(buf[i] >> 24)) any = 1;
        if (any) {
            uint32_t *tmp = malloc((size_t)w * h * 4); memcpy(tmp, buf, (size_t)w * h * 4);
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
                uint32_t c = tmp[y * w + x]; if (c >> 24) continue;
                int r = 0, g = 0, b = 0, n = 0;
                for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                    int xx = (x + dx) & (w - 1), yy = (y + dy) & (h - 1);
                    uint32_t q = tmp[yy * w + xx]; if (!(q >> 24)) continue;
                    r += q >> 16 & 255; g += q >> 8 & 255; b += q & 255; n++;
                }
                if (n) buf[y * w + x] = (uint32_t)(r / n) << 16 | (uint32_t)(g / n) << 8 | (uint32_t)(b / n);
            }
            free(tmp);
        }
    }
    /* evict LRU */
    int victim = 0;
    for (int i = 0; i < TEXCACHE; i++) { if (!tcache[i].used) { victim = i; break; } if (tcache[i].used < tcache[victim].used) victim = i; }
    if (tcache[victim].used) render->texture_destroy(tcache[victim].handle);
    tcache[victim].src = *s; tcache[victim].pal_gen = palette_gen; tcache[victim].pal_hash = palette_hash; tcache[victim].mem_gen = tmu_gen;
    tcache[victim].lo = s->addr; tcache[victim].hi = s->addr + (uint32_t)w * h * bpp;
    tcache[victim].handle = render->texture_create(w, h, buf);
    perf.tex_uploads++;
    tcache[victim].used = ++tcache_clock;
    free(buf);
    return tcache[victim].handle;
}

/* SK2 sky dome (nrcam.c sky_quad): a texture of our own copied from the current one (the cache handles are destroyed and
 * their slots reused when the game rewrites texture memory, so the game's handle is not safe past its own draw). Made again
 * only when the source texels, place or palette change. */
float glide_sky_sun[3];   /* SK4: sun spot in the sky picture: u, v, strength (0 = none) */
float glide_sky_rgb[3] = { 0.55f, 0.65f, 0.85f };   /* SK3 sky light: mean colour of the upper 60% of the sky picture (above the tree line) */
/* HD sky pictures (user 2026-12-08: "upscale les ciels, le plus réaliste"): every sky picture is saved once to
 * sky_src\<id>.bmp; an AI-upscaled version made offline (tools/sky_hd.ps1, Real-ESRGAN) in sky_hd\<id>.bmp replaces it.
 * 24/32-bit uncompressed BMP. */
void sky_bmp_save(const char *fn, const uint32_t *px, int w, int h)
{
    FILE *f = fopen(fn, "rb"); if (f) { fclose(f); return; }
    f = fopen(fn, "wb"); if (!f) return;
    uint8_t hd[54] = { 'B', 'M' }; uint32_t sz = 54 + (uint32_t)(w * h * 4);
    memcpy(hd + 2, &sz, 4); hd[10] = 54; hd[14] = 40; memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 32;
    fwrite(hd, 1, 54, f);
    for (int y = h - 1; y >= 0; y--) fwrite(px + (size_t)y * w, 4, (size_t)w, f);
    fclose(f);
}
uint32_t *sky_bmp_load(const char *fn, int *ow, int *oh)
{
    FILE *f = fopen(fn, "rb"); if (!f) return NULL;
    uint8_t hd[54]; uint32_t *o = NULL;
    if (fread(hd, 1, 54, f) == 54 && hd[0] == 'B' && hd[1] == 'M') {
        int32_t w, h; uint32_t off, comp; uint16_t bpp; memcpy(&off, hd + 10, 4); memcpy(&w, hd + 18, 4); memcpy(&h, hd + 22, 4); memcpy(&bpp, hd + 28, 2); memcpy(&comp, hd + 30, 4);
        int flip = h > 0; if (h < 0) h = -h;
        if (w > 0 && h > 0 && w <= 8192 && h <= 8192 && (bpp == 24 || bpp == 32) && (comp == 0 || (comp == 3 && bpp == 32))) {
            int bp = bpp / 8; size_t row = ((size_t)w * bp + 3) & ~(size_t)3; uint8_t *r = malloc(row);
            o = malloc((size_t)w * h * 4); fseek(f, (long)off, SEEK_SET);
            for (int y = 0; y < h && o && r; y++) {
                if (fread(r, 1, row, f) != row) { free(o); o = NULL; break; }
                uint32_t *d = o + (size_t)(flip ? h - 1 - y : y) * w;
                for (int x = 0; x < w; x++) d[x] = 0xff000000u | r[x * bp + 2] << 16 | r[x * bp + 1] << 8 | r[x * bp];
            }
            free(r); if (o) { *ow = w; *oh = h; }
        }
    }
    fclose(f); return o;
}
/* the sky picture upscaled for big screens (user 2026-12-08: "upscale du ciel pour jouer sur TV 4K"): the 256x256 picture is
 * magnified ~12x on a 4K screen. A light 3x3 smoothing (the 8-bit picture's dither) then Catmull-Rom bicubic x f (u wraps,
 * v clamps). env S2SKYUP = factor (default 4, 1 = off). */
static uint32_t *sky_upscale(const uint32_t *src, int w, int h, int f)
{
    float *s = malloc(sizeof(float) * 3 * (size_t)(w * h)); uint32_t *o = malloc(sizeof(uint32_t) * (size_t)(w * f) * (size_t)(h * f));
    if (!s || !o) { free(s); free(o); return NULL; }
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int c = 0; c < 3; c++) {
        float a = 0, wt = 0;
        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
            int yy = y + dy < 0 ? 0 : y + dy >= h ? h - 1 : y + dy, xx = (x + dx + w) % w; float k = (dx ? 1.0f : 2.0f) * (dy ? 1.0f : 2.0f);
            a += k * (float)(src[yy * w + xx] >> (16 - 8 * c) & 255); wt += k; }
        float org = (float)(src[y * w + x] >> (16 - 8 * c) & 255);
        s[3 * (y * w + x) + c] = 0.5f * org + 0.5f * a / wt;
    }
    for (int Y = 0; Y < h * f; Y++) {
        float fy = (Y + 0.5f) / f - 0.5f; int y0 = (int)(fy + 1000) - 1000; float ty = fy - y0, wy[4];
        wy[0] = ((-0.5f * ty + 1.0f) * ty - 0.5f) * ty; wy[1] = (1.5f * ty - 2.5f) * ty * ty + 1.0f; wy[2] = ((-1.5f * ty + 2.0f) * ty + 0.5f) * ty; wy[3] = (0.5f * ty - 0.5f) * ty * ty;
        for (int X = 0; X < w * f; X++) {
            float fx = (X + 0.5f) / f - 0.5f; int x0 = (int)(fx + 1000) - 1000; float tx = fx - x0, wx[4];
            wx[0] = ((-0.5f * tx + 1.0f) * tx - 0.5f) * tx; wx[1] = (1.5f * tx - 2.5f) * tx * tx + 1.0f; wx[2] = ((-1.5f * tx + 2.0f) * tx + 0.5f) * tx; wx[3] = (0.5f * tx - 0.5f) * tx * tx;
            float acc[3] = { 0, 0, 0 };
            for (int j = 0; j < 4; j++) { int yy = y0 - 1 + j; yy = yy < 0 ? 0 : yy >= h ? h - 1 : yy;
                for (int i = 0; i < 4; i++) { int xx = ((x0 - 1 + i) % w + w) % w; const float *p = &s[3 * (yy * w + xx)]; float k = wx[i] * wy[j];
                    acc[0] += k * p[0]; acc[1] += k * p[1]; acc[2] += k * p[2]; } }
            uint32_t px = 0xff000000u;
            for (int c = 0; c < 3; c++) { int v = (int)(acc[c] + 0.5f); v = v < 0 ? 0 : v > 255 ? 255 : v; px |= (uint32_t)v << (16 - 8 * c); }
            o[Y * w * f + X] = px;
        }
    }
    free(s); return o;
}
int glide_sky_texture(void)
{
    static int handle = -1; static uint64_t key;
    if (!cur_tex_valid) return handle;
    int w, h; lod_wh(cur_tex.large_lod, cur_tex.aspect, &w, &h);
    int bpp = fmt_bpp(cur_tex.format); uint32_t off = cur_tex.addr & (sizeof tmu_mem - 1), n = (uint32_t)(w * h * bpp);
    if (off + n > sizeof tmu_mem) return handle;
    uint64_t k = 1469598103934665603ull ^ cur_tex.addr ^ ((uint64_t)cur_tex.format << 40) ^ ((uint64_t)w << 48);
    for (uint32_t i = 0; i < n; i++) k = (k ^ tmu_mem[off + i]) * 1099511628211ull;
    if (cur_tex.format == 5 || cur_tex.format == 14) k ^= palette_hash;
    if (handle >= 0 && k == key) return handle;
    uint32_t *buf = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h; i++) buf[i] = texel(tmu_mem + off + (uint32_t)i * bpp, cur_tex.format) | 0xff000000u;
    { double s[3] = { 0, 0, 0 }; int n = w * (h * 6 / 10); for (int i = 0; i < n; i++) { s[0] += buf[i] >> 16 & 255; s[1] += buf[i] >> 8 & 255; s[2] += buf[i] & 255; }
      if (n) for (int j = 0; j < 3; j++) glide_sky_rgb[j] = (float)(s[j] / n / 255.0); }
    if (handle >= 0) render->texture_destroy(handle);
    {   static int up = -1; if (up < 0) { const char *e = getenv("S2SKYUP"); up = e ? atoi(e) : 4; if (up < 1) up = 1; if (up > 8) up = 8; }
        uint32_t id = 2166136261u; for (int i = 0; i < w * h; i++) id = (id ^ buf[i]) * 16777619u;   /* = pk below */
        char fn[64]; _mkdir("sky_src"); snprintf(fn, sizeof fn, "sky_src/%08x.bmp", id); sky_bmp_save(fn, buf, w, h);
        int hw = 0, hh = 0; snprintf(fn, sizeof fn, "sky_hd/%08x.bmp", id);
        uint32_t *hd = getenv("S2SKYHD") && !atoi(getenv("S2SKYHD")) ? NULL : sky_bmp_load(fn, &hw, &hh);
        uint32_t *big = !hd && up > 1 ? sky_upscale(buf, w, h, up) : NULL;
        handle = hd ? render->texture_create(hw, hh, hd) : big ? render->texture_create(w * up, h * up, big) : render->texture_create(w, h, buf); key = k;
        if (hd) LOG("sky: HD picture %s (%dx%d) loaded", fn, hw, hh);
        else if (big) LOG("sky: picture upscaled x%d to %dx%d (S2SKYUP; no %s)", up, w * up, h * up, fn);
        free(hd); free(big); }
    { uint32_t pk = 2166136261u; for (int i = 0; i < w * h; i++) pk = (pk ^ buf[i]) * 16777619u;   /* picture id from the decoded texels only (the TMU address changes between loads) */
      /* SK4 sun: the brightest 16x16 cell (box blurred) above the tree line (top 70% of rows); a sun = clearly brighter than the sky around */
      double best = 0, sum = 0; int bx = 0, by = 0, nc = 0, B = 16;
      for (int y0 = 0; y0 + B <= h * 7 / 10; y0 += B / 2) for (int x0 = 0; x0 + B <= w; x0 += B / 2) { double s = 0;
          for (int y = y0; y < y0 + B; y++) for (int x = x0; x < x0 + B; x++) { uint32_t c = buf[y * w + x]; s += 0.299 * (c >> 16 & 255) + 0.587 * (c >> 8 & 255) + 0.114 * (c & 255); }
          s /= B * B * 255.0; sum += s; nc++; if (s > best) { best = s; bx = x0; by = y0; } }
      double mean = nc ? sum / nc : 1;
      glide_sky_sun[0] = (bx + B * 0.5f) / w; glide_sky_sun[1] = (by + B * 0.5f) / h; glide_sky_sun[2] = (best > 0.7 && best > mean * 1.3) ? (float)(best / mean) : 0;
      LOG("sky: brightest spot u %.3f v %.3f, %.2f x the mean %.2f -> %s", glide_sky_sun[0], glide_sky_sun[1], best / mean, mean, glide_sky_sun[2] > 0 ? "sun" : "no sun (overcast)");
      void sky_track_changed(uint32_t); sky_track_changed(pk); }   /* nrcam.c: per-track horizon and sun settings */
    free(buf);
    LOG("sky: dome texture copied (%dx%d fmt %d, TMU %08x), sky colour %.2f %.2f %.2f", w, h, cur_tex.format, cur_tex.addr, glide_sky_rgb[0], glide_sky_rgb[1], glide_sky_rgb[2]);
    return handle;
}
/* drop cached textures overlapping a TMU memory range that was rewritten */
static void tex_invalidate(uint32_t lo, uint32_t hi)
{
    for (int i = 0; i < TEXCACHE; i++) {
        TexCache *e = &tcache[i];
        if (e->used && e->lo < hi && lo < e->hi) { render->texture_destroy(e->handle); e->used = 0; }
    }
}

/* ------------------------------------------------------------- vertices */
typedef struct {
    float x, y, z, r, g, b, ooz, a, oow;
    struct { float sow, tow, oow; } tmu[3];
} GrVertex;

static float tex_su = 1.f / 256, tex_tv = 1.f / 256;   /* s,t -> [0,1] scale for current texture */

static void update_tex_scale(void)
{
    int asp = cur_tex.aspect;
    /* s,t span 0..256 on the long axis; the short axis spans 256/ratio */
    float ls = 256.f, ss = 256.f;
    if (asp < 3) ss = 256.f / (1 << (3 - asp));
    else if (asp > 3) ls = 256.f / (1 << (asp - 3));
    if (asp <= 3) { tex_su = 1.f / 256.f; tex_tv = 1.f / ss; }
    else { tex_su = 1.f / ls; tex_tv = 1.f / 256.f; }
}

/* sub-pixel vertices (see apply_subpix_patch in patches.c): the guest logs
 * each projected vertex as { packed int16 x:y, camera x, y, z*2+mode }; the
 * exact projection offset is kept per packed position for this frame */
extern uint32_t subpix_ok;
static int getenv_noclip;
int subpix_on = 1;
#define SPH 65536
static struct SpH { uint32_t key, gen; float dx, dy; int32_t cz, cy, mode; } *sph;
static double w3c_n[2], w3c_s[2], w3c_s2[2];
static double w3_n, w3_s, w3_s2, w3_min = 1e30, w3_max = -1e30, w3_a, w3_b, w3_c, w3_d;   /* oow * -(z-128) statistics */
static uint32_t sp_gen = 1, sp_read = SUBPIX_BUF + 16;
static unsigned sp_tot, sp_hit, sp_grid, sp_rej, sp_full, sp_clip, sp_clipok;
typedef struct { float ix, iy, dx, dy; } SpVert;
#define SPLIST_MAX (SUBPIX_SIZE / 16)
static SpVert *splist; static int nsplist;
/* vertices the game made by clipping a polygon at the screen edges: the
 * position it interpolated between two whole-pixel vertices, redone
 * between their sub-pixel positions (cached so every triangle agrees) */
typedef struct { float x, y, nx, ny; } ClipC;
static ClipC clipc[4096]; static int nclipc;
static float recent[24][2]; static int nrecent;
/* the game's screen centre measured from the projected-vertex log (screen y - y * 256 / d), per frame: the menus project
 * around another centre than the race (nrcam.c nr_view); mode 0 only (y * 256 / d) */
static double spc_sum[2]; static long spc_n[2];
double glide_centre_x = 319, glide_centre_y = 260; long glide_centre_n;
static void subpix_ingest(void)
{
    if (!sph) { sph = calloc(SPH, sizeof *sph); splist = malloc(SPLIST_MAX * sizeof *splist); if (!sph || !splist) { subpix_ok = 0; return; } }
    uint32_t end = *(uint32_t *)LIN(SUBPIX_BUF);
    if (end < sp_read || end > SUBPIX_BUF + SUBPIX_SIZE) { sp_read = end; return; }
    for (; sp_read + 16 <= end; sp_read += 16) {
        const int32_t *e = LIN(sp_read);
        uint32_t key = (uint32_t)e[0]; int32_t x = e[1], y = e[2], z = e[3] >> 1, mode = e[3] & 1;
        if (key == 0x10001000u) continue;
        int32_t d = z - 128; if (d > -128) continue;     /* the game skips these too */
        int32_t q = 0x800000 / d;
        int64_t X2 = (int64_t)x * q * 2; if (X2 != (int32_t)X2) continue;
        int32_t X = (int32_t)X2 + 0x13f0000;
        int32_t Y = (int32_t)((uint32_t)y * (uint32_t)q);
        Y = mode ? Y >> 16 : Y >> 15;
        if (!mode) { spc_sum[0] += (double)(int16_t)key - 256.0 * y / d; spc_sum[1] += (double)(int16_t)(key >> 16) - 256.0 * x / d; spc_n[0]++; } else spc_n[1]++;
        float dx = (float)(319.0 + 256.0 * x / d - (double)(X >> 16));
        float dy = (float)((mode ? 128.0 : 256.0) * y / d - (double)Y);
        if (!(dx > -4.f && dx < 4.f && dy > -4.f && dy < 4.f)) { sp_rej++; continue; }
        if (nsplist < SPLIST_MAX) { SpVert *sv = &splist[nsplist++]; sv->ix = (float)(int16_t)(key >> 16); sv->iy = (float)(int16_t)key; sv->dx = dx; sv->dy = dy; }
        uint32_t h = (key * 2654435761u) >> 16;
        for (int n = 0; n < 16; n++, h = (h + 1) & (SPH - 1)) {
            if (sph[h].gen != sp_gen) { sph[h].gen = sp_gen; sph[h].key = key; sph[h].dx = dx; sph[h].dy = dy; sph[h].cz = d; sph[h].cy = y; sph[h].mode = mode; break; }
            if (sph[h].key == key) break;           /* first projection of this position wins */
            if (n == 15) sp_full++;
        }
    }
}
/* Iterated-alpha fog: the game computes each vertex's fog amount from its
 * distance. With a longer view distance that curve is stretched here: the
 * alpha seen at distance w last frame is used for distance w * k, so the
 * fog ends where the new far plane is. Only for triangles whose alpha is
 * not also used for blending or alpha test. */
static unsigned fog_stats[4];
static float fog_cur[160], fog_prev[160]; static unsigned short fog_n[160];
static int fog_bin(float w) { float l = log2f(w > 1.0f ? w : 1.0f) * 8.0f; int i = (int)l; return i < 0 ? 0 : i > 159 ? 159 : i; }
static void fog_alpha_remap(RVertex *v, const GrVertex *a, const GrVertex *b, const GrVertex *c)
{
    extern float view_scale_now; extern int fog_follow_on;
    const GrVertex *g[3] = { a, b, c };
    for (int i = 0; i < 3; i++) if (g[i]->oow > 1e-9f && g[i]->oow != 1.0f) {
        int k = fog_bin(1.0f / g[i]->oow);
        if (g[i]->a > fog_cur[k]) fog_cur[k] = g[i]->a; fog_n[k]++;
    }
    if (!fog_follow_on || view_scale_now <= 1.01f || !(st.blend_src == 4 && st.blend_dst == 0) || st.alpha_test_func != 7) return;
    for (int i = 0; i < 3; i++) if (g[i]->oow > 1e-9f && g[i]->oow != 1.0f) {
        float w = 1.0f / g[i]->oow / view_scale_now;
        int k = fog_bin(w);
        /* nearest bin with data at or below k (fog grows with distance) */
        int j = k; while (j > 0 && fog_prev[j] < 0) j--;
        if (fog_prev[j] >= 0 && fog_prev[j] < v[i].a) v[i].a = fog_prev[j];
    }
}
/* NR3 (nrcam.c): the game's fog alpha at distance w, from the last frame's curve; -1 = no data */
float glide_fog_at(float w) { int j = fog_bin(w); while (j > 0 && fog_prev[j] < 0) j--; return fog_prev[j]; }
static void fog_frame(void)
{
    /* curve of the frame just drawn, made monotonic, kept for the next one */
    float m = -1;
    for (int i = 0; i < 160; i++) { float x = fog_n[i] ? fog_cur[i] : -1; if (x >= 0 && x < m) x = m; if (x >= 0) m = x; fog_prev[i] = x; fog_cur[i] = 0; fog_n[i] = 0; }
}
static void subpix_frame(void)
{
    fog_frame();
    if (perf.frames % 1000 == 0) { LOG("fog modes: off %u, iterated alpha %u, table %u, other %u", fog_stats[0], fog_stats[1], fog_stats[2], fog_stats[3]); memset(fog_stats, 0, sizeof fog_stats); }
    if (!subpix_ok) return;
    { static int i; if (!i) { i = 1; getenv_noclip = getenv("S2NOSUBCLIP") != 0; } }
    if (perf.frames % 1000 == 0 && w3_n > 0) { double m = w3_s / w3_n; LOG("w3d: %.0f samples, oow*-(z-128): mean %.6g sd %.3g min %.6g max %.6g; within 0.2%%: %.1f%%, 2%%: %.1f%%; oow*-z within 0.2%%: %.1f%%, 2%%: %.1f%%", w3_n, m, sqrt(w3_s2 / w3_n - m * m), w3_min, w3_max, 100 * w3_a / w3_n, 100 * w3_b / w3_n, 100 * w3_c / w3_n, 100 * w3_d / w3_n); for (int md = 0; md < 2; md++) if (w3c_n[md] > 0) { double cm = w3c_s[md] / w3c_n[md]; LOG("w3d: mode %d: %.0f samples, y centre %.4f sd %.3g", md, w3c_n[md], cm, sqrt(w3c_s2[md] / w3c_n[md] - cm * cm)); w3c_n[md] = w3c_s[md] = w3c_s2[md] = 0; } w3_a = w3_b = w3_c = w3_d = 0; w3_n = w3_s = w3_s2 = 0; w3_min = 1e30; w3_max = -1e30; }
    if (perf.frames % 5000 == 0) LOG("subpix: frame %u: %u vertices, %u on the pixel grid, %u corrected, %u rejected, %u dropped, clip %u/%u, %u logged", perf.frames, sp_tot, sp_grid, sp_hit, sp_rej, sp_full, sp_clipok, sp_clip, (sp_read - SUBPIX_BUF - 16) / 16);
    sp_tot = sp_grid = sp_hit = sp_rej = sp_full = sp_clip = sp_clipok = 0;
    if (getenv("S2SUBALT")) subpix_on ^= 1;
    *(uint32_t *)LIN(SUBPIX_BUF) = SUBPIX_BUF + 16; sp_read = SUBPIX_BUF + 16; nsplist = 0; nclipc = 0;
    if (spc_n[0] >= 30 && spc_n[1] == 0) { glide_centre_y = spc_sum[0] / spc_n[0]; glide_centre_x = spc_sum[1] / spc_n[0]; glide_centre_n = spc_n[0]; } else glide_centre_n = 0;
    spc_sum[0] = spc_sum[1] = 0; spc_n[0] = spc_n[1] = 0;
    if (++sp_gen == 0) sp_gen = 1;
}
static int subpix_lookup(float x, float y, float *dx, float *dy)
{
    float fy = y / 1.2f; int ix = (int)floorf(x + 0.5f), iy = (int)floorf(fy + 0.5f);
    if (fabsf(x - ix) > 1e-3f || fabsf(y - iy * 1.2f) > 2e-3f) return 0;
    uint32_t key = (uint32_t)ix << 16 | (uint16_t)iy, h = (key * 2654435761u) >> 16;
    for (int n = 0; n < 16; n++, h = (h + 1) & (SPH - 1)) {
        if (!sph || sph[h].gen != sp_gen) return 0;
        if (sph[h].key == key) { *dx = sph[h].dx; *dy = sph[h].dy; return 1; }
    }
    return 0;
}
static void subpix_clip(float *x, float *y, const float *ox, const float *oy)
{
    for (int i = 0; i < nclipc; i++) if (clipc[i].x == *x && clipc[i].y == *y) { *x = clipc[i].nx; *y = clipc[i].ny; return; }
    sp_clip++;
    float cx = *x, cy = *y / 1.2f, best = 0.6f, nx = *x, ny = *y;
    /* candidates for the on-screen end of the clipped edge: this triangle's
     * other vertices first, then those of the last few triangles */
    float cand[2 + 24][2]; int nc = 0;
    for (int k = 0; k < 2; k++) { cand[nc][0] = ox[k]; cand[nc][1] = oy[k]; nc++; }
    for (int k = 0; k < 24; k++) { cand[nc][0] = recent[k][0]; cand[nc][1] = recent[k][1]; nc++; }
    for (int k = 0; k < nc; k++) {
        float pdx, pdy; if (!subpix_lookup(cand[k][0], cand[k][1], &pdx, &pdy)) continue;
        if (k >= 2 && fabsf(cand[k][0] - cx) + fabsf(cand[k][1] / 1.2f - cy) > 200.f) continue;
        float px = cand[k][0], py = cand[k][1] / 1.2f, pcx = px + pdx, pcy = py + pdy;
        for (int j = 0; j < nsplist; j++) {
            const SpVert *q = &splist[j]; float qx = q->ix, qy = q->iy;
            /* vertical edge x = cx */
            if ((px - cx) * (qx - cx) < 0) {
                float t = (cx - px) / (qx - px), yy = py + t * (qy - py), e = fabsf(yy - cy);
                if (e < best) { float qcx = qx + q->dx, qcy = qy + q->dy;
                    if ((pcx - cx) * (qcx - cx) < 0) { float tc = (cx - pcx) / (qcx - pcx); best = e; nx = cx; ny = (pcy + tc * (qcy - pcy)) * 1.2f; } }
            }
            /* horizontal edge y = cy */
            if ((py - cy) * (qy - cy) < 0) {
                float t = (cy - py) / (qy - py), xx = px + t * (qx - px), e = fabsf(xx - cx);
                if (e < best) { float qcx = qx + q->dx, qcy = qy + q->dy;
                    if ((pcy - cy) * (qcy - cy) < 0) { float tc = (cy - pcy) / (qcy - pcy); best = e; nx = pcx + tc * (qcx - pcx); ny = cy * 1.2f; } }
            }
        }
    }
    if (best < 0.6f) sp_clipok++;
    if (nclipc < 4096) { clipc[nclipc].x = *x; clipc[nclipc].y = *y; clipc[nclipc].nx = nx; clipc[nclipc].ny = ny; nclipc++; }
    *x = nx; *y = ny;
}
static void subpix_fix(float *x, float *y, float oow)
{
    if (!subpix_ok || !subpix_on || oow == 1.0f) return;
    sp_tot++;
    float fx = *x, fy = *y / 1.2f;
    int ix = (int)floorf(fx + 0.5f), iy = (int)floorf(fy + 0.5f);
    if (fabsf(fx - ix) > 1e-3f || fabsf(*y - iy * 1.2f) > 2e-3f) return;
    sp_grid++;
    subpix_ingest();
    uint32_t key = (uint32_t)ix << 16 | (uint16_t)iy, h = (key * 2654435761u) >> 16;
    for (int n = 0; n < 16; n++, h = (h + 1) & (SPH - 1)) {
        if (!sph || sph[h].gen != sp_gen) return;
        if (sph[h].key == key) { sp_hit++; { double r = oow * -(double)sph[h].cz; { double r2 = oow * -(double)(sph[h].cz + 128); w3_a += r > 0.998 && r < 1.002; w3_b += r > 0.98 && r < 1.02; w3_c += r2 > 0.998 && r2 < 1.002; w3_d += r2 > 0.98 && r2 < 1.02; } if (r > 0.998 && r < 1.002) { int md = sph[h].mode; double cc = (*y + sph[h].dy * 1.2f) / 1.2 - (md ? 128.0 : 256.0) * sph[h].cy / sph[h].cz; w3c_n[md]++; w3c_s[md] += cc; w3c_s2[md] += cc * cc; } w3_n++; w3_s += r; w3_s2 += r * r; if (r < w3_min) w3_min = r; if (r > w3_max) w3_max = r; } *x += sph[h].dx; *y += sph[h].dy * 1.2f; return; }
    }
}

static void conv_vertex(const GrVertex *g, RVertex *v)
{
    float x = g->x, y = g->y;
    /* remove the classic "snap" bias ((float)(3<<18)) some games add */
    if (x > 100000.f) x -= 786432.f;
    if (y > 100000.f) y -= 786432.f;
    subpix_fix(&x, &y, g->oow);
    v->x = x; v->y = y;
    v->ooz = g->ooz; v->oow = g->oow;
    v->r = g->r; v->g = g->g; v->b = g->b; v->a = g->a;
    v->sow = g->tmu[0].sow * tex_su; v->tow = g->tmu[0].tow * tex_tv;
}

static void prepare_state(void)
{
    st.tex = -1;
    if (cur_tex_valid) { st.tex = texture_for(&cur_tex); st.tex_fmt = cur_tex.format; }
}

/* a picture of the port drawn among the game's 2D sprites (phys_c.c: the Screamer 1 track cards of the Arcade
 * track list): texture tex (render->texture_create, ARGB) over the game rectangle x0, y0, w, h (640 x 480), colour
 * scaled by bright, blended by its alpha, no depth */
void glide_card_quad(int tex, float x0, float y0, float w, float h, float bright)
{
    if (tex < 0) return;
    RState s = st;
    s.tex = tex; s.tex_fmt = 10;
    s.cc_func = 3; s.cc_fac = 1; s.cc_loc = 0; s.cc_oth = 1; s.cc_inv = 0;     /* texture x iterated */
    s.ac_func = 3; s.ac_fac = 2; s.ac_loc = 0; s.ac_oth = 1; s.ac_inv = 0;
    s.tc_rgb_func = 1; s.tc_rgb_fac = 0; s.tc_a_func = 1; s.tc_a_fac = 0; s.tc_rgb_inv = 0; s.tc_a_inv = 0;
    s.blend_src = 1; s.blend_dst = 5; s.blend_asrc = 0; s.blend_adst = 0;
    s.depth_mode = 0; s.depth_func = 7; s.depth_mask = 0; s.color_mask = 1; s.alpha_test_func = 7;
    s.chroma_on = 0; s.fog_mode = 0; s.cull = 0; s.clamp_s = s.clamp_t = 1; s.filter_min = s.filter_mag = 1; s.mipmap = 0; s.depth_bias = 0;
    float c = bright * 255.0f; if (c > 255) c = 255;
    RVertex v[6]; float X[4] = { x0, x0 + w, x0 + w, x0 }, Y[4] = { y0, y0, y0 + h, y0 + h }, U[4] = { 0, 1, 1, 0 }, V[4] = { 0, 0, 1, 1 };
    static const int ix[6] = { 0, 1, 2, 0, 2, 3 };
    for (int i = 0; i < 6; i++) { int k = ix[i]; v[i].x = X[k]; v[i].y = Y[k]; v[i].ooz = 0; v[i].oow = 1; v[i].r = v[i].g = v[i].b = c; v[i].a = 255; v[i].sow = U[k]; v[i].tow = V[k]; }
    render->triangles(&s, v, 6);
}
/* a small 3D model among the game's 2D sprites (phys_c.c: the Screamer 1 track previews of the Time Attack list,
 * tools/s1/s1_preview.py): ntri triangles of 9 floats (unit box, y up) + rgb, turned by yaw around the vertical,
 * tilted by pitch, centred at cx, cy (640 x 480) with scale px per unit; painter's order (no depth buffer). */
typedef struct { float z; int i; } MeshOrd;
static float mesh_sin(float a) { double r = a; __asm__ volatile("fldl %1\n\tfsin\n\tfstpl %0" : "=m"(r) : "m"(r)); return (float)r; }
void glide_mesh(const float *xyz, const uint8_t *rgb, int ntri, float cx, float cy, float scale, float yaw, float pitch, float bright)
{
    static MeshOrd *ord; static RVertex *vb; static int cap;
    if (ntri <= 0) return;
    if (ntri > cap) { free(ord); free(vb); cap = ntri; ord = malloc(sizeof *ord * (size_t)cap); vb = malloc(sizeof *vb * 3 * (size_t)cap); if (!ord || !vb) { cap = 0; return; } }
    float cyw = mesh_sin(yaw + 1.5707963f), syw = mesh_sin(yaw), cp = mesh_sin(pitch + 1.5707963f), sp = mesh_sin(pitch);
    float zmin = 1e30f, zmax = -1e30f;
    for (int t = 0; t < ntri; t++) {
        float zs = 0;
        for (int k = 0; k < 3; k++) {
            const float *p = xyz + 9 * t + 3 * k;
            float x = p[0] * cyw - p[2] * syw, y = p[1], z = p[0] * syw + p[2] * cyw;
            float y2 = y * cp - z * sp, z2 = y * sp + z * cp + 3.2f, f = scale * 3.2f / (z2 > 0.1f ? z2 : 0.1f);
            RVertex *v = &vb[3 * t + k];
            v->x = cx + x * f; v->y = cy - y2 * f; v->ooz = 0; v->oow = 1;
            float c = bright; v->r = rgb[4 * t] * c; v->g = rgb[4 * t + 1] * c; v->b = rgb[4 * t + 2] * c; v->a = 255; v->sow = v->tow = 0;
            if (v->r > 255) v->r = 255; if (v->g > 255) v->g = 255; if (v->b > 255) v->b = 255;
            zs += z2;
        }
        ord[t].z = zs; ord[t].i = t; if (zs < zmin) zmin = zs; if (zs > zmax) zmax = zs;
    }
    /* back to front: counting sort on 4096 depth steps (far first) */
    static int cnt[4097], *sorted_i; static int scap;
    if (ntri > scap) { free(sorted_i); scap = ntri; sorted_i = malloc(sizeof *sorted_i * (size_t)scap); if (!sorted_i) { scap = 0; return; } }
    memset(cnt, 0, sizeof cnt);
    float qs = zmax > zmin ? 4095.0f / (zmax - zmin) : 0;
    for (int t = 0; t < ntri; t++) { int q = 4095 - (int)((ord[t].z - zmin) * qs); ord[t].z = (float)q; cnt[q + 1]++; }
    for (int q = 0; q < 4096; q++) cnt[q + 1] += cnt[q];
    for (int t = 0; t < ntri; t++) sorted_i[cnt[(int)ord[t].z]++] = t;
    for (int t = 0; t < ntri; t++) ord[t].i = sorted_i[t];
    RState s = st;
    s.tex = -1;
    s.cc_func = 1; s.cc_fac = 0; s.cc_loc = 0; s.cc_oth = 0; s.cc_inv = 0;     /* iterated colour */
    s.ac_func = 1; s.ac_fac = 0; s.ac_loc = 0; s.ac_oth = 0; s.ac_inv = 0;
    s.blend_src = 1; s.blend_dst = 5; s.blend_asrc = 0; s.blend_adst = 0;   /* alpha 255: opaque, but kept out of the ray-traced scene like the cards */
    s.depth_mode = 0; s.depth_func = 7; s.depth_mask = 0; s.color_mask = 1; s.alpha_test_func = 7;
    s.chroma_on = 0; s.fog_mode = 0; s.cull = 0; s.depth_bias = 0;
    static RVertex *out; static int ocap;
    if (ntri > ocap) { free(out); ocap = ntri; out = malloc(sizeof *out * 3 * (size_t)ocap); if (!out) { ocap = 0; return; } }
    for (int i = 0; i < ntri; i++) memcpy(out + 3 * i, vb + 3 * ord[i].i, 3 * sizeof *out);
    for (int i = 0; i < ntri; i += 4096) render->triangles(&s, out + 3 * i, 3 * (ntri - i < 4096 ? ntri - i : 4096));
}
/* a 24 / 32-bit BMP as a texture (cached by the caller); -1 when missing */
int glide_card_tex(const char *fn)
{
    int w, h; uint32_t *px = sky_bmp_load(fn, &w, &h);
    if (!px) { LOG("card picture %s not found", fn); return -1; }
    {   /* 32-bit BMP: keep its alpha (the card's rounded top) */
        FILE *f = fopen(fn, "rb"); uint8_t hd[54];
        if (f && fread(hd, 1, 54, f) == 54 && hd[28] == 32) { uint32_t off; int32_t hh; memcpy(&off, hd + 10, 4); memcpy(&hh, hd + 22, 4);
            fseek(f, (long)off, SEEK_SET); uint8_t *row = malloc((size_t)w * 4);
            for (int y = 0; y < h && row; y++) { if (fread(row, 1, (size_t)w * 4, f) != (size_t)w * 4) break;
                uint32_t *d = px + (size_t)(hh > 0 ? h - 1 - y : y) * w; for (int x = 0; x < w; x++) d[x] = (d[x] & 0xffffffu) | (uint32_t)row[4 * x + 3] << 24; }
            free(row); }
        if (f) fclose(f); }
    int t = render->texture_create(w, h, px); free(px);
    LOG("card picture %s: %dx%d -> texture %d", fn, w, h, t);
    return t;
}
/* debug (S2YDBG): keep this frame's triangles, dump them when the frame shows
 * the flat fill colour at (100,400) */
typedef struct { float x[3], y[3], w[3]; int tex; uint8_t cc, ccl, cco; uint32_t cconst; } TriRec;
static FILE *dump_open;
static TriRec *trirec; static int ntrirec, ydbg = -1, ydumped;
static void draw_tri(const GrVertex *a, const GrVertex *b, const GrVertex *c)
{
    if (ydbg < 0) ydbg = getenv("S2YDBG") != 0;
    if (ydbg) {
        if (!trirec) trirec = malloc(sizeof(TriRec) * 65536);
        if (ntrirec < 65536) { TriRec *r = &trirec[ntrirec++]; const GrVertex *g[3] = { a, b, c };
            for (int i = 0; i < 3; i++) { r->x[i] = g[i]->x; r->y[i] = g[i]->y; r->w[i] = g[i]->oow; }
            r->tex = cur_tex_valid ? (int)cur_tex.addr : -1; r->cc = st.cc_func; r->ccl = st.cc_loc; r->cco = st.cc_oth; r->cconst = st.constant_rgba; }
    }
    { static int dumpf = -2; static FILE *df; if (dumpf == -2) { const char *e = getenv("S2TRIDUMP"); dumpf = e ? atoi(e) : -1; }
      if (dumpf >= 0 && perf.frames + 1 == dumpf) { if (!df) df = fopen("tridump.txt", "w");
        const GrVertex *g[3] = { a, b, c };
        fprintf(df, "F%d T %d %d %d %d %d %d %d %x %d %d", st.fog_mode, (int)perf.tris, st.blend_src, st.blend_dst, st.depth_mode, st.depth_func, st.depth_mask, st.cull, cur_tex_valid ? (int)cur_tex.addr : -1, st.chroma_on, st.alpha_test_func);
        for (int i = 0; i < 3; i++) fprintf(df, " %.4f %.4f %.6g", g[i]->x, g[i]->y, g[i]->oow);
        dump_open = df; } }
    RVertex v[3];
    conv_vertex(a, &v[0]); conv_vertex(b, &v[1]); conv_vertex(c, &v[2]);
    fog_stats[st.fog_mode & 3]++;
    if ((st.fog_mode & 3) == 1) fog_alpha_remap(v, a, b, c);
    int nr3k = 0;   /* NR3 (nrcam.c): 1 = world triangle, the native world replaces it; 2 = keep, depth test against the native world only */
    { extern int nr3_on; int nr3_tri(const RState *, const RVertex *); if (nr3_on) { nr3k = nr3_tri(&st, v); if (nr3k == 1) return; } }
    if (subpix_ok && subpix_on && !getenv_noclip) {
        const GrVertex *g[3] = { a, b, c };
        for (int i = 0; i < 3; i++) if (g[i]->oow != 1.0f && v[i].x == g[i]->x && v[i].y == g[i]->y && g[i]->x < 100000.f && g[i]->y < 100000.f) {
            float dx, dy; if (subpix_lookup(g[i]->x, g[i]->y, &dx, &dy)) continue;
            float ox[2] = { g[(i + 1) % 3]->x, g[(i + 2) % 3]->x }, oy[2] = { g[(i + 1) % 3]->y, g[(i + 2) % 3]->y };
            subpix_clip(&v[i].x, &v[i].y, ox, oy);
        }
        for (int i = 0; i < 3; i++) if (g[i]->oow != 1.0f) { recent[nrecent][0] = g[i]->x; recent[nrecent][1] = g[i]->y; nrecent = (nrecent + 1) % 24; }
    }
    if (dump_open) { for (int i = 0; i < 3; i++) fprintf(dump_open, " %.4f %.4f", v[i].x, v[i].y); fprintf(dump_open, "\n"); fflush(dump_open); dump_open = 0; }
    if (st.cull) {
        float area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
        if (st.cull == 1 && area < 0) return;   /* GR_CULL_NEGATIVE */
        if (st.cull == 2 && area > 0) return;   /* GR_CULL_POSITIVE */
    }
    prepare_state();
    if (st.chroma_on && cur_tex_valid) {
        static uint32_t seen[32][2]; static int n;
        int k; for (k = 0; k < n; k++) if (seen[k][0] == st.chroma_rgb && seen[k][1] == cur_tex.addr) break;
        if (k == n && n < 32) {
            seen[n][0] = st.chroma_rgb; seen[n][1] = cur_tex.addr; n++;
            int w, h; lod_wh(cur_tex.large_lod, cur_tex.aspect, &w, &h);
            int bpp = fmt_bpp(cur_tex.format), exact = 0, near = 0; uint32_t c0 = 0;
            const uint8_t *src = tmu_mem + (cur_tex.addr & (sizeof tmu_mem - 1));
            for (int i = 0; i < w * h && (cur_tex.addr & (sizeof tmu_mem - 1)) + (i + 1) * bpp <= sizeof tmu_mem; i++) {
                uint32_t t = texel(src + i * bpp, cur_tex.format) & 0xffffff; if (!i) c0 = t;
                int dr = (int)(t >> 16) - (int)(st.chroma_rgb >> 16 & 255), dg = (int)(t >> 8 & 255) - (int)(st.chroma_rgb >> 8 & 255), db = (int)(t & 255) - (int)(st.chroma_rgb & 255);
                if (t == st.chroma_rgb) exact++; else if (abs(dr) < 12 && abs(dg) < 12 && abs(db) < 12) near++;
            }
            LOG("glide: chroma draw key %06x tex %x fmt %d %dx%d exact %d near %d first %06x cc %d,%d,%d,%d", st.chroma_rgb, cur_tex.addr, cur_tex.format, w, h, exact, near, c0,
                st.cc_func, st.cc_fac, st.cc_loc, st.cc_oth);
        }
    }
    { static unsigned cnt[4][2]; static int lg; if (cur_tex_valid) cnt[(st.clamp_s ? 1 : 0) | (st.clamp_t ? 2 : 0)][st.filter_mag == 1]++;
      if (perf.frames == 700 && !lg) { lg = 1; LOG("clampstats: none %u/%u s %u/%u t %u/%u st %u/%u (point/bilinear)", cnt[0][0], cnt[0][1], cnt[1][0], cnt[1][1], cnt[2][0], cnt[2][1], cnt[3][0], cnt[3][1]); } }
    perf.tris++;
    if (nr3k == 2 || nr3k == 3) { extern int nr3_bias, nc3_glass_bias; RState z = st; z.depth_mode = 2; z.depth_func = 3; z.depth_mask = 0; z.depth_bias = (int16_t)(nr3k == 3 ? nc3_glass_bias : nr3_bias); render->triangles(&z, v, 3); }   /* cars keep the game's own order; 3 = glass of a native car (NC3) */
    else render->triangles(&st, v, 3);
}

/* ================================================================ API */
static uint32_t gNop(const uint32_t *a) { (void)a; return 0; }
static uint32_t gTrue(const uint32_t *a) { (void)a; return 1; }

static uint32_t gGlideInit(const uint32_t *a) { (void)a; LOG("grGlideInit"); return 0; }
static uint32_t gGlideGetVersion(const uint32_t *a) { strcpy((char *)P(0), "2.43"); return 0; }
static uint32_t gSstQueryHardware(const uint32_t *a)
{
    uint32_t *hw = (uint32_t *)P(0);
    memset(hw, 0, 4 + 4 * 0x40);
    hw[0] = 1;            /* num_sst */
    hw[1] = 0;            /* GR_SSTTYPE_VOODOO */
    hw[2] = 4;            /* fbRam MB */
    hw[3] = 2;            /* fbiRev */
    hw[4] = 1;            /* nTexelfx */
    hw[5] = 0;            /* sliDetect */
    hw[6] = 1; hw[7] = 2; /* tmu0: rev, ram MB */
    return 1;
}
static uint32_t gSstQueryBoards(const uint32_t *a) { uint32_t *hw = (uint32_t *)P(0); hw[0] = 1; return 1; }
static uint32_t gSstWinOpen(const uint32_t *a)
{
    static const int res_w[] = { 320, 320, 400, 512, 640, 640, 640, 640, 800, 960, 856, 512, 1024, 1280, 1600, 400 };
    static const int res_h[] = { 200, 240, 256, 384, 200, 350, 400, 480, 600, 720, 480, 256, 768, 1024, 1200, 300 };
    uint32_t res = a[1];
    if (res < 16) { win_w = res_w[res]; win_h = res_h[res]; }
    color_format = a[3];
    lfb_origin_lower = a[4] == 1;
    LOG("grSstWinOpen res=%u (%dx%d) refresh=%u colorfmt=%u origin=%u buffers=%u/%u", res, win_w, win_h, a[2], a[3], a[4], a[5], a[6]);
#ifndef _WIN32
    if (getenv("S2GL")) render = &render_gl;
#else
    if (host_renderer == 1) render = &render_d3d12;
#endif
    if (render->init(win_w, win_h)) { LOG("renderer init failed"); host_exit(98); }
    st.clip_x0 = 0; st.clip_y0 = 0; st.clip_x1 = win_w; st.clip_y1 = win_h;
    st.color_mask = 1; st.depth_mask = 1; st.alpha_ref = 0; st.alpha_test_func = 7;
    st.blend_src = 4; st.blend_dst = 0; st.tex = -1;
    st.cc_func = 1; st.ac_func = 1;
    return 1;
}
static uint32_t gSstWinClose(const uint32_t *a) { (void)a; return 0; }
static uint32_t gSstScreenWidth(const uint32_t *a) { (void)a; return win_w; }
static uint32_t gSstScreenHeight(const uint32_t *a) { (void)a; return win_h; }
static uint32_t gSstStatus(const uint32_t *a) { (void)a; return 0x0ffff03f; }
static uint32_t gSstVideoLine(const uint32_t *a) { (void)a; static uint32_t l; l = (l + 7) % 525; return l; }
static uint32_t gSstVRetraceOn(const uint32_t *a) { (void)a; static int t; t ^= 1; return t; }
static uint32_t gBufferNumPending(const uint32_t *a) { (void)a; return 0; }

static uint32_t gBufferClear(const uint32_t *a)
{
    prepare_state();
    if (ydbg > 0) { static uint32_t lastc = 1; if (a[0] != lastc) { lastc = a[0]; LOG("ydbg: clear colour %08x", a[0]); } }
    { static int cl = -1; static long n; static uint32_t t0; if (cl < 0) cl = getenv("S2CLEARLOG") != 0;   /* debug: the game's clears */
      if (cl) { extern uint32_t host_ticks_ms(void); uint32_t t = host_ticks_ms(); n++; if (t - t0 > 2000) { LOG("clear probe: %ld clears in %u ms, colour %08x depth %04x colour mask %d depth mask %d", n, t - t0, a[0], a[2], st.color_mask, st.depth_mask); n = 0; t0 = t; } } }
    render->clear(to_argb(a[0]), (uint16_t)a[2], st.color_mask, st.depth_mask, &st);
    return 0;
}
volatile uint32_t rc_real_swaps;   /* swaps of the game's own frames (not fluid display frames): rc_runtime.c */
static uint32_t gBufferSwap(const uint32_t *a)
{
    { extern int rc_chk; if (rc_chk != 2) rc_real_swaps++; }
    { static uint32_t seen[8]; static int n; uint32_t ra = a[-1]; extern int rc_chk; extern uint32_t rc_delta; uint32_t rc_delta_g = rc_delta; int k; for (k = 0; k < n; k++) if (seen[k] == ra) break;
      if (k == n && n < 8) { seen[n++] = ra; LOG("glide: swap from %08x (LE %08x)%s", ra, ra - rc_delta_g, rc_chk == 2 ? " in a fluid display frame" : ""); } }
    { void world_dump_frame(void); world_dump_frame(); }   /* worlddump.c, env S2DUMPWORLD / remote "world" */
    { void nr_cam_frame(void); nr_cam_frame(); }           /* nrcam.c, remote "nr2" (NR2 camera probe) */
    if (getenv("S2SWAPBT") && (perf.frames == 800 || perf.frames == 801)) {
        char bt[512]; int n = 0;
        for (int i = -1; i < 120 && n < 480; i++) { uint32_t v = a[i]; if (v > 0x400000 && v < 0x500000) n += snprintf(bt + n, sizeof bt - n, " %x", v - 0x3f0000); }
        LOG("swap bt:%s", bt);
    }
    if (ydbg > 0 && !ydumped) {
        static uint16_t *fb; if (!fb) fb = malloc(1024 * 1024 * 2);
        render->lfb_read(1, fb, 1024);
        uint16_t px = fb[400 * 1024 + 100];
        if (px == 0xE608) {
            ydumped = 1;
            LOG("ydbg: frame %u has fill colour at (100,400); %d triangles", perf.frames, ntrirec);
            for (int i = 0; i < ntrirec; i++) { TriRec *r = &trirec[i];
                LOG("tri %d: (%.1f,%.1f w%.4f) (%.1f,%.1f w%.4f) (%.1f,%.1f w%.4f) tex %x cc %d/%d/%d const %08x", i,
                    r->x[0], r->y[0], r->w[0], r->x[1], r->y[1], r->w[1], r->x[2], r->y[2], r->w[2], r->tex, r->cc, r->ccl, r->cco, r->cconst); }
        }
    }
    ntrirec = 0;
    { extern void cardbg_log(const char *); if (getenv("S2ORIG")) cardbg_log("G"); }
    /* test switch S2FPSCAP=N: at most N frames per second (waits before the swap), to compare the
     * game logic with a 1996-like frame rate. Timer ticks keep arriving and are delivered after the wait. */
    { static double cap = -1; static uint64_t next;   /* fractional fps allowed (e.g. 24.996); deadline in microseconds */
      if (cap < 0) { cap = getenv("S2FPSCAP") ? atof(getenv("S2FPSCAP")) : 0; if (cap > 0) LOG("test: S2FPSCAP=%.4f", cap); }
      if (cap > 0) { uint64_t now = host_time_us(), per = (uint64_t)(1e6 / cap + 0.5);
        if (next > now && next - now < 1000000) { while (next - now > 2000) { host_sleep_ms(1); now = host_time_us(); } while (now < next) now = host_time_us(); next += per; }
        else next = now + per; } }
    perf.frames++; subpix_frame(); render->swap(a[0]); return 0;
}
static uint32_t gRenderBuffer(const uint32_t *a) { (void)a; return 0; }

static uint32_t gColorCombine(const uint32_t *a) { st.cc_func = a[0]; st.cc_fac = a[1]; st.cc_loc = a[2]; st.cc_oth = a[3]; st.cc_inv = a[4]; return 0; }
static uint32_t gAlphaCombine(const uint32_t *a) { st.ac_func = a[0]; st.ac_fac = a[1]; st.ac_loc = a[2]; st.ac_oth = a[3]; st.ac_inv = a[4]; return 0; }
static uint32_t gTexCombine(const uint32_t *a)
{
    if (a[0] != 0) return 0;
    st.tc_rgb_func = a[1]; st.tc_rgb_fac = a[2]; st.tc_a_func = a[3]; st.tc_a_fac = a[4]; st.tc_rgb_inv = a[5]; st.tc_a_inv = a[6];
    return 0;
}
static uint32_t gTexCombineFunction(const uint32_t *a)
{
    /* GrTextureCombineFnc_t -> explicit combine (Glide 2 compatibility helper) */
    switch (a[1]) {
    case 0: st.tc_rgb_func = 0; st.tc_a_func = 0; break;          /* ZERO */
    case 1: default: st.tc_rgb_func = 1; st.tc_a_func = 1; st.tc_rgb_fac = 0; st.tc_a_fac = 0; break;  /* DECAL */
    }
    st.tc_rgb_inv = st.tc_a_inv = 0;
    return 0;
}
static uint32_t gColorCombineFunction(const uint32_t *a)
{
    /* guColorCombineFunction presets */
    switch (a[0]) {
    case 0: st.cc_func = 0; break;                                                   /* ZERO */
    case 1: st.cc_func = 3; st.cc_fac = 8; st.cc_oth = 0; break;                    /* CCRGB: iterated */
    case 2: st.cc_func = 1; st.cc_loc = 0; break;                                   /* ITRGB */
    case 4: st.cc_func = 3; st.cc_fac = 8; st.cc_oth = 1; break;                    /* DECAL_TEXTURE */
    case 5: case 6: st.cc_func = 3; st.cc_fac = 1; st.cc_loc = 0; st.cc_oth = 1; break; /* TEXTURE_TIMES_ITRGB */
    default: st.cc_func = 3; st.cc_fac = 1; st.cc_loc = 0; st.cc_oth = 1; break;
    }
    st.cc_inv = 0;
    return 0;
}
static uint32_t gAlphaSource(const uint32_t *a)
{
    switch (a[0]) {
    case 0: st.ac_func = 1; st.ac_loc = 1; break;                    /* CC_ALPHA (constant) */
    case 1: st.ac_func = 1; st.ac_loc = 0; break;                    /* ITERATED */
    case 2: st.ac_func = 3; st.ac_fac = 8; st.ac_oth = 1; break;    /* TEXTURE */
    case 3: st.ac_func = 3; st.ac_fac = 1; st.ac_loc = 0; st.ac_oth = 1; break; /* TEXTURE * ITERATED */
    }
    return 0;
}
static uint32_t gAlphaBlendFunction(const uint32_t *a) { st.blend_src = a[0]; st.blend_dst = a[1]; st.blend_asrc = a[2]; st.blend_adst = a[3]; return 0; }
static uint32_t gAlphaTestFunction(const uint32_t *a) { st.alpha_test_func = a[0]; return 0; }
static uint32_t gAlphaTestReferenceValue(const uint32_t *a) { st.alpha_ref = a[0]; return 0; }
static uint32_t gConstantColorValue(const uint32_t *a) { st.constant_rgba = to_argb(a[0]); return 0; }
static uint32_t gConstantColorValue4(const uint32_t *a)
{
    uint32_t A = F(0), R = F(1), G = F(2), B = F(3);
    st.constant_rgba = A << 24 | R << 16 | G << 8 | B; return 0;
}
static uint32_t gChromakeyMode(const uint32_t *a) { st.chroma_on = a[0]; return 0; }
static uint32_t gChromakeyValue(const uint32_t *a) { st.chroma_rgb = to_argb(a[0]) & 0xffffff;
    { static uint32_t seen[8]; static int n; int k; for (k = 0; k < n; k++) if (seen[k] == a[0]) break; if (k == n && n < 8) { seen[n++] = a[0]; LOG("glide: chroma value %08x -> %06x", a[0], st.chroma_rgb); } }
    return 0; }
static uint32_t gClipWindow(const uint32_t *a) { st.clip_x0 = a[0]; st.clip_y0 = a[1]; st.clip_x1 = a[2]; st.clip_y1 = a[3]; return 0; }
static uint32_t gColorMask(const uint32_t *a) { st.color_mask = a[0]; st.alpha_mask = a[1]; return 0; }
static uint32_t gCullMode(const uint32_t *a) { st.cull = a[0]; return 0; }
static uint32_t gDepthBiasLevel(const uint32_t *a) { st.depth_bias = (int16_t)a[0]; return 0; }
static uint32_t gDepthBufferFunction(const uint32_t *a) { st.depth_func = a[0]; return 0; }
static uint32_t gDepthBufferMode(const uint32_t *a) { st.depth_mode = a[0]; return 0; }
static uint32_t gDepthMask(const uint32_t *a) { st.depth_mask = a[0]; return 0; }
static uint32_t gFogMode(const uint32_t *a) { st.fog_mode = a[0]; return 0; }
static uint32_t gFogColorValue(const uint32_t *a) { st.fog_rgb = to_argb(a[0]) & 0xffffff; return 0; }
static uint32_t gFogTable(const uint32_t *a) { memcpy(fog_table, P(0), 64); render->fog_table(fog_table); return 0; }
static uint32_t gDisableAllEffects(const uint32_t *a)
{
    (void)a; st.blend_src = 4; st.blend_dst = 0; st.alpha_test_func = 7; st.chroma_on = 0; st.depth_mode = 0; st.fog_mode = 0; return 0;
}

/* fog table helpers (computed exactly like the Glide utility library) */
static float fog_w(int i) { return powf(2.0f, 3.0f + (float)(i >> 2)) / (8 - (i & 3)); }
static uint32_t gFogTableIndexToW(const uint32_t *a) { float w = fog_w(a[0]); uint32_t r; memcpy(&r, &w, 4); return r; }
static uint32_t gFogGenerateExp(const uint32_t *a)
{
    uint8_t *t = P(0); float d = F(1), scale = 1.f - expf(-d * fog_w(63));
    for (int i = 0; i < 64; i++) { float f = (1.f - expf(-d * fog_w(i))) / scale; t[i] = (uint8_t)(fminf(f, 1.f) * 255); }
    return 0;
}
static uint32_t gFogGenerateExp2(const uint32_t *a)
{
    uint8_t *t = P(0); float d = F(1), w63 = fog_w(63), scale = 1.f - expf(-(d * w63) * (d * w63));
    for (int i = 0; i < 64; i++) { float x = d * fog_w(i); float f = (1.f - expf(-x * x)) / scale; t[i] = (uint8_t)(fminf(f, 1.f) * 255); }
    return 0;
}
static uint32_t gFogGenerateLinear(const uint32_t *a)
{
    uint8_t *t = P(0); float n = F(1), f = F(2);
    for (int i = 0; i < 64; i++) { float w = fog_w(i); float v = (w - n) / (f - n); t[i] = (uint8_t)(fminf(fmaxf(v, 0.f), 1.f) * 255); }
    return 0;
}

static uint32_t gDrawTriangle(const uint32_t *a) {
    if (getenv("S2SWAPBT") && perf.frames == 800) { static int k; if (k++ % 200 == 0) {
        char bt[512]; int n = 0;
        for (int i = -1; i < 160 && n < 480; i++) { uint32_t v = a[i]; if (v > 0x400000 && v < 0x500000) n += snprintf(bt + n, sizeof bt - n, " %x", v - 0x3f0000); }
        LOG("tri bt:%s", bt); } } draw_tri((const GrVertex *)P(0), (const GrVertex *)P(1), (const GrVertex *)P(2)); return 0; }
static uint32_t gDrawPolygonVertexList(const uint32_t *a)
{
    int n = a[0]; const GrVertex *v = (const GrVertex *)P(1);
    for (int i = 1; i + 1 < n; i++) draw_tri(&v[0], &v[i], &v[i + 1]);
    return 0;
}
static uint32_t gDrawPolygon(const uint32_t *a)
{
    int n = a[0]; const int *idx = (const int *)P(1); const GrVertex *v = (const GrVertex *)P(2);
    for (int i = 1; i + 1 < n; i++) draw_tri(&v[idx[0]], &v[idx[i]], &v[idx[i + 1]]);
    return 0;
}
static uint32_t gDrawLine(const uint32_t *a)
{
    RVertex v[2]; conv_vertex((const GrVertex *)P(0), &v[0]); conv_vertex((const GrVertex *)P(1), &v[1]);
    prepare_state(); render->lines(&st, v, 2); return 0;
}
static uint32_t gDrawPoint(const uint32_t *a)
{
    RVertex v[2]; conv_vertex((const GrVertex *)P(0), &v[0]); v[1] = v[0]; v[1].x += 1;
    prepare_state(); render->lines(&st, v, 2); return 0;
}

/* --------------------------------------------------------------- textures */
static uint32_t gTexMinAddress(const uint32_t *a) { (void)a; return tex_min_addr; }
static uint32_t gTexMaxAddress(const uint32_t *a)
{   /* env S2TMUMB=n: n MB of texture memory instead of the original 2 (other games' tracks with more textures, e.g. Screamer 1) */
    static int done; (void)a;
    if (!done) { const char *e = getenv("S2TMUMB"); int mb = e ? atoi(e) : 0; done = 1;
        if (mb > 2 && mb <= 16) { tex_max_addr = (uint32_t)mb << 20; LOG("glide: texture memory %d MB (S2TMUMB)", mb); } }
    return tex_max_addr;
}
static uint32_t gTexTextureMemRequired(const uint32_t *a)
{
    const int32_t *info = (const int32_t *)P(1);
    return mem_required(info[0], info[1], info[2], info[3]);
}
static uint32_t gTexCalcMemRequired(const uint32_t *a) { return mem_required(a[0], a[1], a[2], a[3]); }
static void download_level(uint32_t addr, int lod, int large_lod, int small_lod, int aspect, int fmt, const uint8_t *data)
{
    uint32_t off = addr;
    for (int l = large_lod; l < lod; l++) off += level_bytes(l, aspect, fmt);
    int w, h; lod_wh(lod, aspect, &w, &h);
    uint32_t n = (uint32_t)w * h * fmt_bpp(fmt);
    if (lod == large_lod) { DlNote *d = &dl_note_tab[dl_slot(data)]; d->src = data; d->addr = addr; }
    if ((off & (sizeof tmu_mem - 1)) + n <= sizeof tmu_mem) {
        if (memcmp(tmu_mem + (off & (sizeof tmu_mem - 1)), data, n)) {
            memcpy(tmu_mem + (off & (sizeof tmu_mem - 1)), data, n);
            tex_invalidate(addr, off + n);   /* level layout starts at addr: any cached view of it is stale */
        }
    }
    tmu_gen++;
    (void)small_lod;
}
static uint32_t gTexDownloadMipMap(const uint32_t *a)
{
    const int32_t *info = (const int32_t *)P(3);
    int small = info[0], large = info[1], asp = info[2], fmt = info[3];
    const uint8_t *data = LIN(info[4]);
    for (int l = large; l <= small; l++) {
        download_level(a[1], l, large, small, asp, fmt, data);
        int w, h; lod_wh(l, asp, &w, &h); data += w * h * fmt_bpp(fmt);
    }
    return 0;
}
static uint32_t gTexDownloadMipMapLevel(const uint32_t *a)
{
    /* (tmu, startAddress, thisLod, largeLod, aspectRatio, format, evenOdd, data) */
    download_level(a[1], a[2], a[3], a[2], a[4], a[5], P(7));
    return 0;
}
static uint32_t gTexDownloadMipMapLevelPartial(const uint32_t *a)
{
    /* (tmu, start, thisLod, largeLod, aspect, format, evenOdd, data, start_row, end_row) */
    uint32_t off = a[1];
    for (int l = a[3]; l < (int)a[2]; l++) off += level_bytes(l, a[4], a[5]);
    int w, h; lod_wh(a[2], a[4], &w, &h);
    int bpp = fmt_bpp(a[5]);
    uint32_t row = w * bpp;
    const uint8_t *data = P(7);
    for (int r = a[8]; r <= (int)a[9] && r < h; r++) {
        uint32_t o = off + r * row;
        if ((o & (sizeof tmu_mem - 1)) + row <= sizeof tmu_mem) memcpy(tmu_mem + (o & (sizeof tmu_mem - 1)), data + (r - a[8]) * row, row);
    }
    tex_invalidate(a[1], off + h * row);
    tmu_gen++;
    return 0;
}
static uint32_t gTexDownloadTable(const uint32_t *a)
{
    /* (tmu, type, data): type 2 = GR_TEXTABLE_PALETTE */
    if (a[1] == 2) {
        const uint32_t *p = (const uint32_t *)P(2);
        for (int i = 0; i < 256; i++) tex_palette[i] = p[i] & 0xffffff;
        palette_gen++; palette_rehash();
    }
    return 0;
}
static uint32_t gTexDownloadTablePartial(const uint32_t *a)
{
    if (a[1] == 2) {
        const uint32_t *p = (const uint32_t *)P(2);
        for (int i = a[3]; i <= (int)a[4] && i < 256; i++) tex_palette[i] = p[i] & 0xffffff;
        palette_gen++; palette_rehash();
    }
    return 0;
}
static uint32_t gTexSource(const uint32_t *a)
{
    if (a[0] != 0) return 0;
    const int32_t *info = (const int32_t *)P(3);
    cur_tex.addr = a[1]; cur_tex.small_lod = info[0]; cur_tex.large_lod = info[1]; cur_tex.aspect = info[2]; cur_tex.format = info[3];
    cur_tex_valid = 1;
    update_tex_scale();
    return 0;
}
static uint32_t gTexClampMode(const uint32_t *a) { if (!a[0]) { st.clamp_s = a[1]; st.clamp_t = a[2]; } return 0; }
static uint32_t gTexFilterMode(const uint32_t *a) { if (!a[0]) { st.filter_min = a[1]; st.filter_mag = a[2]; } return 0; }
static uint32_t gTexMipMapMode(const uint32_t *a) { if (!a[0]) st.mipmap = a[1]; return 0; }

/* -------------------------------------------------------------------- LFB */
#define LFB_STRIDE 2048   /* bytes: 1024 pixels * 16 bit, as on SST-1 */
#define LFB_SENTINEL16 0x0821u          /* "untouched" marker for write-only locks */
#define LFB_SENTINEL32 0x00010203u
static int lfb_use_sentinel;
static int lfb_pipeline;
static int lfb_clean;            /* buffer currently holds the 16-bit sentinel everywhere */
static uint32_t lfb_caller(const uint32_t *a) { return a[-1]; }
/* fluid display frames (rc_runtime.c): the read-back buffer the host fills on read locks is not in the undo log, so it is
 * kept around the frame (the 480 rows the game uses), with the host flag that goes with it */
void glide_fluid_keep(int restore)
{
    static uint8_t *b; static int clean; const size_t n = (size_t)LFB_STRIDE * 480;
    if (!lfb_lin) return;
    if (!restore) { if (!b) b = malloc(n); if (b) memcpy(b, LIN(lfb_lin), n); clean = lfb_clean; }
    else if (b) { memcpy(LIN(lfb_lin), b, n); lfb_clean = clean; }
}
static uint32_t gLfbLock(const uint32_t *a)
{
    perf.lfb_lock++;
    /* (type, buffer, writeMode, origin, pixelPipeline, GrLfbInfo_t *info) */
    if (!lfb_lin) lfb_lin = heap_alloc(LFB_STRIDE * 1024 * 2);
    uint32_t *info = (uint32_t *)P(5);
    int write = a[0] & 1;
    int bpp32 = (a[2] == 4 || a[2] == 5) && write;
    if (!write) {
        perf.lfb_read_locks++;
        { static uint32_t seen[8]; static int n; uint32_t ra = lfb_caller(a); int k; for (k = 0; k < n; k++) if (seen[k] == ra) break;
          if (k == n && n < 8) { seen[n++] = ra; LOG("glide: lfb read lock buf %u from %08x", a[1], ra); } }
        render->lfb_read(a[1], (uint16_t *)LIN(lfb_lin), LFB_STRIDE / 2);
        lfb_clean = 0;
    } else {
        lfb_buf_type = a[1]; lfb_write_mode = a[2]; lfb_pipeline = a[4];
        if (lfb_locked & 1) {
            /* a read lock shares the buffer: diff against its contents */
            lfb_use_sentinel = 0;
            if (!lfb_snapshot) lfb_snapshot = malloc(LFB_STRIDE * 1024);
            memcpy(lfb_snapshot, LIN(lfb_lin), LFB_STRIDE * 1024);
        } else {
            lfb_use_sentinel = 1;
            if (bpp32) { lfb_clean = 0; for (int y = 0; y < win_h; y++) { uint32_t *r = (uint32_t *)LIN(lfb_lin + y * LFB_STRIDE * 2); for (int x = 0; x < win_w; x++) r[x] = LFB_SENTINEL32; } }
            else if (!lfb_clean) {
                for (int y = 0; y < 1024; y++) { uint16_t *r = (uint16_t *)LIN(lfb_lin + y * LFB_STRIDE); for (int x = 0; x < 1024; x++) r[x] = LFB_SENTINEL16; }
                lfb_clean = 1;
            }
        }
    }
    lfb_locked |= 1 << write;
    info[1] = lfb_lin;
    info[2] = bpp32 ? LFB_STRIDE * 2 : LFB_STRIDE;
    info[3] = a[2];
    info[4] = a[3];
    return 1;
}
static uint32_t *lfb_tmp;
static uint32_t lfb_px(uint16_t v)
{
    if (lfb_write_mode == 1 || lfb_write_mode == 2)
        return 0xff000000u | X5((v >> 10) & 31) << 16 | X5((v >> 5) & 31) << 8 | X5(v & 31);
    return 0xff000000u | X5(v >> 11) << 16 | X6((v >> 5) & 63) << 8 | X5(v & 31);
}
static uint32_t gLfbUnlock(const uint32_t *a)
{
    int write = a[0] & 1;
    lfb_locked &= ~(1 << write);
    if (!write) return 1;
    int bpp32 = (lfb_write_mode == 4 || lfb_write_mode == 5);
    if (!lfb_tmp) lfb_tmp = malloc(1024 * 1024 * 4);
    int x0 = win_w, y0 = win_h, x1 = -1, y1 = -1;
    int ck = lfb_pipeline && st.chroma_on;
    const int sw = LFB_STRIDE / 2;
    uint16_t *b16 = (uint16_t *)LIN(lfb_lin);
    /* 1. bounding box of written pixels */
    if (!bpp32 && lfb_use_sentinel) {
        const uint64_t S = 0x0821082108210821ull;
        int nw = (win_w + 3) / 4;
        for (int y = 0; y < win_h; y++) {
            const uint64_t *r = (const uint64_t *)(b16 + y * sw);
            int k = 0; while (k < nw && r[k] == S) k++;
            if (k == nw) continue;
            int k2 = nw - 1; while (r[k2] == S) k2--;
            if (y < y0) y0 = y; y1 = y;
            if (k * 4 < x0) x0 = k * 4; if (k2 * 4 + 3 > x1) x1 = k2 * 4 + 3;
        }
        if (x1 >= win_w) x1 = win_w - 1;
    } else { x0 = 0; y0 = 0; x1 = win_w - 1; y1 = win_h - 1; }
    if (x1 < 0) return 1;                 /* nothing written */
    /* 2. convert the box */
    int bw = x1 - x0 + 1, bh = y1 - y0 + 1, any = 0;
    for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
        uint32_t c; int touched;
        if (bpp32) {
            uint32_t v = ((uint32_t *)LIN(lfb_lin))[y * sw + x];
            touched = lfb_use_sentinel ? v != LFB_SENTINEL32 : 1;
            c = v | 0xff000000u;
        } else {
            uint16_t v = b16[y * sw + x];
            touched = lfb_use_sentinel ? v != LFB_SENTINEL16 : v != lfb_snapshot[y * sw + x];
            c = lfb_px(v);
            if (lfb_use_sentinel) b16[y * sw + x] = LFB_SENTINEL16;   /* keep the buffer clean */
        }
        if (touched && ck) {
            int dr = (int)(c >> 16 & 255) - (int)(st.chroma_rgb >> 16 & 255), dg = (int)(c >> 8 & 255) - (int)(st.chroma_rgb >> 8 & 255), db = (int)(c & 255) - (int)(st.chroma_rgb & 255);
            if (dr >= -4 && dr <= 4 && dg >= -4 && dg <= 4 && db >= -4 && db <= 4) touched = 0;   /* pixel pipeline chroma key */
        }
        lfb_tmp[(y - y0) * bw + (x - x0)] = touched ? c : 0;
        any |= touched;
    }
    if (!lfb_use_sentinel || bpp32) lfb_clean = 0;
    if (!any) return 1;
    perf.lfb_write_px += (uint32_t)bw * bh;
    render->lfb_write(lfb_buf_type, x0, y0, bw, bh, lfb_tmp, bw, &st);
    return 1;
}
static uint32_t gLfbWriteRegion(const uint32_t *a)
{
    /* (dst_buffer, x, y, src_format, w, h, stride, data) */
    int w = a[4], h = a[5], stride = a[6], fmt = a[3];
    const uint8_t *src = P(7);
    uint32_t *tmp = malloc((size_t)w * h * 4 + 4);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        uint32_t c;
        if (fmt == 4 || fmt == 5) c = ((const uint32_t *)(src + y * stride))[x] | 0xff000000u;
        else {
            uint16_t v = ((const uint16_t *)(src + y * stride))[x];
            if (fmt == 1 || fmt == 2) c = 0xff000000u | X5((v >> 10) & 31) << 16 | X5((v >> 5) & 31) << 8 | X5(v & 31);
            else c = 0xff000000u | X5(v >> 11) << 16 | X6((v >> 5) & 63) << 8 | X5(v & 31);
        }
        tmp[y * w + x] = c;
    }
    render->lfb_write(a[0], a[1], a[2], w, h, tmp, w, &st);
    free(tmp);
    return 1;
}
static uint32_t gLfbReadRegion(const uint32_t *a)
{
    /* (src_buffer, x, y, w, h, stride, dst) */
    uint16_t *full = malloc(1024 * 1024 * 2);
    render->lfb_read(a[0], full, 1024);
    uint8_t *dst = P(6);
    for (unsigned y = 0; y < a[4]; y++) memcpy(dst + y * a[5], full + (a[2] + y) * 1024 + a[1], a[3] * 2);
    free(full);
    return 1;
}

static uint32_t gGlideGetState(const uint32_t *a) { memcpy(P(0), &st, sizeof st); return 0; }
static uint32_t gGlideSetState(const uint32_t *a) { memcpy(&st, P(0), sizeof st); return 0; }
static uint32_t gErrorSetCallback(const uint32_t *a) { (void)a; return 0; }

static const GlideFn fns[] = {
    { "_GRGLIDEINIT@0", gGlideInit }, { "_GRGLIDESHUTDOWN@0", gNop }, { "_GRGLIDEGETVERSION@4", gGlideGetVersion },
    { "_GRGLIDEGETSTATE@4", gGlideGetState }, { "_GRGLIDESETSTATE@4", gGlideSetState }, { "_GRGLIDESHAMELESSPLUG@4", gNop },
    { "_GRERRORSETCALLBACK@4", gErrorSetCallback }, { "_GRSSTQUERYHARDWARE@4", gSstQueryHardware }, { "_GRSSTQUERYBOARDS@4", gSstQueryBoards },
    { "_GRSSTSELECT@4", gNop }, { "_GRSSTWINOPEN@28", gSstWinOpen }, { "_GRSSTWINCLOSE@0", gSstWinClose },
    { "_GRSSTSCREENWIDTH@0", gSstScreenWidth }, { "_GRSSTSCREENHEIGHT@0", gSstScreenHeight }, { "_GRSSTSTATUS@0", gSstStatus },
    { "_GRSSTVIDEOLINE@0", gSstVideoLine }, { "_GRSSTVRETRACEON@0", gSstVRetraceOn }, { "_GRSSTISBUSY@0", gNop }, { "_GRSSTIDLE@0", gNop },
    { "_GRSSTCONTROL@4", gTrue }, { "_GRSSTORIGIN@4", gNop }, { "_GRSSTPERFSTATS@4", gNop }, { "_GRSSTRESETPERFSTATS@0", gNop },
    { "_GRSSTCONFIGPIPELINE@12", gNop }, { "_GRSSTVIDMODE@8", gNop }, { "_GRBUFFERCLEAR@12", gBufferClear }, { "_GRBUFFERSWAP@4", gBufferSwap },
    { "_GRBUFFERNUMPENDING@0", gBufferNumPending }, { "_GRRENDERBUFFER@4", gRenderBuffer }, { "_GRCHECKFORROOM@4", gNop },
    { "_GRCOLORCOMBINE@20", gColorCombine }, { "_GRALPHACOMBINE@20", gAlphaCombine }, { "_GRTEXCOMBINE@28", gTexCombine },
    { "_GRTEXCOMBINEFUNCTION@8", gTexCombineFunction }, { "_GUTEXCOMBINEFUNCTION@8", gTexCombineFunction },
    { "_GUCOLORCOMBINEFUNCTION@4", gColorCombineFunction }, { "_GUALPHASOURCE@4", gAlphaSource },
    { "_GRALPHABLENDFUNCTION@16", gAlphaBlendFunction }, { "_GRALPHATESTFUNCTION@4", gAlphaTestFunction },
    { "_GRALPHATESTREFERENCEVALUE@4", gAlphaTestReferenceValue }, { "_GRALPHACONTROLSITRGBLIGHTING@4", gNop },
    { "_GRCONSTANTCOLORVALUE@4", gConstantColorValue }, { "_GRCONSTANTCOLORVALUE4@16", gConstantColorValue4 },
    { "_GRCHROMAKEYMODE@4", gChromakeyMode }, { "_GRCHROMAKEYVALUE@4", gChromakeyValue }, { "_GRCLIPWINDOW@16", gClipWindow },
    { "_GRCOLORMASK@8", gColorMask }, { "_GRCULLMODE@4", gCullMode }, { "_GRDEPTHBIASLEVEL@4", gDepthBiasLevel },
    { "_GRDEPTHBUFFERFUNCTION@4", gDepthBufferFunction }, { "_GRDEPTHBUFFERMODE@4", gDepthBufferMode }, { "_GRDEPTHMASK@4", gDepthMask },
    { "_GRDISABLEALLEFFECTS@0", gDisableAllEffects }, { "_GRDITHERMODE@4", gNop }, { "_GRGAMMACORRECTIONVALUE@4", gNop }, { "_GRHINTS@8", gNop },
    { "_GRFOGMODE@4", gFogMode }, { "_GRFOGCOLORVALUE@4", gFogColorValue }, { "_GRFOGTABLE@4", gFogTable },
    { "_GUFOGTABLEINDEXTOW@4", gFogTableIndexToW }, { "_GUFOGGENERATEEXP@8", gFogGenerateExp }, { "_GUFOGGENERATEEXP2@8", gFogGenerateExp2 },
    { "_GUFOGGENERATELINEAR@12", gFogGenerateLinear },
    { "_GRDRAWTRIANGLE@12", gDrawTriangle }, { "_GUDRAWTRIANGLEWITHCLIP@12", gDrawTriangle }, { "_GRAADRAWTRIANGLE@24", gDrawTriangle },
    { "_GUAADRAWTRIANGLEWITHCLIP@12", gDrawTriangle }, { "_GRDRAWPLANARPOLYGONVERTEXLIST@8", gDrawPolygonVertexList },
    { "_GRDRAWPOLYGONVERTEXLIST@8", gDrawPolygonVertexList }, { "_GUDRAWPOLYGONVERTEXLISTWITHCLIP@8", gDrawPolygonVertexList },
    { "_GRAADRAWPOLYGONVERTEXLIST@8", gDrawPolygonVertexList }, { "_GRDRAWPOLYGON@12", gDrawPolygon }, { "_GRDRAWPLANARPOLYGON@12", gDrawPolygon },
    { "_GRAADRAWPOLYGON@12", gDrawPolygon }, { "_GRDRAWLINE@8", gDrawLine }, { "_GRAADRAWLINE@8", gDrawLine },
    { "_GRDRAWPOINT@4", gDrawPoint }, { "_GRAADRAWPOINT@4", gDrawPoint },
    { "_GRTEXMINADDRESS@4", gTexMinAddress }, { "_GRTEXMAXADDRESS@4", gTexMaxAddress },
    { "_GRTEXTEXTUREMEMREQUIRED@8", gTexTextureMemRequired }, { "_GRTEXCALCMEMREQUIRED@16", gTexCalcMemRequired },
    { "_GRTEXDOWNLOADMIPMAP@16", gTexDownloadMipMap }, { "_GRTEXDOWNLOADMIPMAPLEVEL@32", gTexDownloadMipMapLevel },
    { "_GRTEXDOWNLOADMIPMAPLEVELPARTIAL@40", gTexDownloadMipMapLevelPartial }, { "_GRTEXDOWNLOADTABLE@12", gTexDownloadTable },
    { "_GRTEXDOWNLOADTABLEPARTIAL@20", gTexDownloadTablePartial }, { "_GRTEXSOURCE@16", gTexSource },
    { "_GRTEXCLAMPMODE@12", gTexClampMode }, { "_GRTEXFILTERMODE@12", gTexFilterMode }, { "_GRTEXMIPMAPMODE@12", gTexMipMapMode },
    { "_GRTEXLODBIASVALUE@8", gNop }, { "_GRTEXDETAILCONTROL@16", gNop }, { "_GRTEXNCCTABLE@8", gNop },
    { "_GRTEXMULTIBASE@8", gNop }, { "_GRTEXMULTIBASEADDRESS@20", gNop },
    { "_GRLFBLOCK@24", gLfbLock }, { "_GRLFBUNLOCK@8", gLfbUnlock }, { "_GRLFBWRITEREGION@32", gLfbWriteRegion },
    { "_GRLFBREADREGION@28", gLfbReadRegion }, { "_GRLFBCONSTANTALPHA@4", gNop }, { "_GRLFBCONSTANTDEPTH@4", gNop },
    { "_GRLFBWRITECOLORFORMAT@4", gNop }, { "_GRLFBWRITECOLORSWIZZLE@8", gNop },
    { "_GRRESETTRISTATS@0", gNop }, { "_GRTRISTATS@8", gNop }, { "_GRSPLASH@20", gNop },
    { "_GUENDIANSWAPBYTES@4", gNop }, { "_GUENDIANSWAPWORDS@4", gNop },
    { "_GUMOVIESETNAME@4", gNop }, { "_GUMOVIESTART@0", gNop }, { "_GUMOVIESTOP@0", gNop },
    { 0, 0 }
};

const GlideFn *glide_lookup(const char *name)
{
    for (int i = 0; fns[i].name; i++) if (!strcmp(fns[i].name, name)) return &fns[i];
    return NULL;
}
/* SK3: size of the texture the next triangle uses (nrcam.c sky_quad accepts only the 256x256 sky picture) */
int glide_cur_tex_wh(int *w, int *h) { if (!cur_tex_valid) return 0; lod_wh(cur_tex.large_lod, cur_tex.aspect, w, h); return 1; }
