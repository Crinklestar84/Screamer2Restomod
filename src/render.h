/* Renderer interface.
 * glide.c translates the Glide 2.x API into this backend-neutral command
 * set. Backends: render_sw.c (reference rasterizer, tests/screenshots),
 * render_d3d11 / render_vk (Windows GPU). Every draw carries its full
 * fixed-function state so a backend can also build a scene representation
 * (e.g. for ray tracing) instead of rasterizing immediately. */
#pragma once
#include <stdint.h>

typedef struct RVertex {
    float x, y;          /* window pixels (snapping removed) */
    float ooz;           /* 65535/z, Glide z-buffer value */
    float oow;           /* 1/w */
    float r, g, b, a;    /* 0..255 */
    float sow, tow;      /* texture coords / w, normalized to [0,1] of the texture */
} RVertex;

typedef struct RState {
    /* combine units: Glide enums verbatim */
    uint8_t cc_func, cc_fac, cc_loc, cc_oth, cc_inv;
    uint8_t ac_func, ac_fac, ac_loc, ac_oth, ac_inv;
    uint8_t tc_rgb_func, tc_rgb_fac, tc_a_func, tc_a_fac, tc_rgb_inv, tc_a_inv;
    uint8_t blend_src, blend_dst, blend_asrc, blend_adst;
    uint8_t depth_mode, depth_func, depth_mask, color_mask, alpha_mask;
    uint8_t alpha_test_func, alpha_ref;
    uint8_t chroma_on, fog_mode, cull;
    uint8_t clamp_s, clamp_t, filter_min, filter_mag, mipmap;
    int16_t depth_bias;
    uint32_t constant_rgba;   /* normalized to 0xAARRGGBB */
    uint32_t chroma_rgb;      /* 0x00RRGGBB */
    uint32_t fog_rgb;
    int tex;                  /* backend texture handle, -1 = none */
    int tex_fmt;              /* Glide texture format of tex */
    int clip_x0, clip_y0, clip_x1, clip_y1;
} RState;

typedef struct RBackend {
    const char *name;
    int  (*init)(int width, int height);
    void (*shutdown)(void);
    void (*clear)(uint32_t argb, uint16_t depth, uint8_t color_mask, uint8_t depth_mask, const RState *st);
    void (*triangles)(const RState *st, const RVertex *v, int nverts);   /* nverts % 3 == 0 */
    void (*lines)(const RState *st, const RVertex *v, int nverts);
    int  (*texture_create)(int w, int h, const uint32_t *argb);          /* returns handle */
    void (*texture_destroy)(int handle);
    void (*fog_table)(const uint8_t table[64]);
    /* linear frame buffer access in RGB565 (Glide's native format) */
    void (*lfb_read)(int buffer, uint16_t *dst, int stride_px);
    void (*lfb_write)(int buffer, int x, int y, int w, int h, const uint32_t *argb, int stride_px, const RState *st);
    void (*swap)(int interval);
    int  (*width)(void);
    int  (*height)(void);
} RBackend;

extern const RBackend render_sw;
extern const RBackend *render;
