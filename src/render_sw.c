/* Reference software rasterizer implementing the Glide fixed-function
 * pipeline (combine units, chroma key, alpha test, fog, blending, z/w
 * buffering). Used for headless verification and as the ground truth the
 * GPU backends are compared against. */
#include "runtime.h"
#include "render.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

static int W, H;
static uint32_t *front, *back;
static float *depth;
static uint8_t fogtab[64];
static int frame_no;

typedef struct { int w, h; uint32_t *px; } Tex;
#define MAXTEX 1024
static Tex texs[MAXTEX];

static int sw_init(int w, int h)
{
    W = w; H = h;
    free(front); free(back); free(depth);
    front = calloc(w * h, 4); back = calloc(w * h, 4); depth = calloc(w * h, sizeof(float));
    return 0;
}
static void sw_shutdown(void) {}
static int sw_width(void) { return W; }
static int sw_height(void) { return H; }

static float clear_depth_value(uint16_t d, int mode)
{
    if (mode == 2 || mode == 4) return d == 0xffff ? 1e30f : (float)d;   /* w-buffer: far = big */
    return (float)d;
}
static void sw_clear(uint32_t argb, uint16_t d, uint8_t cmask, uint8_t dmask, const RState *st)
{
    int x0 = st->clip_x0, y0 = st->clip_y0, x1 = st->clip_x1 > W ? W : st->clip_x1, y1 = st->clip_y1 > H ? H : st->clip_y1;
    float dv = clear_depth_value(d, st->depth_mode);
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
        if (cmask) back[y * W + x] = argb;
        if (dmask) depth[y * W + x] = dv;
    }
}

static int sw_tex_create(int w, int h, const uint32_t *argb)
{
    for (int i = 0; i < MAXTEX; i++) if (!texs[i].px) {
        texs[i].w = w; texs[i].h = h; texs[i].px = malloc(w * h * 4); memcpy(texs[i].px, argb, w * h * 4); return i;
    }
    return -1;
}
static void sw_tex_destroy(int h) { if (h >= 0 && h < MAXTEX) { free(texs[h].px); texs[h].px = NULL; } }
static void sw_fog_table(const uint8_t t[64]) { memcpy(fogtab, t, 64); }

/* ------------------------------------------------------------ combiners */
typedef struct { int r, g, b, a; } C4;

static uint32_t sample(const Tex *t, float u, float v, const RState *st)
{
    float fu = u * t->w - 0.5f, fv = v * t->h - 0.5f;
    if (st->filter_mag == 1) {
        int x0 = (int)floorf(fu), y0 = (int)floorf(fv); float ax = fu - x0, ay = fv - y0;
        uint32_t c[4]; int xs[2] = { x0, x0 + 1 }, ys[2] = { y0, y0 + 1 };
        for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) {
            int x = xs[i], y = ys[j];
            x = st->clamp_s ? (x < 0 ? 0 : x >= t->w ? t->w - 1 : x) : (x & (t->w - 1));
            y = st->clamp_t ? (y < 0 ? 0 : y >= t->h ? t->h - 1 : y) : (y & (t->h - 1));
            c[j * 2 + i] = t->px[y * t->w + x];
        }
        uint32_t out = 0;
        for (int s = 0; s < 32; s += 8) {
            float a = (c[0] >> s & 255) * (1 - ax) + (c[1] >> s & 255) * ax;
            float b = (c[2] >> s & 255) * (1 - ax) + (c[3] >> s & 255) * ax;
            out |= (uint32_t)(a * (1 - ay) + b * ay + 0.5f) << s;
        }
        return out;
    }
    int x = (int)floorf(u * t->w), y = (int)floorf(v * t->h);
    x = st->clamp_s ? (x < 0 ? 0 : x >= t->w ? t->w - 1 : x) : (x & (t->w - 1));
    y = st->clamp_t ? (y < 0 ? 0 : y >= t->h ? t->h - 1 : y) : (y & (t->h - 1));
    return t->px[y * t->w + x];
}

static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* generic Glide combine for one channel; returns 0..255 */
static int combine(int func, int fac, int local, int other, int local_a, int other_a, int tex_a, int invert)
{
    int f;
    switch (fac) {
    case 0: f = 0; break; case 1: f = local; break; case 2: f = other_a; break; case 3: f = local_a; break;
    case 4: f = tex_a; break; case 8: f = 255; break; case 9: f = 255 - local; break; case 10: f = 255 - other_a; break;
    case 11: f = 255 - local_a; break; case 12: f = 255 - tex_a; break; default: f = 255; break;
    }
    int r;
    switch (func) {
    case 0: r = 0; break;
    case 1: r = local; break;
    case 2: r = local_a; break;
    case 3: r = (f * other) / 255; break;
    case 4: r = (f * other) / 255 + local; break;
    case 5: r = (f * other) / 255 + local_a; break;
    case 6: r = (f * (other - local)) / 255; break;
    case 7: r = (f * (other - local)) / 255 + local; break;
    case 8: r = (f * (other - local)) / 255 + local_a; break;
    case 9: r = (f * -local) / 255 + local; break;
    case 0x10: r = (f * -local) / 255 + local_a; break;
    default: r = local; break;
    }
    r = clamp255(r);
    return invert ? 255 - r : r;
}

static int depth_test(int func, float frag, float stored)
{
    switch (func) {
    case 0: return 0; case 1: return frag < stored; case 2: return frag == stored; case 3: return frag <= stored;
    case 4: return frag > stored; case 5: return frag != stored; case 6: return frag >= stored; default: return 1;
    }
}

static float blend_factor(int f, int src_c, int src_a, int dst_c, int dst_a, int is_src)
{
    switch (f) {
    case 0: return 0; case 1: return src_a / 255.f; case 2: return (is_src ? dst_c : src_c) / 255.f; case 3: return dst_a / 255.f;
    case 4: return 1; case 5: return 1 - src_a / 255.f; case 6: return 1 - (is_src ? dst_c : src_c) / 255.f; case 7: return 1 - dst_a / 255.f;
    case 15: { float s = src_a / 255.f, d = 1 - dst_a / 255.f; return s < d ? s : d; }
    default: return 1;
    }
}

static float fog_w_of(int i) { return powf(2.0f, 3.0f + (float)(i >> 2)) / (8 - (i & 3)); }
static int fog_from_w(float w)
{
    if (w <= 1.f) return fogtab[0];
    /* find bracketing entries and interpolate */
    for (int i = 1; i < 64; i++) {
        float wi = fog_w_of(i);
        if (w < wi) { float w0 = fog_w_of(i - 1); float t = (w - w0) / (wi - w0); return (int)(fogtab[i - 1] + t * (fogtab[i] - fogtab[i - 1])); }
    }
    return fogtab[63];
}

static void shade_pixel(const RState *st, int x, int y, float r, float g, float b, float a, float ooz, float oow, float sow, float tow)
{
    int idx = y * W + x;
    /* depth */
    float dval = 0;
    if (st->depth_mode) {
        if (st->depth_mode == 2 || st->depth_mode == 4) dval = oow > 0 ? 1.f / oow : 1e30f;
        else dval = ooz;
        dval += st->depth_bias;
        if (!depth_test(st->depth_func, dval, depth[idx])) return;
    }
    /* texture unit */
    int tr = 0, tg = 0, tb = 0, ta = 0;
    if (st->tex >= 0 && texs[st->tex].px) {
        float w = oow != 0 ? 1.f / oow : 0;
        uint32_t t = sample(&texs[st->tex], sow * w, tow * w, st);
        int lr = t >> 16 & 255, lg = t >> 8 & 255, lb = t & 255, la = t >> 24;
        tr = combine(st->tc_rgb_func, st->tc_rgb_fac, lr, 0, la, 0, la, st->tc_rgb_inv);
        tg = combine(st->tc_rgb_func, st->tc_rgb_fac, lg, 0, la, 0, la, st->tc_rgb_inv);
        tb = combine(st->tc_rgb_func, st->tc_rgb_fac, lb, 0, la, 0, la, st->tc_rgb_inv);
        ta = combine(st->tc_a_func, st->tc_a_fac, la, 0, la, 0, la, st->tc_a_inv);
    }
    int ir = clamp255((int)r), ig = clamp255((int)g), ib = clamp255((int)b), ia = clamp255((int)a);
    int cr = st->constant_rgba >> 16 & 255, cg = st->constant_rgba >> 8 & 255, cb = st->constant_rgba & 255, ca = st->constant_rgba >> 24;
    /* color combine inputs */
    int lr, lg, lb; if (st->cc_loc == 1) { lr = cr; lg = cg; lb = cb; } else { lr = ir; lg = ig; lb = ib; }
    int or_, og, ob, oa;
    if (st->cc_oth == 1) { or_ = tr; og = tg; ob = tb; } else if (st->cc_oth == 2) { or_ = cr; og = cg; ob = cb; } else { or_ = ir; og = ig; ob = ib; }
    int la = st->ac_loc == 1 ? ca : ia;
    oa = st->ac_oth == 1 ? ta : st->ac_oth == 2 ? ca : ia;
    /* chroma key on the "other" color */
    if (st->chroma_on) {
        int tol = st->tex_fmt >= 10 && st->tex_fmt <= 12 ? 12 : 4;
        int dr = (int)or_ - (int)(st->chroma_rgb >> 16 & 255), dg = (int)og - (int)(st->chroma_rgb >> 8 & 255), db = (int)ob - (int)(st->chroma_rgb & 255);
        if (dr <= tol && dr >= -tol && dg <= tol && dg >= -tol && db <= tol && db >= -tol) return;
    }
    int fr = combine(st->cc_func, st->cc_fac, lr, or_, la, oa, ta, st->cc_inv);
    int fg = combine(st->cc_func, st->cc_fac, lg, og, la, oa, ta, st->cc_inv);
    int fb = combine(st->cc_func, st->cc_fac, lb, ob, la, oa, ta, st->cc_inv);
    int fa = combine(st->ac_func, st->ac_fac, la, oa, la, oa, ta, st->ac_inv);
    /* alpha test */
    if (st->alpha_test_func != 7 && !depth_test(st->alpha_test_func, (float)fa, (float)st->alpha_ref)) return;
    /* fog */
    if (st->fog_mode) {
        int f = (st->fog_mode & 3) == 1 ? ia : fog_from_w(oow > 0 ? 1.f / oow : 1e30f);
        int fr2 = st->fog_rgb >> 16 & 255, fg2 = st->fog_rgb >> 8 & 255, fb2 = st->fog_rgb & 255;
        fr = fr + (fr2 - fr) * f / 255; fg = fg + (fg2 - fg) * f / 255; fb = fb + (fb2 - fb) * f / 255;
    }
    /* blend */
    uint32_t d = back[idx];
    int dr = d >> 16 & 255, dg = d >> 8 & 255, db = d & 255, da = d >> 24;
    if (!(st->blend_src == 4 && st->blend_dst == 0)) {
        fr = clamp255((int)(fr * blend_factor(st->blend_src, fr, fa, dr, da, 1) + dr * blend_factor(st->blend_dst, fr, fa, dr, da, 0)));
        fg = clamp255((int)(fg * blend_factor(st->blend_src, fg, fa, dg, da, 1) + dg * blend_factor(st->blend_dst, fg, fa, dg, da, 0)));
        fb = clamp255((int)(fb * blend_factor(st->blend_src, fb, fa, db, da, 1) + db * blend_factor(st->blend_dst, fb, fa, db, da, 0)));
    }
    if (st->color_mask) back[idx] = (uint32_t)fa << 24 | fr << 16 | fg << 8 | fb;
    if (st->depth_mode && st->depth_mask) depth[idx] = dval;
}

static void sw_triangles(const RState *st, const RVertex *vv, int n)
{
    int cx0 = st->clip_x0 < 0 ? 0 : st->clip_x0, cy0 = st->clip_y0 < 0 ? 0 : st->clip_y0;
    int cx1 = st->clip_x1 > W ? W : st->clip_x1, cy1 = st->clip_y1 > H ? H : st->clip_y1;
    for (int t = 0; t + 2 < n; t += 3) {
        const RVertex *a = &vv[t], *b = &vv[t + 1], *c = &vv[t + 2];
        float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
        if (fabsf(area) < 1e-6f) continue;
        float minx = fminf(a->x, fminf(b->x, c->x)), maxx = fmaxf(a->x, fmaxf(b->x, c->x));
        float miny = fminf(a->y, fminf(b->y, c->y)), maxy = fmaxf(a->y, fmaxf(b->y, c->y));
        int x0 = (int)ceilf(minx - 0.5f), x1 = (int)ceilf(maxx - 0.5f), y0 = (int)ceilf(miny - 0.5f), y1 = (int)ceilf(maxy - 0.5f);
        if (x0 < cx0) x0 = cx0; if (y0 < cy0) y0 = cy0; if (x1 > cx1) x1 = cx1; if (y1 > cy1) y1 = cy1;
        float inv = 1.f / area;
        for (int y = y0; y < y1; y++) {
            float py = y + 0.5f;
            for (int x = x0; x < x1; x++) {
                float px = x + 0.5f;
                float w0 = ((b->x - px) * (c->y - py) - (c->x - px) * (b->y - py)) * inv;
                float w1 = ((c->x - px) * (a->y - py) - (a->x - px) * (c->y - py)) * inv;
                float w2 = 1.f - w0 - w1;
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
#define I(f) (a->f * w0 + b->f * w1 + c->f * w2)
                shade_pixel(st, x, y, I(r), I(g), I(b), I(a), I(ooz), I(oow), I(sow), I(tow));
#undef I
            }
        }
    }
}

static void sw_lines(const RState *st, const RVertex *v, int n)
{
    for (int i = 0; i + 1 < n; i += 2) {
        float dx = v[i + 1].x - v[i].x, dy = v[i + 1].y - v[i].y;
        int steps = (int)fmaxf(fabsf(dx), fabsf(dy)) + 1;
        for (int s = 0; s < steps; s++) {
            float t = steps > 1 ? (float)s / (steps - 1) : 0;
            int x = (int)(v[i].x + dx * t), y = (int)(v[i].y + dy * t);
            if (x < st->clip_x0 || y < st->clip_y0 || x >= st->clip_x1 || y >= st->clip_y1 || x >= W || y >= H || x < 0 || y < 0) continue;
            shade_pixel(st, x, y, v[i].r, v[i].g, v[i].b, v[i].a, v[i].ooz, v[i].oow, v[i].sow, v[i].tow);
        }
    }
}

static void sw_lfb_read(int buffer, uint16_t *dst, int stride)
{
    uint32_t *src = buffer == 0 ? front : back;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        uint32_t c = src[y * W + x];
        dst[y * stride + x] = (uint16_t)(((c >> 19) & 31) << 11 | ((c >> 10) & 63) << 5 | ((c >> 3) & 31));
    }
}
static void sw_lfb_write(int buffer, int x0, int y0, int w, int h, const uint32_t *argb, int stride, const RState *st)
{
    uint32_t *dst = buffer == 0 ? front : back;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int X = x0 + x, Y = y0 + y;
        if (X < 0 || Y < 0 || X >= W || Y >= H) continue;
        uint32_t c = argb[y * stride + x];
        if (!(c >> 24)) continue;                 /* untouched pixel marker */
        dst[Y * W + X] = c;
    }
    (void)st;
}

static void write_ppm(const char *path, const uint32_t *buf)
{
    FILE *f = fopen(path, "wb"); if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int i = 0; i < W * H; i++) { uint8_t p[3] = { buf[i] >> 16, buf[i] >> 8, buf[i] }; fwrite(p, 1, 3, f); }
    fclose(f);
}

static void sw_swap(int interval)
{
    uint32_t *t = front; front = back; back = t;
    frame_no++;
    const char *every = getenv("S2SHOTS");
    int n = every ? atoi(every) : 0;
    if (n > 0 && frame_no % n == 0) {
        char p[64]; snprintf(p, sizeof p, "frame_%05d.ppm", frame_no);
        write_ppm(p, front);
        LOG("swap: frame %d saved", frame_no);
    }
    (void)interval;
}

const RBackend render_sw = {
    "software", sw_init, sw_shutdown, sw_clear, sw_triangles, sw_lines, sw_tex_create, sw_tex_destroy, sw_fog_table,
    sw_lfb_read, sw_lfb_write, sw_swap, sw_width, sw_height
};
