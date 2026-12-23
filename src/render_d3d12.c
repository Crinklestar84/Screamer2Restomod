/* Direct3D 12 backend for render.h.
 *
 * Step 1 of the DXR plan (HANDOFF.md): reproduce the OpenGL backend
 * (render_gl.c) exactly, on D3D12. Same batching, same Glide state handling
 * (combine units, chroma key, alpha test, fog table, z / w depth), same
 * offscreen render targets at an integer multiple of the game resolution,
 * same polygon growth, LFB access, screenshots and port options overlay.
 *
 * This file is compiled WITH the Windows SDK headers (not the project's
 * minimal headers in win\include), see build.cmd. Shaders: d3d12_shaders.hlsl,
 * compiled by DXC at build time into build_win\d3d12_*.h.
 *
 * Frame model: NFRAMES command allocators / upload rings in flight. Every
 * per-draw datum (vertices, constants, texture uploads) goes through the
 * current frame's upload ring. Freed textures and their descriptor slots
 * are only recycled once the GPU has finished the frame that freed them.
 * Synchronous operations (LFB read, screenshot) submit and wait for idle.
 *
 * Debug: env S2D3DDEBUG=1 enables the D3D12 debug layer (messages go to the
 * log), S2D3DDEBUG=2 adds GPU-based validation. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "render.h"
#include "portmenu.h"
#include "runtime.h"

/* msvcrt's own (non-inline) sprintf; the UCRT stdio.h inlines are not linkable here */
int __cdecl sprintf(char *, const char *, ...);

void *host_window_open(int w, int h);
void host_video_size(int *w, int *h);
void host_pump(void);

#include "d3d12_vs_game.h"
#include "d3d12_ps_game.h"
#include "d3d12_vs_blit.h"
#include "d3d12_ps_blit.h"
#include "d3d12_vs_overlay.h"
#include "d3d12_ps_overlay.h"
#include "d3d12_cs_rtdebug.h"
#include "d3d12_cs_rtrefl.h"
#include "d3d12_cs_rtgi.h"

#define NFRAMES     2
#define NBACK       2
#define MAXTEX      4096
#define SLOT_DUMMY  (MAXTEX + 0)
#define SLOT_LFB    (MAXTEX + 1)
#define SLOT_RT0    (MAXTEX + 2)      /* +1 */
#define SLOT_FONT   (MAXTEX + 4)
#define SLOT_RTOUT_UAV (MAXTEX + 5)   /* DXR debug image */
#define SLOT_RTOUT_SRV (MAXTEX + 6)
#define SLOT_MASK   (MAXTEX + 7)      /* DXR: 3D-pixel mask (render target 1) */
#define SLOT_GI_UAV (MAXTEX + 8)      /* SK5: sky occlusion / bounce light buffer */
#define SLOT_GI_SRV (MAXTEX + 9)
#define NSLOTS      (MAXTEX + 10)
#define NSAMPLERS   16                /* clamp_s | clamp_t << 1 | linear_min << 2 | linear_mag << 3 */
#define SMP_LINEAR_CLAMP 15
#define SMP_NEAREST_CLAMP 3
#define UPLOAD_SIZE (16u << 20)
#define RT_FORMAT   DXGI_FORMAT_B8G8R8A8_UNORM
#define DS_FORMAT   DXGI_FORMAT_D32_FLOAT

typedef struct {
    int32_t cc0[4], cc1[4], ac0[4], ac1[4], tc0[4], tc1[4];
    float konst[4], chroma[4], fogcol[4], misc[4];
    float fogtab[64];
    int32_t ext[4];                    /* x: value for the DXR mask target (1 = opaque 3D) */
} DrawCB;                              /* matches cbuffer Draw in d3d12_shaders.hlsl */

typedef struct {
    ID3D12CommandAllocator *alloc;
    UINT64 done;                        /* fence value that marks this frame finished */
    ID3D12Resource *up; uint8_t *up_cpu; D3D12_GPU_VIRTUAL_ADDRESS up_gpu; UINT up_off;
    ID3D12Resource *dead[MAXTEX + 8]; int ndead;    /* released when the frame retires */
    int dead_slot[MAXTEX + 8]; int ndead_slot;
} Frame;

static ID3D12Device *dev;
static IDXGIFactory4 *factory;
static ID3D12CommandQueue *queue;
static ID3D12GraphicsCommandList *cl;
static IDXGISwapChain3 *swapchain; static ID3D12Resource *backbuf[NBACK]; static int sc_w, sc_h;
static ID3D12DescriptorHeap *rtv_heap, *dsv_heap, *srv_heap, *smp_heap;
static UINT rtv_inc, srv_inc, smp_inc;
static D3D12_CPU_DESCRIPTOR_HANDLE rtv0, dsv0, srv_cpu0, smp_cpu0;
static D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu0, smp_gpu0;
static ID3D12Resource *rtgt[2], *depth, *lfb_tex, *dummy_tex, *font_tex, *readback; static UINT64 readback_pitch;
static ID3D12RootSignature *rootsig;
static ID3D12PipelineState *pso_blit, *pso_overlay;
static ID3D12Fence *fence; static UINT64 fence_val; static HANDLE fence_ev;
static ID3D12InfoQueue *infoq;
static Frame frames[NFRAMES]; static int fi;

static ID3D12Resource *tex[MAXTEX]; static uint8_t slot_busy[MAXTEX];
/* DXR: per texture slot, a content hash (stable from run to run), size, average colour */
static struct { uint32_t hash, avg; uint16_t w, h; uint32_t *px; } tex_info[MAXTEX];   /* px: CPU copy (DXR mode 3, for the texture dump) */
static int dxr_keep_px;

static int W = 640, H = 480, S = 2, cur;      /* game size, internal scale, back buffer index */
static float fogtab[64], fogscale = 1.0f; static int halftex;
static int bound_rt = -1; static ID3D12PipelineState *bound_pso; static int bound_topo = -1;

static RVertex batch[16384]; static int nbatch, batch_line; static RState batch_st; static int batch_valid;
static int sky_log_left;   /* SK1 probe (env S2SKYPROBE): triangles still to log this frame */
static int tex_valid(int t);
static unsigned dxr_frame_no, lfb_frame_written;   /* menus: the LFB (background picture) written in the last frames */
static int batch_mask, cur_mask, rt_seen3d;     /* DXR mask code (5 car body, 4 native world, 3 game 3D with the reflective texture, 2 game 3D, 1 background, 0 HUD) of the batch / next draws; 3D drawn this frame */
extern int nr3_submitting;                       /* nrcam.c sets it while it draws the native world */
static int rt_mrt; static ID3D12Resource *rt_mask;   /* DXR mode 3: game pipelines also write the mask (render target 1) */

/* ------------------------------------------------------------------ helpers */
#define CHK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { LOG("d3d12: %s failed (%08lx)", #x, (unsigned long)hr_); return -1; } } while (0)

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(D3D12_CPU_DESCRIPTOR_HANDLE b, UINT inc, int i) { b.ptr += (SIZE_T)i * inc; return b; }
static D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(D3D12_GPU_DESCRIPTOR_HANDLE b, UINT inc, int i) { b.ptr += (UINT64)i * inc; return b; }

static void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b);
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before; b.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
}

static ID3D12Resource *mk_buf(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = heap;
    D3D12_RESOURCE_DESC d; memset(&d, 0, sizeof d);
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *r = NULL;
    HRESULT hr = ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &d, st, NULL, &IID_ID3D12Resource, (void **)&r);
    if (FAILED(hr)) { LOG("d3d12: buffer of %u bytes failed (%08lx)", (unsigned)size, (unsigned long)hr); return NULL; }
    return r;
}
static ID3D12Resource *mk_tex(int w, int h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d; memset(&d, 0, sizeof d);
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = (UINT64)w; d.Height = (UINT)h; d.DepthOrArraySize = 1;
    d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1; d.Flags = fl;
    ID3D12Resource *r = NULL;
    HRESULT hr = ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &d, st, cv, &IID_ID3D12Resource, (void **)&r);
    if (FAILED(hr)) { LOG("d3d12: texture %dx%d failed (%08lx)", w, h, (unsigned long)hr); return NULL; }
    return r;
}
static void make_srv(ID3D12Resource *r, DXGI_FORMAT f, int slot)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC v; memset(&v, 0, sizeof v);
    v.Format = f; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView(dev, r, &v, cpu_at(srv_cpu0, srv_inc, slot));
}

/* ------------------------------------------------------------------ GPU sync and frames */
static void poll_debug_messages(void)
{
    if (!infoq) return;
    static int logged;
    UINT64 n = ID3D12InfoQueue_GetNumStoredMessages(infoq);
    for (UINT64 i = 0; i < n && logged < 300; i++) {
        SIZE_T len = 0; ID3D12InfoQueue_GetMessage(infoq, i, NULL, &len);
        D3D12_MESSAGE *m = malloc(len);
        if (m && SUCCEEDED(ID3D12InfoQueue_GetMessage(infoq, i, m, &len)))
            { LOG("d3d12 debug [%d/%d]: %s", (int)m->Severity, (int)m->ID, m->pDescription); logged++; }
        free(m);
    }
    ID3D12InfoQueue_ClearStoredMessages(infoq);
}
static void check_removed(HRESULT hr, const char *what)
{
    static int once;
    if (SUCCEEDED(hr) || once) return;
    once = 1;
    LOG("d3d12: %s failed (%08lx), device removed reason %08lx", what, (unsigned long)hr,
        (unsigned long)ID3D12Device_GetDeviceRemovedReason(dev));
    poll_debug_messages();
}
static void wait_value(UINT64 v)
{
    if (ID3D12Fence_GetCompletedValue(fence) >= v) return;
    ID3D12Fence_SetEventOnCompletion(fence, v, fence_ev);
    WaitForSingleObject(fence_ev, 5000);
}
static void retire(Frame *f)
{
    for (int i = 0; i < f->ndead; i++) ID3D12Resource_Release(f->dead[i]);
    for (int i = 0; i < f->ndead_slot; i++) slot_busy[f->dead_slot[i]] = 0;
    f->ndead = f->ndead_slot = 0;
}
static void bind_rt(int i)
{
    D3D12_CPU_DESCRIPTOR_HANDLE r[2] = { cpu_at(rtv0, rtv_inc, i), cpu_at(rtv0, rtv_inc, 2 + NBACK) };
    ID3D12GraphicsCommandList_OMSetRenderTargets(cl, rt_mrt ? 2 : 1, r, FALSE, &dsv0);
    D3D12_VIEWPORT vp = { 0, 0, (float)(W * S), (float)(H * S), 0, 1 };
    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
    bound_rt = i;
}
/* reset the command list of the current frame and set the common state */
static void list_begin(void)
{
    Frame *f = &frames[fi];
    ID3D12CommandAllocator_Reset(f->alloc);
    ID3D12GraphicsCommandList_Reset(cl, f->alloc, NULL);
    ID3D12DescriptorHeap *heaps[2] = { srv_heap, smp_heap };
    ID3D12GraphicsCommandList_SetDescriptorHeaps(cl, 2, heaps);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, rootsig);
    bound_pso = NULL; bound_topo = -1;
    bind_rt(cur);
}
static void list_submit(void)
{
    HRESULT hr = ID3D12GraphicsCommandList_Close(cl);
    check_removed(hr, "Close");
    ID3D12CommandList *l = (ID3D12CommandList *)cl;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, &l);
    ID3D12CommandQueue_Signal(queue, fence, ++fence_val);
    frames[fi].done = fence_val;
}
/* mid-frame: run everything recorded so far, wait for the GPU, continue */
static void gpu_sync(void)
{
    list_submit();
    wait_value(fence_val);
    for (int i = 0; i < NFRAMES; i++) retire(&frames[i]);
    frames[fi].up_off = 0;
    list_begin();
    poll_debug_messages();
}
/* end of frame: submit, move to the next frame context */
static void next_frame(void)
{
    fi = (fi + 1) % NFRAMES;
    Frame *f = &frames[fi];
    wait_value(f->done);
    retire(f);
    f->up_off = 0;
    list_begin();
}

/* upload ring of the current frame. ring_reserve first (it may flush and
 * wait), then any number of ring_alloc that fit in the reservation. */
static void ring_reserve(UINT n)
{
    if (frames[fi].up_off + n + 1024 > UPLOAD_SIZE) gpu_sync();
}
static uint8_t *ring_alloc(UINT n, UINT align, D3D12_GPU_VIRTUAL_ADDRESS *gpu, UINT *offset)
{
    Frame *f = &frames[fi];
    UINT o = (f->up_off + align - 1) & ~(align - 1);
    f->up_off = o + n;
    if (gpu) *gpu = f->up_gpu + o;
    if (offset) *offset = o;
    return f->up_cpu + o;
}
/* copy pixels into a texture region through the ring */
static void tex_upload(ID3D12Resource *r, DXGI_FORMAT fmt, int bpp, int x, int y, int w, int h, const void *src, int src_pitch,
                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    UINT pitch = ((UINT)w * bpp + 255) & ~255u, off;
    ring_reserve(pitch * h + 512);
    uint8_t *p = ring_alloc(pitch * h, 512, NULL, &off);
    for (int j = 0; j < h; j++) memcpy(p + (size_t)j * pitch, (const uint8_t *)src + (size_t)j * src_pitch, (size_t)w * bpp);
    if (before != D3D12_RESOURCE_STATE_COPY_DEST) barrier(r, before, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION d, s; memset(&d, 0, sizeof d); memset(&s, 0, sizeof s);
    d.pResource = r; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; d.SubresourceIndex = 0;
    s.pResource = frames[fi].up; s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    s.PlacedFootprint.Offset = off; s.PlacedFootprint.Footprint.Format = fmt;
    s.PlacedFootprint.Footprint.Width = (UINT)w; s.PlacedFootprint.Footprint.Height = (UINT)h;
    s.PlacedFootprint.Footprint.Depth = 1; s.PlacedFootprint.Footprint.RowPitch = pitch;
    ID3D12GraphicsCommandList_CopyTextureRegion(cl, &d, (UINT)x, (UINT)y, 0, &s, NULL);
    barrier(r, D3D12_RESOURCE_STATE_COPY_DEST, after);
}
/* copy one of the render targets to the readback buffer and wait: returns the mapped pixels (BGRA, top row first) */
static const uint8_t *read_res(ID3D12Resource *r, D3D12_RESOURCE_STATES st, DXGI_FORMAT fmt)
{
    if (!readback) {
        readback_pitch = ((UINT64)W * S * 4 + 255) & ~(UINT64)255;
        readback = mk_buf(readback_pitch * H * S, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!readback) return NULL;
    }
    barrier(r, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION d, s; memset(&d, 0, sizeof d); memset(&s, 0, sizeof s);
    s.pResource = r; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.pResource = readback; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Footprint.Format = fmt; d.PlacedFootprint.Footprint.Width = (UINT)(W * S);
    d.PlacedFootprint.Footprint.Height = (UINT)(H * S); d.PlacedFootprint.Footprint.Depth = 1;
    d.PlacedFootprint.Footprint.RowPitch = (UINT)readback_pitch;
    ID3D12GraphicsCommandList_CopyTextureRegion(cl, &d, 0, 0, 0, &s, NULL);
    barrier(r, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
    gpu_sync();
    void *p = NULL; D3D12_RANGE rr = { 0, (SIZE_T)(readback_pitch * H * S) };
    if (FAILED(ID3D12Resource_Map(readback, 0, &rr, &p))) return NULL;
    return p;
}
static const uint8_t *read_rt(int i) { return read_res(rtgt[i], D3D12_RESOURCE_STATE_RENDER_TARGET, RT_FORMAT); }
static void read_rt_done(void) { D3D12_RANGE none = { 0, 0 }; ID3D12Resource_Unmap(readback, 0, &none); }

/* ------------------------------------------------------------------ pipeline states */
static const D3D12_INPUT_ELEMENT_DESC game_layout[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "OOZ",      0, DXGI_FORMAT_R32_FLOAT,          0, 8,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "OOW",      0, DXGI_FORMAT_R32_FLOAT,          0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
};
static const D3D12_INPUT_ELEMENT_DESC overlay_layout[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 8,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
};

static D3D12_BLEND blend_d3d(int f, int is_src)
{
    switch (f) {
    case 0: return D3D12_BLEND_ZERO; case 1: return D3D12_BLEND_SRC_ALPHA;
    case 2: return is_src ? D3D12_BLEND_DEST_COLOR : D3D12_BLEND_SRC_COLOR;
    case 3: return D3D12_BLEND_DEST_ALPHA; case 4: return D3D12_BLEND_ONE; case 5: return D3D12_BLEND_INV_SRC_ALPHA;
    case 6: return is_src ? D3D12_BLEND_INV_DEST_COLOR : D3D12_BLEND_INV_SRC_COLOR; case 7: return D3D12_BLEND_INV_DEST_ALPHA;
    case 15: return D3D12_BLEND_SRC_ALPHA_SAT; default: return D3D12_BLEND_ONE;
    }
}
/* everything GL sets with glEnable/glBlendFunc/glDepthFunc/... packed in a key */
#define K_BLEND   (1u << 0)
#define K_SRC(x)  ((uint32_t)(x) << 1)       /* 4 bits */
#define K_DST(x)  ((uint32_t)(x) << 5)       /* 4 bits */
#define K_DEPTH   (1u << 9)
#define K_FUNC(x) ((uint32_t)(x) << 10)      /* 3 bits, D3D func - 1 */
#define K_DWRITE  (1u << 13)
#define K_CMASK   (1u << 14)
#define K_AMASK   (1u << 15)
#define K_LINE    (1u << 16)
#define K_2D      (1u << 17)       /* DXR mask: a 2D draw (always updates the mask, blended by its alpha) */
#define K_MONLY   (1u << 18)       /* DXR mask only: no colour (native car glass, nrcam.c nr3_tri_glass) */

static uint32_t state_key(const RState *st, int line)
{
    static const int inv[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
    uint32_t k = 0;
    if (!(st->blend_src == 4 && st->blend_dst == 0)) k |= K_BLEND | K_SRC(st->blend_src & 15) | K_DST(st->blend_dst & 15);
    if (st->depth_mode) {
        int wbuf = st->depth_mode == 2 || st->depth_mode == 4;
        k |= K_DEPTH | K_FUNC(wbuf ? (st->depth_func & 7) : inv[st->depth_func & 7]);
        if (st->depth_mask) k |= K_DWRITE;
    }
    if (st->color_mask) k |= K_CMASK;
    if (st->alpha_mask) k |= K_AMASK;
    if (line) k |= K_LINE;
    return k;
}

static struct { uint32_t key; ID3D12PipelineState *pso; } pso_cache[512]; static int npso;
static ID3D12PipelineState *game_pso(uint32_t k)
{
    static int last = -1;
    if (last >= 0 && pso_cache[last].key == k) return pso_cache[last].pso;
    for (int i = 0; i < npso; i++) if (pso_cache[i].key == k) { last = i; return pso_cache[i].pso; }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d; memset(&d, 0, sizeof d);
    d.pRootSignature = rootsig;
    d.VS.pShaderBytecode = vs_game; d.VS.BytecodeLength = sizeof vs_game;
    d.PS.pShaderBytecode = ps_game; d.PS.BytecodeLength = sizeof ps_game;
    D3D12_RENDER_TARGET_BLEND_DESC *b = &d.BlendState.RenderTarget[0];
    b->BlendEnable = (k & K_BLEND) != 0;
    b->SrcBlend = blend_d3d((k >> 1) & 15, 1); b->DestBlend = blend_d3d((k >> 5) & 15, 0); b->BlendOp = D3D12_BLEND_OP_ADD;
    b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_ZERO; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b->LogicOp = D3D12_LOGIC_OP_NOOP;
    b->RenderTargetWriteMask = (UINT8)(((k & K_CMASK) ? (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE) : 0) |
                                       ((k & K_AMASK) ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0));
    if (k & K_MONLY) b->RenderTargetWriteMask = 0;
    d.SampleMask = 0xffffffffu;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = FALSE;
    d.DepthStencilState.DepthEnable = (k & K_DEPTH) != 0;
    d.DepthStencilState.DepthWriteMask = (k & K_DWRITE) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = (D3D12_COMPARISON_FUNC)(D3D12_COMPARISON_FUNC_NEVER + ((k >> 10) & 7));
    d.InputLayout.pInputElementDescs = game_layout; d.InputLayout.NumElements = 5;
    d.PrimitiveTopologyType = (k & K_LINE) ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1; d.RTVFormats[0] = RT_FORMAT; d.DSVFormat = DS_FORMAT; d.SampleDesc.Count = 1;
    if (rt_mrt) {   /* DXR mask: opaque colour writes replace it (painter's order = what is visible), blended ones keep it */
        d.NumRenderTargets = 2; d.RTVFormats[1] = DXGI_FORMAT_R8_UNORM; d.BlendState.IndependentBlendEnable = TRUE;
        D3D12_RENDER_TARGET_BLEND_DESC *b1 = &d.BlendState.RenderTarget[1];
        b1->SrcBlend = b1->SrcBlendAlpha = D3D12_BLEND_ONE; b1->DestBlend = b1->DestBlendAlpha = D3D12_BLEND_ZERO;
        b1->BlendOp = b1->BlendOpAlpha = D3D12_BLEND_OP_ADD; b1->LogicOp = D3D12_LOGIC_OP_NOOP;
        b1->RenderTargetWriteMask = ((k & K_2D) || !(k & K_BLEND)) && (k & K_CMASK) ? D3D12_COLOR_WRITE_ENABLE_RED : 0;
        if ((k & K_2D) && (k & K_BLEND)) { b1->BlendEnable = TRUE; b1->SrcBlend = D3D12_BLEND_SRC_ALPHA; b1->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; }
    }
    ID3D12PipelineState *p = NULL;
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(dev, &d, &IID_ID3D12PipelineState, (void **)&p);
    if (FAILED(hr)) { LOG("d3d12: pipeline state %05x failed (%08lx)", k, (unsigned long)hr); return NULL; }
    if (npso < (int)(sizeof pso_cache / sizeof *pso_cache)) { pso_cache[npso].key = k; pso_cache[npso].pso = p; last = npso++; }
    return p;
}
static int simple_pso(ID3D12PipelineState **out, const void *vs, size_t vsn, const void *ps, size_t psn,
                      const D3D12_INPUT_ELEMENT_DESC *il, UINT nil, int alpha_blend)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d; memset(&d, 0, sizeof d);
    d.pRootSignature = rootsig;
    d.VS.pShaderBytecode = vs; d.VS.BytecodeLength = vsn; d.PS.pShaderBytecode = ps; d.PS.BytecodeLength = psn;
    D3D12_RENDER_TARGET_BLEND_DESC *b = &d.BlendState.RenderTarget[0];
    b->BlendEnable = alpha_blend; b->SrcBlend = D3D12_BLEND_SRC_ALPHA; b->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOp = D3D12_BLEND_OP_ADD;
    b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_ZERO; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b->LogicOp = D3D12_LOGIC_OP_NOOP; b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = 0xffffffffu;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.InputLayout.pInputElementDescs = il; d.InputLayout.NumElements = nil;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1; d.RTVFormats[0] = RT_FORMAT; d.SampleDesc.Count = 1;
    CHK(ID3D12Device_CreateGraphicsPipelineState(dev, &d, &IID_ID3D12PipelineState, (void **)out));
    return 0;
}
static void set_pso(ID3D12PipelineState *p, int line)
{
    if (p != bound_pso) { ID3D12GraphicsCommandList_SetPipelineState(cl, p); bound_pso = p; }
    if (line != bound_topo) {
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(cl, line ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        bound_topo = line;
    }
}

/* ------------------------------------------------------------------ DXR (step 8)
 * DXR plan item 2: every frame, the 3D triangles the game drew are rebuilt
 * in camera space from the projected vertices (HANDOFF "Step 8 notes"):
 *   w = 1 / oow, X = (sx - 319) * w / 256, Y = (sy / 1.2 - 260) * w / 256, Z = w
 * (eye at the origin; any consistent centre / focal reprojects exactly, so
 * the intro and menu cameras line up too), then one BLAS + a TLAS with one
 * instance are built on the GPU.
 * BLAS geometry 0 = opaque triangles, geometry 1 = "masked" triangles
 * (chroma-keyed or alpha-tested texture: trees, fences, sprites), non-opaque:
 * the ray query tests their texel (RtMat: texture slot, uv, key, alpha test),
 * like the raster shader does. Blended (translucent) triangles are left out.
 * Triangle i of the frame: vertices rt_v[i], material rt_m[i], opaque ones
 * first (geometry 1's primitive p is triangle nopaque + p).
 * Switch: env S2DXR=1 (ini: `env S2DXR=1`) = build only, stats in the log;
 * S2DXR=2 = debug view: the frame is replaced by a ray-traced, textured and
 * normal-lit image of the rebuilt scene (d3d12_shaders.hlsl CSDebug).
 * S2DXR=3 = reflections (step 8c, CSReflect) composited onto the game frame:
 * the game pipelines also write a mask (render target 1, rt_mask: 1 where
 * the visible pixel is opaque 3D, 0 for 2D / HUD), upward-facing surfaces
 * (road) reflect with Fresnel, strength env S2REFL (default 0.25). */
#define DXR_MAXTRI  262144   /* the native whole-track view submits > 64k triangles; cars come after the world in a frame */
typedef struct {                      /* matches RtMat in d3d12_shaders.hlsl */
    int32_t tex;                      /* srv slot, -1 none */
    uint32_t flags;                   /* 1 chroma key, 2 alpha test, 4 clamp s, 8 clamp t */
    uint32_t chroma;                  /* 0x00RRGGBB */
    float tol;                        /* key tolerance (0..1) */
    float uv[6];                      /* per vertex, texture [0,1] space */
    uint32_t color;                   /* average vertex colour 0x00RRGGBB */
    uint32_t atest;                   /* alpha test func | ref << 8 */
    uint32_t nrm;                     /* NC5: 1 + index of its 3 smoothed vertex normals in rt_nb (native car triangles), 0 none */
} RtMat;
static int dxr_mode, dxr_ok;                    /* mode 0 off, 1 build, 2 debug view */
static ID3D12Device5 *dev5; static ID3D12GraphicsCommandList4 *cl4;
static ID3D12Resource *blas, *tlas, *rt_scratch, *rt_inst, *rt_out; static int rt_out_uav, rt_fresh;
static ID3D12Resource *rt_gi; static ID3D12PipelineState *pso_rtgi; static int gi_on = -1; static float gi_k[4];   /* SK5 (env S2GI strength, S2GIRANGE, S2GIRAYS; Shift+Insert) */
void gi_toggle_key(void) { if (gi_on >= 0) { gi_on = !gi_on; LOG("gi: sky occlusion / bounce light %s (Shift+Insert)", gi_on ? "on" : "off"); } }
static ID3D12RootSignature *rt_rootsig; static ID3D12PipelineState *pso_rtdebug, *pso_rtrefl; static float rt_strength = 0.25f;
static uint32_t refl_hash[64]; static int nrefl_hash, rt_road;     /* reflective textures (S2REFLTEX), road reflections on (S2REFLROAD) */
static float rt_win = 0.8f;   /* S2REFLWIN: window reflection strength */
static int rt_auto; static float rt_dark = 0.5f;   /* S2REFLAUTO=1: 128x128 textures drawn wrapped, no key (car tops); S2REFLDARK: on glass triangles, only where the game pixel (3x3 average) is darker than this: window, not pillar */
/* staging: [0] opaque, [1] masked */
static float *rt_v[2]; static RtMat *rt_m[2]; static int rt_n[2], rt_skipped, rt_blended;
static const float RT_CX = 319.0f, RT_CY = 260.0f, RT_F = 256.0f, RT_YS = 1.2f;

static void dxr_geom(D3D12_RAYTRACING_GEOMETRY_DESC *g, int masked, UINT nvert, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    memset(g, 0, sizeof *g);
    g->Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    g->Flags = masked ? D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    g->Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT; g->Triangles.VertexCount = nvert;
    g->Triangles.VertexBuffer.StartAddress = va; g->Triangles.VertexBuffer.StrideInBytes = 12;
}

static int dxr_init(void)
{
    const char *e = getenv("S2DXR");
    dxr_mode = e ? atoi(e) : 0;
    if (dxr_mode <= 0) { dxr_mode = 0; return 0; }
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5; memset(&o5, 0, sizeof o5);
    ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof o5);
    if (o5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) { LOG("dxr: needs DXR 1.1, off"); dxr_mode = 0; return 0; }
    CHK(ID3D12Device_QueryInterface(dev, &IID_ID3D12Device5, (void **)&dev5));
    CHK(ID3D12GraphicsCommandList_QueryInterface(cl, &IID_ID3D12GraphicsCommandList4, (void **)&cl4));
    /* sizes for the largest frame (both geometries full), allocated once */
    D3D12_RAYTRACING_GEOMETRY_DESC g[2];
    dxr_geom(&g[0], 0, DXR_MAXTRI * 3, 0); dxr_geom(&g[1], 1, DXR_MAXTRI * 3, 0);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in; memset(&in, 0, sizeof in);
    in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL; in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD; in.NumDescs = 2; in.pGeometryDescs = g;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pb, pt;
    ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(dev5, &in, &pb);
    in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL; in.NumDescs = 2; in.InstanceDescs = 0;   /* + SK4b static world */
    ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(dev5, &in, &pt);
    UINT64 scratch = pb.ScratchDataSizeInBytes > pt.ScratchDataSizeInBytes ? pb.ScratchDataSizeInBytes : pt.ScratchDataSizeInBytes;
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d; memset(&d, 0, sizeof d);
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    d.Width = pb.ResultDataMaxSizeInBytes;
    CHK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, NULL, &IID_ID3D12Resource, (void **)&blas));
    d.Width = pt.ResultDataMaxSizeInBytes;
    CHK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, NULL, &IID_ID3D12Resource, (void **)&tlas));
    d.Width = scratch;
    CHK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&rt_scratch));
    rt_inst = mk_buf(sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!rt_inst) return -1;
    {   D3D12_RAYTRACING_INSTANCE_DESC *id = NULL; D3D12_RANGE none = { 0, 0 };
        CHK(ID3D12Resource_Map(rt_inst, 0, &none, (void **)&id));
        memset(id, 0, sizeof *id);
        id->Transform[0][0] = id->Transform[1][1] = id->Transform[2][2] = 1.0f;
        id->InstanceMask = 0xff; id->AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas);
        ID3D12Resource_Unmap(rt_inst, 0, NULL); }
    for (int k = 0; k < 2; k++) {
        rt_v[k] = malloc(sizeof(float) * 9 * DXR_MAXTRI); rt_m[k] = malloc(sizeof(RtMat) * DXR_MAXTRI);
        if (!rt_v[k] || !rt_m[k]) return -1;
    }
    /* debug view: output image, compute root signature, PSO */
    rt_out = mk_tex(W * S, H * S, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL);
    if (!rt_out) return -1;
    rt_out_uav = 1;
    {   D3D12_UNORDERED_ACCESS_VIEW_DESC u; memset(&u, 0, sizeof u);
        u.Format = DXGI_FORMAT_R8G8B8A8_UNORM; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        ID3D12Device_CreateUnorderedAccessView(dev, rt_out, NULL, &u, cpu_at(srv_cpu0, srv_inc, SLOT_RTOUT_UAV));
        make_srv(rt_out, DXGI_FORMAT_R8G8B8A8_UNORM, SLOT_RTOUT_SRV); }
    {   D3D12_DESCRIPTOR_RANGE r_uav = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 1, 0 };
        D3D12_DESCRIPTOR_RANGE r_tex = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, MAXTEX + 2, 0, 2, 0 };    /* all game textures: srv heap slots 0.., + the dummy and the LFB (menus: the background the cars' reflections see) */
        D3D12_DESCRIPTOR_RANGE r_frame = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 1, 0 }, r_mask = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4, 1, 0 };
        D3D12_ROOT_PARAMETER p[13]; memset(p, 0, sizeof p);
        p[12].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[12].Descriptor.ShaderRegister = 8; p[12].Descriptor.RegisterSpace = 1;   /* NC5 smoothed car normals */
        static D3D12_DESCRIPTOR_RANGE r_giu = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 1, 0 }, r_gis = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 7, 1, 0 };   /* SK5: u1 / t7 the GI buffer */
        p[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[10].DescriptorTable.NumDescriptorRanges = 1; p[10].DescriptorTable.pDescriptorRanges = &r_giu;
        p[11].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[11].DescriptorTable.NumDescriptorRanges = 1; p[11].DescriptorTable.pDescriptorRanges = &r_gis;
        p[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[8].Descriptor.ShaderRegister = 5; p[8].Descriptor.RegisterSpace = 1;   /* SK4b static world vertices */
        p[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[9].Descriptor.ShaderRegister = 6; p[9].Descriptor.RegisterSpace = 1;   /* SK4b static world materials */
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[0].Descriptor.ShaderRegister = 0; p[0].Descriptor.RegisterSpace = 1;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[1].Descriptor.ShaderRegister = 1; p[1].Descriptor.RegisterSpace = 1;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[2].DescriptorTable.NumDescriptorRanges = 1; p[2].DescriptorTable.pDescriptorRanges = &r_uav;
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[3].Constants.ShaderRegister = 0; p[3].Constants.RegisterSpace = 1; p[3].Constants.Num32BitValues = 44;   /* + SK3 sky: rsky, rsky2, rskyc */
        p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[4].Descriptor.ShaderRegister = 2; p[4].Descriptor.RegisterSpace = 1;
        p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[5].DescriptorTable.NumDescriptorRanges = 1; p[5].DescriptorTable.pDescriptorRanges = &r_tex;
        D3D12_STATIC_SAMPLER_DESC ss[3]; memset(ss, 0, sizeof ss);   /* s0 point wrap, s1 point clamp (texel tests), s2 linear wrap (sky env in reflections) */
        for (int k = 0; k < 3; k++) {
            ss[k].Filter = k == 2 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT; ss[k].MaxLOD = D3D12_FLOAT32_MAX; ss[k].ShaderRegister = (UINT)k; ss[k].RegisterSpace = 1;
            ss[k].AddressU = ss[k].AddressV = ss[k].AddressW = k == 1 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            ss[k].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        p[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[6].DescriptorTable.NumDescriptorRanges = 1; p[6].DescriptorTable.pDescriptorRanges = &r_frame;
        p[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[7].DescriptorTable.NumDescriptorRanges = 1; p[7].DescriptorTable.pDescriptorRanges = &r_mask;
        D3D12_ROOT_SIGNATURE_DESC rd; memset(&rd, 0, sizeof rd); rd.NumParameters = 13; rd.pParameters = p; rd.NumStaticSamplers = 3; rd.pStaticSamplers = ss;
        ID3DBlob *blob = NULL, *err = NULL;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) { LOG("dxr: root signature: %s", err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?"); return -1; }
        CHK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&rt_rootsig));
        ID3D10Blob_Release(blob); }
    {   D3D12_COMPUTE_PIPELINE_STATE_DESC cd; memset(&cd, 0, sizeof cd);
        cd.pRootSignature = rt_rootsig; cd.CS.pShaderBytecode = cs_rtdebug; cd.CS.BytecodeLength = sizeof cs_rtdebug;
        CHK(ID3D12Device_CreateComputePipelineState(dev, &cd, &IID_ID3D12PipelineState, (void **)&pso_rtdebug));
        cd.CS.pShaderBytecode = cs_rtrefl; cd.CS.BytecodeLength = sizeof cs_rtrefl;
        CHK(ID3D12Device_CreateComputePipelineState(dev, &cd, &IID_ID3D12PipelineState, (void **)&pso_rtrefl));
        cd.CS.pShaderBytecode = cs_rtgi; cd.CS.BytecodeLength = sizeof cs_rtgi;
        CHK(ID3D12Device_CreateComputePipelineState(dev, &cd, &IID_ID3D12PipelineState, (void **)&pso_rtgi)); }
    {   /* SK5 GI buffer: rgb = indirect light factor, a = view distance (denoise guide) */
        rt_gi = mk_tex(W * S, H * S, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL);
        if (!rt_gi) return -1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u; memset(&u, 0, sizeof u); u.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        ID3D12Device_CreateUnorderedAccessView(dev, rt_gi, NULL, &u, cpu_at(srv_cpu0, srv_inc, SLOT_GI_UAV));
        make_srv(rt_gi, DXGI_FORMAT_R16G16B16A16_FLOAT, SLOT_GI_SRV);
        const char *e = getenv("S2GI"); gi_k[0] = e ? (float)atof(e) : 0.6f; e = getenv("S2GIRANGE"); gi_k[1] = e ? (float)atof(e) : 1500.0f;
        e = getenv("S2GIRAYS"); int nr = e ? atoi(e) : 2; gi_k[2] = (float)(nr < 1 ? 1 : nr > 16 ? 16 : nr); gi_on = gi_k[0] > 0;
        LOG("gi: sky occlusion + bounce light, strength %.2f (S2GI), range %.0f (S2GIRANGE), %d rays (S2GIRAYS), Shift+Insert = on / off", gi_k[0], gi_k[1], (int)gi_k[2]); }
    if (dxr_mode == 3) {   /* reflections: the game pipelines also write the 3D mask (render target 1) */
        D3D12_CLEAR_VALUE cv; memset(&cv, 0, sizeof cv); cv.Format = DXGI_FORMAT_R8_UNORM;
        rt_mask = mk_tex(W * S, H * S, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        if (!rt_mask) return -1;
        ID3D12Device_CreateRenderTargetView(dev, rt_mask, NULL, cpu_at(rtv0, rtv_inc, 2 + NBACK));
        make_srv(rt_mask, DXGI_FORMAT_R8_UNORM, SLOT_MASK);
        float zero[4] = { 0, 0, 0, 0 };
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_at(rtv0, rtv_inc, 2 + NBACK), zero, 0, NULL);
        const char *e2 = getenv("S2REFL"); if (e2) rt_strength = (float)atof(e2);
        rt_road = getenv("S2REFLROAD") && atoi(getenv("S2REFLROAD")) != 0;
        rt_auto = getenv("S2REFLAUTO") && atoi(getenv("S2REFLAUTO")) != 0;
        if (getenv("S2REFLDARK")) rt_dark = (float)atof(getenv("S2REFLDARK"));
        if (getenv("S2REFLWIN")) rt_win = (float)atof(getenv("S2REFLWIN"));
        dxr_keep_px = 1;
        {   const char *l = getenv("S2REFLTEX");
            while (l && *l && nrefl_hash < 64) {     /* hex words, any separator */
                uint32_t v = 0; int nd = 0;
                for (; *l; l++) { int c = *l, x = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; if (x < 0) break; v = v << 4 | (uint32_t)x; nd++; }
                if (nd) refl_hash[nrefl_hash++] = v;
                if (*l) l++;
            } }
        rt_mrt = 1;
        LOG("dxr: reflections on, strength %.2f (env S2REFL), %d reflective textures (S2REFLTEX), auto %d (S2REFLAUTO), dark %.2f (S2REFLDARK), windows %.2f (S2REFLWIN), road %d (S2REFLROAD)", rt_strength, nrefl_hash, rt_auto, rt_dark, rt_win, rt_road);
    }
    dxr_ok = 1;
    LOG("dxr: on (mode %d), BLAS max %u KB, TLAS %u KB, scratch %u KB", dxr_mode,
        (unsigned)(pb.ResultDataMaxSizeInBytes >> 10), (unsigned)(pt.ResultDataMaxSizeInBytes >> 10), (unsigned)(scratch >> 10));
    return 0;
}

/* reflective textures (car windows, step 8c): env S2REFLTEX = content hashes
 * (hex, comma separated, from the "dxr dump" lines); RtMat flag 16.
 * env S2REFLROAD=1 also makes upward-facing surfaces (road) reflect. */
extern volatile int shot_request;
/* "dxr dump": at each screenshot, the textures of that frame, to find the car / window ones */
typedef struct { int tex; uint32_t flags; int ntri; float x0, y0, x1, y1, wmin; double r, g, b; } RtDump;
static RtDump rt_dump[512]; static int nrt_dump;
static void dxr_dump_add(int texslot, uint32_t flags, const RVertex *v)
{
    int i;
    for (i = 0; i < nrt_dump; i++) if (rt_dump[i].tex == texslot && rt_dump[i].flags == flags) break;
    if (i == nrt_dump) {
        if (nrt_dump >= 512) return;
        RtDump *d = &rt_dump[nrt_dump++]; memset(d, 0, sizeof *d);
        d->tex = texslot; d->flags = flags; d->x0 = d->y0 = 1e9f; d->x1 = d->y1 = -1e9f; d->wmin = 1e9f;
    }
    RtDump *d = &rt_dump[i]; d->ntri++;
    for (int j = 0; j < 3; j++) {
        if (v[j].x < d->x0) d->x0 = v[j].x; if (v[j].x > d->x1) d->x1 = v[j].x;
        if (v[j].y < d->y0) d->y0 = v[j].y; if (v[j].y > d->y1) d->y1 = v[j].y;
        float w = 1.0f / v[j].oow; if (w < d->wmin) d->wmin = w;
        d->r += v[j].r / 3; d->g += v[j].g / 3; d->b += v[j].b / 3;
    }
}
/* texture dump: <shot dir>\tex_<hash>.bmp, once per texture (CREATE_NEW) */
extern char shot_dir[];
static void dxr_dump_tex(int t)
{
    if (t < 0 || !tex_info[t].px) return;
    char p[600]; int w = tex_info[t].w, h = tex_info[t].h;
    sprintf(p, "%s\\tex_%08x.bmp", shot_dir, tex_info[t].hash);
    HANDLE f = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    uint32_t sz = 54 + (uint32_t)w * h * 4;
    uint8_t hd[54]; memset(hd, 0, sizeof hd); hd[0] = 'B'; hd[1] = 'M';
    memcpy(hd + 2, &sz, 4); hd[10] = 54; hd[14] = 40;
    memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 32;
    DWORD wr; WriteFile(f, hd, 54, &wr, NULL);
    for (int y = h - 1; y >= 0; y--) WriteFile(f, tex_info[t].px + (size_t)y * w, (DWORD)w * 4, &wr, NULL);   /* BGRA little-endian = argb */
    CloseHandle(f);
}
static void dxr_dump_log(void)
{
    for (int i = 0; i < nrt_dump; i++) if (rt_dump[i].wmin < 3000 || rt_dump[i].flags == 0) dxr_dump_tex(rt_dump[i].tex);
    LOG("dxr dump: %d textures in this frame (hash size avg-rgb | flags tris screen-box min-w vertex-rgb)", nrt_dump);
    for (int i = 0; i < nrt_dump; i++) {
        RtDump *d = &rt_dump[i]; int t = d->tex;
        LOG("dxr dump: tex %08x %dx%d avg %06x | fl %x tris %d box %.0f,%.0f-%.0f,%.0f w %.0f vcol %02x%02x%02x",
            t >= 0 ? tex_info[t].hash : 0, t >= 0 ? tex_info[t].w : 0, t >= 0 ? tex_info[t].h : 0, t >= 0 ? tex_info[t].avg : 0,
            d->flags, d->ntri, d->x0, d->y0, d->x1, d->y1, d->wmin,
            (int)(d->r / d->ntri) & 255, (int)(d->g / d->ntri) & 255, (int)(d->b / d->ntri) & 255);
    }
    nrt_dump = 0;
}

/* every triangle batch the game draws: keep the 3D ones, in camera space */
extern int nr3_tri_rtonly;
static void dxr_capture(const RState *st, const RVertex *v, int n)
{
    if (!dxr_ok) return;
    /* the game draws without a depth buffer (it sorts its polygons): 3D vertices
       are told apart by their w (> 1); 2D / HUD vertices have oow = 1 */
    if (!st->color_mask) return;   /* depth-only draws (native dark car glass, 2nd pass) are invisible */
    int panel = 0;   /* native car painted panels (blended by their texture alpha, over the body): in the ray structure with an alpha test, else camera rays went through the body to the far side (its wheels showed through shadows / reflections) */
    { extern int nr3_tri_panel; if (nr3_tri_panel && st->blend_src == 1 && st->blend_dst == 5 && st->tex >= 0 && st->tex < MAXTEX && tex[st->tex]) panel = 1; }
    if (!panel && !(st->blend_src == 4 && st->blend_dst == 0)) { rt_blended += n / 3; return; }
    int tex_ok = st->tex >= 0 && st->tex < MAXTEX && tex[st->tex];
    uint32_t flags = 0;
    if (tex_ok && st->chroma_on && st->cc_oth == 1) flags |= 1;
    if (tex_ok && st->alpha_test_func != 7 && st->ac_oth == 1) flags |= 2;
    if (st->clamp_s) flags |= 4;
    if (st->clamp_t) flags |= 8;
    if (tex_ok) for (int h = 0; h < nrefl_hash; h++) if (tex_info[st->tex].hash == refl_hash[h]) { flags |= 16; break; }
    if (tex_ok && rt_auto && !(flags & 15) && tex_info[st->tex].w == 128 && tex_info[st->tex].h == 128) flags |= 16;
    { extern int nr3_tri_glass; if (nr3_tri_glass) flags |= 16; }   /* native car glass (mask only on screen): reflective */
    { extern int nr3_tri_car, nr3_tri_glass, nr3_car_id, nr3_car_dark; if (nr3_tri_car || nr3_tri_glass || panel) flags |= 32u | (uint32_t)(nr3_car_id & 255) << 8 | (nr3_car_dark ? 64u : 0u); }   /* + 64: the car is in a tunnel (no sky in its reflections) */   /* native car triangle: shadow caster when only the cars cast (nrcam.c nr_shadow_cars) */
    if (panel) flags |= 2;
    { extern int nr3_tri_metal; if (nr3_tri_metal && (flags & 32)) flags |= 0x20000u; }   /* NC5: chrome (wheel rim faces, nrcam.c) */
    if (nr3_tri_rtonly) flags |= 128;   /* ray structure only (car back faces, out-of-view world casters): camera rays skip them (shader rt_trace_m), so they go through the any-hit test (geometry 1) */
    int k = (flags & 3) || (flags & 128) ? 1 : 0;
    for (int i = 0; i + 2 < n; i += 3) {
        if (rt_n[0] + rt_n[1] >= DXR_MAXTRI) { rt_skipped++; continue; }
        float *o = rt_v[k] + (size_t)rt_n[k] * 9; RtMat *m = &rt_m[k][rt_n[k]]; int bad = 0;
        float r = 0, gr = 0, b = 0;
        for (int j = 0; j < 3; j++) {
            const RVertex *p = &v[i + j];
            if (!(p->oow > 1e-7f || (nr3_tri_rtonly && p->oow < -1e-7f)) || p->oow >= 0.999f) { bad = 1; break; }   /* SK4: ray-structure-only world casters may lie behind the camera (w < 0) */
            float w = 1.0f / p->oow;
            o[j * 3 + 0] = (p->x - RT_CX) * w / RT_F;
            o[j * 3 + 1] = (p->y / RT_YS - RT_CY) * w / RT_F;
            o[j * 3 + 2] = w;
            m->uv[j * 2] = p->sow * w; m->uv[j * 2 + 1] = p->tow * w;
            r += p->r; gr += p->g; b += p->b;
        }
        /* a NaN / infinite / absurd vertex in the ray structure can hang the GPU (device removed, black screen): drop it */
        if (!bad) for (int j = 0; j < 9; j++) if (!(__builtin_fabsf(o[j]) < 1e7f)) { bad = 1; static unsigned nb; if (nb++ < 5) LOG("dxr: triangle with a bad vertex left out (%g)", o[j]); break; }
        if (bad) { rt_skipped++; continue; }
        if (shot_request) dxr_dump_add(tex_ok ? st->tex : -1, flags, v + i);
        m->tex = tex_ok ? st->tex : -1; m->flags = flags; m->chroma = st->chroma_rgb;
        m->tol = (tex_ok && st->tex_fmt >= 10 && st->tex_fmt <= 12 ? 12.5f : 4.5f) / 255.f;
        {   int R = (int)(r / 3), G = (int)(gr / 3), B = (int)(b / 3);
            R = R < 0 ? 0 : R > 255 ? 255 : R; G = G < 0 ? 0 : G > 255 ? 255 : G; B = B < 0 ? 0 : B > 255 ? 255 : B;
            m->color = (uint32_t)(R << 16 | G << 8 | B); }
        m->atest = panel ? 6u | 128u << 8 : (uint32_t)st->alpha_test_func | (uint32_t)st->alpha_ref << 8;   /* panels: alpha >= 128 */
        m->nrm = 0;
        rt_n[k]++;
    }
}

static void flush(void);
/* SK4b static world (2026-12-08): the whole track's world triangles, in world space, built once per track into their own
 * BLAS (nrcam.c nr3_static_build). Each frame the TLAS holds the frame's BLAS (instance 0, mask 1: what the frame draws,
 * camera space) and this one (instance 1, mask 2) placed by the world -> ray camera transform (nrcam.c nr_static_xform).
 * Camera rays (what the screen shows) trace mask 1 only; shadow / reflection rays see both, so out-of-view casters and
 * roofs are complete. Triangle ids of instance 1 carry bit 31 (shader rt_m). */
static ID3D12Resource *st_blas, *st_vb, *st_mb, *st_scratch; static int st_n0, st_n1, st_pending, st_ok;
static ID3D12Resource *mk_uavbuf(UINT64 size, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d; memset(&d, 0, sizeof d);
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource *r = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &d, st, NULL, &IID_ID3D12Resource, (void **)&r))) return NULL;
    return r;
}
static void st_drop(ID3D12Resource **r) { if (*r) { Frame *f = &frames[fi]; if (f->ndead < MAXTEX + 8) f->dead[f->ndead++] = *r; else ID3D12Resource_Release(*r); *r = NULL; } }
int dxr_static_world(const float *v, const void *mats, int n0, int n1)   /* v: 9 floats per triangle, mats: RtMat (nrcam.c S2RtMat), opaque first */
{
    if (!dxr_ok) return 0;
    flush();
    st_drop(&st_blas); st_drop(&st_vb); st_drop(&st_mb); st_drop(&st_scratch); st_ok = st_pending = 0;
    int n = n0 + n1; if (n <= 0) return 0;
    st_vb = mk_buf((UINT64)n * 36, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    st_mb = mk_buf((UINT64)n * sizeof(RtMat), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!st_vb || !st_mb) return 0;
    D3D12_RANGE none = { 0, 0 }; void *p = NULL;
    if (SUCCEEDED(ID3D12Resource_Map(st_vb, 0, &none, &p))) { memcpy(p, v, (size_t)n * 36); ID3D12Resource_Unmap(st_vb, 0, NULL); }
    if (SUCCEEDED(ID3D12Resource_Map(st_mb, 0, &none, &p))) { memcpy(p, mats, (size_t)n * sizeof(RtMat)); ID3D12Resource_Unmap(st_mb, 0, NULL); }
    D3D12_GPU_VIRTUAL_ADDRESS va = ID3D12Resource_GetGPUVirtualAddress(st_vb);
    D3D12_RAYTRACING_GEOMETRY_DESC g[2]; int ng = 0;
    if (n0) dxr_geom(&g[ng++], 0, (UINT)n0 * 3, va);
    if (n1) dxr_geom(&g[ng++], 1, (UINT)n1 * 3, va + (UINT64)n0 * 36);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in; memset(&in, 0, sizeof in);
    in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL; in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE; in.NumDescs = (UINT)ng; in.pGeometryDescs = g;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pb; ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(dev5, &in, &pb);
    st_blas = mk_uavbuf(pb.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    st_scratch = mk_uavbuf(pb.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!st_blas || !st_scratch) { LOG("dxr: static world: out of memory"); return 0; }
    st_n0 = n0; st_n1 = n1; st_pending = 1;
    LOG("dxr: static world: %d opaque + %d masked triangles, BLAS %u KB", n0, n1, (unsigned)(pb.ResultDataMaxSizeInBytes >> 10));
    return 1;
}
int dxr_static_on(void) { return st_ok || st_pending; }
static void st_build(void)
{
    D3D12_GPU_VIRTUAL_ADDRESS va = ID3D12Resource_GetGPUVirtualAddress(st_vb);
    D3D12_RAYTRACING_GEOMETRY_DESC g[2]; int ng = 0;
    if (st_n0) dxr_geom(&g[ng++], 0, (UINT)st_n0 * 3, va);
    if (st_n1) dxr_geom(&g[ng++], 1, (UINT)st_n1 * 3, va + (UINT64)st_n0 * 36);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd; memset(&bd, 0, sizeof bd);
    bd.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL; bd.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    bd.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE; bd.Inputs.NumDescs = (UINT)ng; bd.Inputs.pGeometryDescs = g;
    bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st_blas);
    bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st_scratch);
    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl4, &bd, 0, NULL);
    D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b); b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = st_blas;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
    st_pending = 0; st_ok = 1;
}

/* NC5 (2026-12-09): smoothed vertex normals for the native car triangles (flag 32, not the ray-structure-only back faces).
 * The car models are low-poly: with flat triangle normals the paint reflections and highlights showed every facet.
 * Corners are welded by position (camera space, 1/8 unit) within one car; a corner's normal = the area-weighted sum
 * of the faces at that point whose normal is within the crease angle of its own face (env S2CARCREASE, degrees,
 * default 40; S2CARSMOOTH=0 = off). Face normals are turned toward the camera (every drawn car face is a front face).
 * Output: rt_nb, 9 floats per car triangle (3 unit normals), RtMat.nrm = 1 + index. */
static float *rt_nb; static int rt_nbn, rt_nbcap;
typedef struct { int32_t q[3]; int32_t car; int head; } SmCell;
static void dxr_smooth_cars(void)
{
    static int on = -1; static float cosc = 0.766f;
    if (on < 0) { const char *e = getenv("S2CARSMOOTH"); on = e ? atoi(e) : 1; e = getenv("S2CARCREASE"); float a = e ? (float)atof(e) : 40.0f;
        { double x = a * 3.14159265358979 / 180.0, t = 1, c = 1; for (int i = 1; i < 12; i++) { t *= -x * x / ((2 * i - 1) * (2 * i)); c += t; } cosc = (float)c; }   /* cos (no cosf in our msvcrt) */ LOG("nc5: car normals %s (S2CARSMOOTH), crease %.0f degrees (S2CARCREASE)", on ? "smoothed" : "flat", a); }
    rt_nbn = 0;
    if (!on) return;
    int nc = 0;
    for (int k = 0; k < 2; k++) for (int i = 0; i < rt_n[k]; i++) if ((rt_m[k][i].flags & (32u | 128u)) == 32u) nc++;
    if (!nc) return;
    if (nc > 65536) nc = 65536;
    if (nc > rt_nbcap) { free(rt_nb); rt_nbcap = nc + 4096; rt_nb = malloc(sizeof(float) * 9 * (size_t)rt_nbcap); if (!rt_nb) { rt_nbcap = 0; return; } }
    static int *cnext, *cgrp; static float *fn; static SmCell *tab; static int ccap;   /* per corner: next corner at the same point, its cell, face normal + length */
    enum { TB = 1 << 18 };
    if (3 * nc > ccap) { free(cnext); free(cgrp); free(fn); ccap = 3 * (nc + 4096);
        cnext = malloc(sizeof(int) * ccap); cgrp = malloc(sizeof(int) * ccap); fn = malloc(sizeof(float) * 4 * ccap); }
    if (!tab) tab = malloc(sizeof(SmCell) * TB);
    if (!cnext || !cgrp || !fn || !tab) { ccap = 0; return; }
    for (int t = 0; t < TB; t++) tab[t].head = -1;
    int n = 0;   /* car triangles */
    for (int k = 0; k < 2 && n < nc; k++) for (int i = 0; i < rt_n[k] && n < nc; i++) {
        RtMat *m = &rt_m[k][i]; if ((m->flags & (32u | 128u)) != 32u) continue;
        const float *v = rt_v[k] + (size_t)i * 9;
        float e1[3] = { v[3] - v[0], v[4] - v[1], v[5] - v[2] }, e2[3] = { v[6] - v[0], v[7] - v[1], v[8] - v[2] };
        float f[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
        float c[3] = { v[0] + v[3] + v[6], v[1] + v[4] + v[7], v[2] + v[5] + v[8] };
        if (f[0] * c[0] + f[1] * c[1] + f[2] * c[2] > 0) { f[0] = -f[0]; f[1] = -f[1]; f[2] = -f[2]; }   /* toward the camera */
        float l = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        int car = (int)((m->flags >> 8) & 255);
        for (int j = 0; j < 3; j++) {
            int cc = 3 * n + j;
            fn[4 * cc] = f[0]; fn[4 * cc + 1] = f[1]; fn[4 * cc + 2] = f[2]; fn[4 * cc + 3] = l;
            int32_t q[3]; for (int a = 0; a < 3; a++) q[a] = (int32_t)floor(v[3 * j + a] * 8.0 + 0.5);
            uint32_t h = (uint32_t)q[0] * 73856093u ^ (uint32_t)q[1] * 19349663u ^ (uint32_t)q[2] * 83492791u ^ (uint32_t)car * 2654435761u;
            int t = (int)(h & (TB - 1)), probe = 0;
            while (tab[t].head >= 0 && !(tab[t].q[0] == q[0] && tab[t].q[1] == q[1] && tab[t].q[2] == q[2] && tab[t].car == car) && probe < 64) { t = (t + 1) & (TB - 1); probe++; }
            if (probe >= 64) { cnext[cc] = -1; cgrp[cc] = -1; continue; }   /* table crowded: this corner keeps its face normal */
            if (tab[t].head < 0) { tab[t].q[0] = q[0]; tab[t].q[1] = q[1]; tab[t].q[2] = q[2]; tab[t].car = car; }
            cnext[cc] = tab[t].head; tab[t].head = cc; cgrp[cc] = t;
        }
        m->nrm = (uint32_t)n + 1u; n++;
    }
    for (int cc = 0; cc < 3 * n; cc++) {
        float *o = rt_nb + (size_t)cc * 3; const float *me = &fn[4 * cc];
        float s[3] = { me[0], me[1], me[2] };
        if (me[3] > 0 && cgrp[cc] >= 0) {
            s[0] = s[1] = s[2] = 0;
            for (int c2 = tab[cgrp[cc]].head; c2 >= 0; c2 = cnext[c2]) { const float *o2 = &fn[4 * c2]; if (o2[3] <= 0) continue;
                if (c2 == cc || (me[0] * o2[0] + me[1] * o2[1] + me[2] * o2[2]) >= cosc * me[3] * o2[3]) { s[0] += o2[0]; s[1] += o2[1]; s[2] += o2[2]; } }
        }
        float l = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]); if (l < 1e-20f) { s[0] = 0; s[1] = -1; s[2] = 0; l = 1; }
        o[0] = s[0] / l; o[1] = s[1] / l; o[2] = s[2] / l;
    }
    rt_nbn = n;
    { static int nl; if (nl < 3 && n > 0) { nl++; LOG("nc5: %d car triangles smoothed this frame", n); } }
}

/* end of the game frame (before the buffer flip): build BLAS + TLAS, debug view */
static void dxr_frame(void)
{
    dxr_frame_no++;
    if (!dxr_ok) return;
    static int nframes, max_tri; static double sum_tri, sum_masked;
    dxr_smooth_cars();   /* NC5: before the counts are reset and the materials copied (it sets RtMat.nrm) */
    int n0 = rt_n[0], n1 = rt_n[1], ntri = n0 + n1;
    nframes++; sum_tri += ntri; sum_masked += n1; if (ntri > max_tri) max_tri = ntri;
    if (nframes % 500 == 0)
        LOG("dxr: %d frames, triangles per frame avg %.0f (masked %.0f) max %d, last frame %d + %d masked (%d blended left out, %d skipped)",
            nframes, sum_tri / nframes, sum_masked / nframes, max_tri, n0, n1, rt_blended, rt_skipped);
    rt_skipped = rt_blended = 0; rt_n[0] = rt_n[1] = 0; rt_fresh = 0;
    if (nrt_dump) dxr_dump_log();
    if (!ntri) return;
    UINT vbytes = (UINT)ntri * 36, mbytes = (UINT)ntri * sizeof(RtMat), nbytes = (UINT)(rt_nbn > 0 ? rt_nbn : 1) * 36;
    ring_reserve(vbytes + mbytes + nbytes + 2048);
    D3D12_GPU_VIRTUAL_ADDRESS vgpu, mgpu;
    uint8_t *vp = ring_alloc(vbytes, 256, &vgpu, NULL);
    memcpy(vp, rt_v[0], (size_t)n0 * 36); memcpy(vp + (size_t)n0 * 36, rt_v[1], (size_t)n1 * 36);
    uint8_t *mp = ring_alloc(mbytes, 256, &mgpu, NULL);
    memcpy(mp, rt_m[0], (size_t)n0 * sizeof(RtMat)); memcpy(mp + (size_t)n0 * sizeof(RtMat), rt_m[1], (size_t)n1 * sizeof(RtMat));
    D3D12_GPU_VIRTUAL_ADDRESS ngpu; { uint8_t *np = ring_alloc(nbytes, 256, &ngpu, NULL); if (rt_nbn > 0) memcpy(np, rt_nb, (size_t)rt_nbn * 36); else memset(np, 0, 36); }   /* NC5 car normals */
    {   D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b); b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;   /* NULL = all: previous frame's use done */
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b); }
    D3D12_RAYTRACING_GEOMETRY_DESC g[2]; int ng = 0;
    if (n0) dxr_geom(&g[ng++], 0, (UINT)n0 * 3, vgpu);
    if (n1) dxr_geom(&g[ng++], 1, (UINT)n1 * 3, vgpu + (UINT64)n0 * 36);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd; memset(&bd, 0, sizeof bd);
    bd.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL; bd.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    bd.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD; bd.Inputs.NumDescs = (UINT)ng; bd.Inputs.pGeometryDescs = g;
    bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas);
    bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(rt_scratch);
    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl4, &bd, 0, NULL);
    {   D3D12_RESOURCE_BARRIER b[2]; memset(b, 0, sizeof b);
        b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b[0].UAV.pResource = blas; b[1].UAV.pResource = rt_scratch;
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 2, b); }
    memset(&bd.Inputs, 0, sizeof bd.Inputs);
    bd.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL; bd.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    if (st_pending) st_build();   /* SK4b: the static world BLAS, once per track */
    D3D12_GPU_VIRTUAL_ADDRESS igpu; int ninst = 1;
    {   D3D12_RAYTRACING_INSTANCE_DESC *id = (D3D12_RAYTRACING_INSTANCE_DESC *)ring_alloc(2 * sizeof *id, 256, &igpu, NULL);
        memset(id, 0, 2 * sizeof *id);
        id[0].Transform[0][0] = id[0].Transform[1][1] = id[0].Transform[2][2] = 1.0f; id[0].InstanceID = (UINT)n0; id[0].InstanceMask = 1;
        id[0].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas);
        float A[12]; int nr_static_xform(float A[12]);
        int a_ok = st_ok && nr_static_xform(A);
        if (a_ok) for (int i = 0; i < 12; i++) if (!(A[i] > -1e7f && A[i] < 1e7f)) a_ok = 0;   /* NaN / huge: no static instance */
        { static int lg; if (a_ok && st_n0 + st_n1 < 20000 && lg < 3) { lg++; LOG("dxr: static xform %g %g %g %g / %g %g %g %g / %g %g %g %g", A[0], A[1], A[2], A[3], A[4], A[5], A[6], A[7], A[8], A[9], A[10], A[11]); } }
        if (a_ok) {
            for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) id[1].Transform[r][c] = A[4 * r + c];
            id[1].InstanceID = (UINT)st_n0; id[1].InstanceMask = 2; id[1].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            id[1].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(st_blas); ninst = 2;
        } }
    bd.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD; bd.Inputs.NumDescs = (UINT)ninst;
    bd.Inputs.InstanceDescs = igpu;
    bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas);
    ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl4, &bd, 0, NULL);
    {   D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b); b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = tlas;
        ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b); }
    if (dxr_mode >= 2) {
        ID3D12PipelineState *pso = dxr_mode == 3 ? pso_rtrefl : pso_rtdebug;
        if (!rt_out_uav) { barrier(rt_out, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); rt_out_uav = 1; }
        if (dxr_mode == 3) {
            barrier(rtgt[cur], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            barrier(rt_mask, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        ID3D12GraphicsCommandList_SetComputeRootSignature(cl, rt_rootsig);
        ID3D12GraphicsCommandList_SetPipelineState(cl, pso); bound_pso = pso;
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas));
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 1, vgpu);
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 2, gpu_at(srv_gpu0, srv_inc, SLOT_RTOUT_UAV));
        float k[16] = { RT_CX, RT_CY, RT_F, RT_YS, (float)(W * S), (float)(H * S), 1.0f / S, 1.0f / S, 0, 0, 0, 0, rt_strength, (float)rt_road, rt_dark, rt_win };
        {   float nr_track_val(int, float); void nr_track_default(int, float); nr_track_default(3, rt_road ? rt_strength : 0.0f);   /* road reflections per track (Ctrl + F7 / F8) */
            float rv = nr_track_val(3, -1.0f); if (rv >= 0) { k[12] = rv; k[13] = rv > 0 ? 1.0f : 0.0f; } }
        /* triangle = geometry 0 ? primitive : n0 + primitive (with no opaque one, geometry 0 is the masked one and n0 = 0 anyway) */
        uint32_t base = (uint32_t)n0; memcpy(&k[8], &base, 4);
        {   /* strengths from the port menu (F1): car windows, car bodies; their first value comes from the env */
            if (port_cfg.reflwin < 0) port_cfg.reflwin = (int)(rt_win * 100 + 0.5f);
            if (port_cfg.reflcar < 0) { const char *e = getenv("S2REFLCAR"); port_cfg.reflcar = e ? (int)(atof(e) * 100 + 0.5f) : 25; }
            k[15] = port_cfg.reflwin / 100.0f; float car = port_cfg.reflcar / 100.0f; memcpy(&k[9], &car, 4);
            uint32_t sky = 0xffffffffu;   /* the game's glass env texture (first S2REFLTEX, cloudy sky): reflected rays that miss sample it */
            if (nrefl_hash) for (int i = 0; i < MAXTEX; i++) if (tex[i] && tex_info[i].hash == refl_hash[0]) { sky = (uint32_t)i; break; }
            memcpy(&k[10], &sky, 4);
            static int dbg = -1; if (dbg < 0) { const char *e = getenv("S2REFLDBG"); dbg = e && atoi(e) > 0; }   /* debug: colour each pixel by its mask class */
            extern int nc3_glass_rt; extern int nc3_glass_dark, nr_shadow_cars; static int cdbg = -1; if (cdbg < 0) { const char *e = getenv("S2CARDBG"); cdbg = e && atoi(e) > 0; }   /* NC5 debug view: car pixels show sun reached (red), highlight (green), smoothed normal (blue) */
            uint32_t dv = (uint32_t)dbg | (cdbg ? 16u : 0u) | (nc3_glass_rt ? 2u : 0u) | (nc3_glass_dark ? 4u : 0u) | (nr_shadow_cars ? 8u : 0u); memcpy(&k[11], &dv, 4);   /* bit 1: clear car glass (nrcam.c mode 2) */
        }
        { float sun[4] = { 0, 0, 0, 0 }; int nr_sun_dxr(float out[4]); nr_sun_dxr(sun); ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 3, 16, k, 0); ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 3, 4, sun, 16);
          static float soft[4] = { -1, 0, 0, 0 };   /* soft shadows: env S2SUNSIZE = sun radius (tangent, default 0.04), S2SHADOWRAYS = rays per pixel (default 8, 1 = hard) */
          if (soft[0] < 0) { const char *e = getenv("S2SUNSIZE"); soft[0] = e ? (float)atof(e) : 0.04f; e = getenv("S2SHADOWRAYS"); int nr = e ? atoi(e) : 8; soft[1] = (float)(nr < 1 ? 1 : nr > 32 ? 32 : nr); LOG("shadows: soft edges, sun radius %.3f (S2SUNSIZE), %d rays (S2SHADOWRAYS)", soft[0], (int)soft[1]); }
          soft[2] = st_ok ? 1.0f : 0.0f;   /* SK4b: the static world is in the scene (rsoft.z) */
          ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 3, 4, soft, 20); }   /* + sun (shadows) */
        { float sky[12]; int nr_sky_dxr(float o[12]); nr_sky_dxr(sky);
          uint32_t st_; memcpy(&st_, &sky[5], 4);
          if (sky[7] == 1 && st_ == 0xfffffffdu) { }   /* G1 garage: plain colour */
          else if (sky[7] == 1 && st_ == 0xfffffffeu) {   /* nrcam.c: menu, background = the LFB picture */
              if (dxr_frame_no - lfb_frame_written >= 4) sky[7] = 0; }
          else if (sky[7] == 1 && !tex_valid((int)st_)) sky[7] = 0;   /* the texture was destroyed since nrcam.c picked it (menu screen change): its slot points at a freed resource (GPU hang 887a0006, user 2026-12-20) */   /* the shader reads the finished frame's background pixels (the LFB texture holds only the pixels written this frame) */
          static int mlog; if (sky[4] > 50 && !mlog++) { uint32_t t2; memcpy(&t2, &sky[5], 4); LOG("sky: menu reflection picture slot %u (lfb %u frames ago, on %g)", t2, dxr_frame_no - lfb_frame_written, sky[7]); }
          ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 3, 12, sky, 24); }   /* SK3: the dome's mapping for misses, sky light (nrcam.c) */
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 4, mgpu);
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 12, ngpu);   /* NC5 */
        {   /* NC5 car materials: sun highlight on the paint (env S2CARSPEC, default 0.8), chrome rims (S2CARCHROME, default 0.7), highlight
               sharpness (S2CARGLOSS, Phong exponent, default 300); rcar.w = smoothed normals present */
            static float cm[4] = { -1, 0, 0, 0 };
            if (cm[0] < 0) { const char *e = getenv("S2CARSPEC"); cm[0] = e ? (float)atof(e) : 0.8f; e = getenv("S2CARCHROME"); cm[1] = e ? (float)atof(e) : 0.7f;
                e = getenv("S2CARGLOSS"); cm[2] = e ? (float)atof(e) : 300.0f; LOG("nc5: car paint highlight %.2f (S2CARSPEC), chrome %.2f (S2CARCHROME), gloss %.0f (S2CARGLOSS)", cm[0], cm[1], cm[2]); }
            static float gs = -1; if (gs < 0) { const char *e = getenv("S2GLASSSPEC"); gs = e ? (float)atof(e) : 1.2f; if (gs < 0) gs = 0; LOG("nc5b: car glass sun highlight %.2f (S2GLASSSPEC)", gs); }
            cm[3] = (rt_nbn > 0 ? 1.0f : -1.0f) * (1.0f + gs);   /* rcar.w: sign = smoothed normals present, |w| - 1 = glass highlight (root signature full: 62 / 64 dwords) */
            ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 3, 4, cm, 40); }
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 8, st_ok ? ID3D12Resource_GetGPUVirtualAddress(st_vb) : vgpu);
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 9, st_ok ? ID3D12Resource_GetGPUVirtualAddress(st_mb) : mgpu);
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 5, srv_gpu0);
        if (dxr_mode == 3) {
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 6, gpu_at(srv_gpu0, srv_inc, SLOT_RT0 + cur));
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 7, gpu_at(srv_gpu0, srv_inc, SLOT_MASK));
        }
        {   float nr_track_val(int, float); void nr_track_default(int, float); nr_track_default(1, gi_k[0]);
            float g[4] = { nr_track_val(1, gi_k[0]), gi_k[1], gi_k[2], 0 }; g[3] = (dxr_mode == 3 && gi_on > 0 && g[0] > 0) ? 1.0f : 0.0f;   /* SK5: rgi (strength per track) */
            ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, 3, 4, g, 36);
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 10, gpu_at(srv_gpu0, srv_inc, SLOT_GI_UAV));
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cl, 11, gpu_at(srv_gpu0, srv_inc, SLOT_GI_SRV));
            if (g[3] > 0) {   /* the GI pass writes the buffer, the reflection pass denoises it and applies it */
                ID3D12GraphicsCommandList_SetPipelineState(cl, pso_rtgi);
                ID3D12GraphicsCommandList_Dispatch(cl, (UINT)(W * S + 7) / 8, (UINT)(H * S + 7) / 8, 1);
                barrier(rt_gi, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ID3D12GraphicsCommandList_SetPipelineState(cl, pso);
            } else barrier(rt_gi, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        ID3D12GraphicsCommandList_Dispatch(cl, (UINT)(W * S + 7) / 8, (UINT)(H * S + 7) / 8, 1);
        barrier(rt_gi, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        barrier(rt_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); rt_out_uav = 0;
        if (dxr_mode == 3) {
            barrier(rtgt[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            barrier(rt_mask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        rt_fresh = 1;
    }
}
/* the window shows rt_out instead of the game frame: debug view, or reflections composed this frame */
static int dxr_show_out(void) { return dxr_ok && dxr_mode >= 2 && !rt_out_uav && rt_fresh; }

/* ------------------------------------------------------------------ init */
static int create_root_signature(void)
{
    D3D12_DESCRIPTOR_RANGE r_srv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
    D3D12_DESCRIPTOR_RANGE r_smp = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0 };
    D3D12_ROOT_PARAMETER p[3]; memset(p, 0, sizeof p);
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[0].Descriptor.ShaderRegister = 0; p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[1].DescriptorTable.NumDescriptorRanges = 1;
    p[1].DescriptorTable.pDescriptorRanges = &r_srv; p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[2].DescriptorTable.NumDescriptorRanges = 1;
    p[2].DescriptorTable.pDescriptorRanges = &r_smp; p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC d; memset(&d, 0, sizeof d);
    d.NumParameters = 3; d.pParameters = p; d.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) { LOG("d3d12: root signature: %s", err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?"); return -1; }
    CHK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                         &IID_ID3D12RootSignature, (void **)&rootsig));
    ID3D10Blob_Release(blob);
    return 0;
}
static int create_heap(ID3D12DescriptorHeap **h, D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n, int visible)
{
    D3D12_DESCRIPTOR_HEAP_DESC d; memset(&d, 0, sizeof d);
    d.Type = t; d.NumDescriptors = n; d.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    CHK(ID3D12Device_CreateDescriptorHeap(dev, &d, &IID_ID3D12DescriptorHeap, (void **)h));
    return 0;
}
static int get_backbuffers(void)
{
    for (int i = 0; i < NBACK; i++) {
        CHK(IDXGISwapChain3_GetBuffer(swapchain, i, &IID_ID3D12Resource, (void **)&backbuf[i]));
        ID3D12Device_CreateRenderTargetView(dev, backbuf[i], NULL, cpu_at(rtv0, rtv_inc, 2 + i));
    }
    return 0;
}
static void log_adapter(IDXGIAdapter1 *a)
{
    DXGI_ADAPTER_DESC1 d; char name[128];
    if (FAILED(IDXGIAdapter1_GetDesc1(a, &d))) return;
    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, NULL, NULL);
    LOG("d3d12: adapter %s, %u MB", name, (unsigned)(d.DedicatedVideoMemory >> 20));
}


/* NC3 (nrcam.c): content hash of a backend texture (0 = unknown), to recognise the car glass */
static uint32_t d3d_tex_hash(int h) { return h >= 0 && h < MAXTEX && tex[h] ? tex_info[h].hash : 0; }
extern uint32_t (*nr_tex_hash)(int);
static int d3d_init(int w, int h)
{
    W = w; H = h;
    nr_tex_hash = d3d_tex_hash;
    HWND hwnd = (HWND)host_window_open(w, h);
    if (!hwnd) return -1;
    const char *sc = getenv("S2SCALE"); S = sc ? atoi(sc) : port_cfg.scale; if (S < 1) S = 1; if (S > 8) S = 8;
    if (getenv("S2HALFTEX")) port_cfg.halftex = 1;
    halftex = port_cfg.halftex;

    int debug = getenv("S2D3DDEBUG") ? atoi(getenv("S2D3DDEBUG")) : 0;
    if (debug) {
        ID3D12Debug *dbg = NULL;
        if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&dbg))) {
            ID3D12Debug_EnableDebugLayer(dbg);
            if (debug >= 2) { ID3D12Debug1 *d1 = NULL;
                if (SUCCEEDED(ID3D12Debug_QueryInterface(dbg, &IID_ID3D12Debug1, (void **)&d1))) { ID3D12Debug1_SetEnableGPUBasedValidation(d1, TRUE); ID3D12Debug1_Release(d1); } }
            ID3D12Debug_Release(dbg);
            LOG("d3d12: debug layer on%s", debug >= 2 ? " (+GPU validation)" : "");
        } else LOG("d3d12: debug layer not available (install the Graphics Tools optional feature)");
    }
    CHK(CreateDXGIFactory2(debug ? DXGI_CREATE_FACTORY_DEBUG : 0, &IID_IDXGIFactory4, (void **)&factory));
    {   /* highest performance adapter that does D3D12 */
        IDXGIFactory6 *f6 = NULL; IDXGIAdapter1 *ad = NULL;
        if (SUCCEEDED(IDXGIFactory4_QueryInterface(factory, &IID_IDXGIFactory6, (void **)&f6))) {
            for (UINT i = 0; !dev && SUCCEEDED(IDXGIFactory6_EnumAdapterByGpuPreference(f6, i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, &IID_IDXGIAdapter1, (void **)&ad)); i++) {
                if (SUCCEEDED(D3D12CreateDevice((IUnknown *)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev))) log_adapter(ad);
                IDXGIAdapter1_Release(ad);
            }
            IDXGIFactory6_Release(f6);
        }
        if (!dev) CHK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev));
    }
    {   D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5; memset(&o5, 0, sizeof o5);
        ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof o5);
        LOG("d3d12: raytracing tier %d (DXR %s)", (int)o5.RaytracingTier,
            o5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 ? "1.1" : o5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0 ? "1.0" : "not supported"); }
    if (debug && SUCCEEDED(ID3D12Device_QueryInterface(dev, &IID_ID3D12InfoQueue, (void **)&infoq))) {
        ID3D12InfoQueue_SetBreakOnSeverity(infoq, D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
        D3D12_MESSAGE_SEVERITY deny_sev[] = { D3D12_MESSAGE_SEVERITY_INFO, D3D12_MESSAGE_SEVERITY_MESSAGE };
        D3D12_MESSAGE_ID deny_id[] = { D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE, D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE };
        D3D12_INFO_QUEUE_FILTER f; memset(&f, 0, sizeof f);
        f.DenyList.NumSeverities = 2; f.DenyList.pSeverityList = deny_sev; f.DenyList.NumIDs = 2; f.DenyList.pIDList = deny_id;
        ID3D12InfoQueue_PushStorageFilter(infoq, &f);
    }

    D3D12_COMMAND_QUEUE_DESC qd; memset(&qd, 0, sizeof qd); qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue));

    host_video_size(&sc_w, &sc_h); if (sc_w < 8) sc_w = 8; if (sc_h < 8) sc_h = 8;
    {   DXGI_SWAP_CHAIN_DESC1 d; memset(&d, 0, sizeof d);
        d.Width = (UINT)sc_w; d.Height = (UINT)sc_h; d.Format = RT_FORMAT; d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = NBACK; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1 *s1 = NULL;
        CHK(IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)queue, hwnd, &d, NULL, NULL, &s1));
        CHK(IDXGISwapChain1_QueryInterface(s1, &IID_IDXGISwapChain3, (void **)&swapchain));
        IDXGISwapChain1_Release(s1);
        IDXGIFactory4_MakeWindowAssociation(factory, hwnd, DXGI_MWA_NO_ALT_ENTER);   /* the host does Alt+Enter */
    }

    if (create_heap(&rtv_heap, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3 + NBACK, 0) ||
        create_heap(&dsv_heap, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, 0) ||
        create_heap(&srv_heap, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, NSLOTS, 1) ||
        create_heap(&smp_heap, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, NSAMPLERS, 1)) return -1;
    rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    srv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    smp_inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv0);
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(dsv_heap, &dsv0);
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(srv_heap, &srv_cpu0);
    ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(srv_heap, &srv_gpu0);
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(smp_heap, &smp_cpu0);
    ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(smp_heap, &smp_gpu0);
    if (get_backbuffers()) return -1;

    for (int i = 0; i < NSAMPLERS; i++) {
        D3D12_SAMPLER_DESC s; memset(&s, 0, sizeof s);
        int lmin = (i >> 2) & 1, lmag = (i >> 3) & 1;
        s.Filter = lmin ? (lmag ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT)
                        : (lmag ? D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT);
        s.AddressU = (i & 1) ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        s.AddressV = (i & 2) ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; s.MaxLOD = D3D12_FLOAT32_MAX; s.MaxAnisotropy = 1;
        s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        ID3D12Device_CreateSampler(dev, &s, cpu_at(smp_cpu0, smp_inc, i));
    }

    {   D3D12_CLEAR_VALUE cv; memset(&cv, 0, sizeof cv); cv.Format = RT_FORMAT; cv.Color[3] = 1.0f;
        for (int i = 0; i < 2; i++) {
            rtgt[i] = mk_tex(W * S, H * S, RT_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
            if (!rtgt[i]) return -1;
            ID3D12Device_CreateRenderTargetView(dev, rtgt[i], NULL, cpu_at(rtv0, rtv_inc, i));
            make_srv(rtgt[i], RT_FORMAT, SLOT_RT0 + i);
        }
        D3D12_CLEAR_VALUE dv; memset(&dv, 0, sizeof dv); dv.Format = DS_FORMAT; dv.DepthStencil.Depth = 1.0f;
        depth = mk_tex(W * S, H * S, DS_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_DEPTH_WRITE, &dv);
        if (!depth) return -1;
        ID3D12Device_CreateDepthStencilView(dev, depth, NULL, dsv0);
    }
    lfb_tex = mk_tex(W, H, RT_FORMAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
    dummy_tex = mk_tex(1, 1, RT_FORMAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
    if (!lfb_tex || !dummy_tex) return -1;
    make_srv(lfb_tex, RT_FORMAT, SLOT_LFB); make_srv(dummy_tex, RT_FORMAT, SLOT_DUMMY);
    for (int i = 0; i < MAXTEX; i++) make_srv(dummy_tex, RT_FORMAT, i);     /* never leave a slot undefined */

    if (create_root_signature()) return -1;
    if (simple_pso(&pso_blit, vs_blit, sizeof vs_blit, ps_blit, sizeof ps_blit, NULL, 0, 0)) return -1;
    if (simple_pso(&pso_overlay, vs_overlay, sizeof vs_overlay, ps_overlay, sizeof ps_overlay, overlay_layout, 3, 1)) return -1;

    CHK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    fence_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (int i = 0; i < NFRAMES; i++) {
        Frame *f = &frames[i];
        CHK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&f->alloc));
        f->up = mk_buf(UPLOAD_SIZE, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!f->up) return -1;
        D3D12_RANGE none = { 0, 0 };
        CHK(ID3D12Resource_Map(f->up, 0, &none, (void **)&f->up_cpu));
        f->up_gpu = ID3D12Resource_GetGPUVirtualAddress(f->up);
    }
    CHK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames[0].alloc, NULL,
                                       &IID_ID3D12GraphicsCommandList, (void **)&cl));
    ID3D12GraphicsCommandList_Close(cl);
    fi = 0; cur = 1;
    list_begin();

    {   uint32_t white = 0xffffffffu;
        tex_upload(dummy_tex, RT_FORMAT, 4, 0, 0, 1, 1, &white, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); }
    barrier(lfb_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);   /* (also read by the ray pass in the menus) */
    {   float black[4] = { 0, 0, 0, 1 };
        for (int i = 0; i < 2; i++) ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_at(rtv0, rtv_inc, i), black, 0, NULL);
        ID3D12GraphicsCommandList_ClearDepthStencilView(cl, dsv0, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL); }
    if (dxr_init()) { LOG("dxr: init failed, off"); dxr_ok = 0; dxr_mode = 0; }
    gpu_sync();
    LOG("d3d12: internal resolution %dx%d, window %dx%d", W * S, H * S, sc_w, sc_h);
    return 0;
}
static void d3d_shutdown(void) { if (queue && fence) { list_submit(); wait_value(fence_val); } }
static int d3d_width(void) { return W; }
static int d3d_height(void) { return H; }

/* ------------------------------------------------------------------ drawing */
static int tex_valid(int t) { return t >= 0 && t < MAXTEX && tex[t]; }
static void clip_rect(const RState *st, D3D12_RECT *r)
{
    int x0 = st->clip_x0 * S, y0 = st->clip_y0 * S, x1 = st->clip_x1 * S, y1 = st->clip_y1 * S;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > W * S) x1 = W * S; if (y1 > H * S) y1 = H * S;
    if (x1 < x0) x1 = x0; if (y1 < y0) y1 = y0;
    r->left = x0; r->top = y0; r->right = x1; r->bottom = y1;
}
static int filter_mag(const RState *st) { return port_cfg.filter == 1 ? 1 : port_cfg.filter == 2 ? 0 : st->filter_mag == 1; }
static int filter_min(const RState *st) { return port_cfg.filter == 1 ? 1 : port_cfg.filter == 2 ? 0 : st->filter_min == 1; }
static void fill_cb(DrawCB *c, const RState *st, int lfb)
{
    memset(c, 0, sizeof *c);
    int tex_ok = tex_valid(st->tex), fmag = filter_mag(st);
    c->cc0[0] = st->cc_func; c->cc0[1] = st->cc_fac; c->cc0[2] = st->cc_loc; c->cc0[3] = st->cc_oth;
    c->cc1[0] = st->cc_inv; c->cc1[1] = tex_ok; c->cc1[2] = st->chroma_on; c->cc1[3] = st->alpha_test_func;
    c->ac0[0] = st->ac_func; c->ac0[1] = st->ac_fac; c->ac0[2] = st->ac_loc; c->ac0[3] = st->ac_oth;
    c->ac1[0] = st->ac_inv; c->ac1[1] = st->fog_mode; c->ac1[2] = st->depth_mode; c->ac1[3] = !fmag;
    c->tc0[0] = st->tc_rgb_func; c->tc0[1] = st->tc_rgb_fac; c->tc0[2] = st->tc_a_func; c->tc0[3] = st->tc_a_fac;
    c->tc1[0] = st->tc_rgb_inv; c->tc1[1] = st->tc_a_inv; c->tc1[2] = halftex; c->tc1[3] = lfb;
    uint32_t k = st->constant_rgba;
    c->konst[0] = (k >> 16 & 255) / 255.f; c->konst[1] = (k >> 8 & 255) / 255.f; c->konst[2] = (k & 255) / 255.f; c->konst[3] = (k >> 24) / 255.f;
    c->chroma[0] = (st->chroma_rgb >> 16 & 255) / 255.f; c->chroma[1] = (st->chroma_rgb >> 8 & 255) / 255.f; c->chroma[2] = (st->chroma_rgb & 255) / 255.f;
    /* 16-bit textures were quantised by the game's converter; its key colour
     * is the 24-bit original, so allow a few 565 steps of slack */
    c->chroma[3] = (tex_ok && st->tex_fmt >= 10 && st->tex_fmt <= 12 ? 12.5f : 4.5f) / 255.f;
    c->fogcol[0] = (st->fog_rgb >> 16 & 255) / 255.f; c->fogcol[1] = (st->fog_rgb >> 8 & 255) / 255.f; c->fogcol[2] = (st->fog_rgb & 255) / 255.f;
    c->fogcol[3] = fogscale;
    c->misc[0] = st->alpha_ref; c->misc[1] = st->depth_bias; c->misc[2] = 2.0f / W; c->misc[3] = 2.0f / H;
    memcpy(c->fogtab, fogtab, sizeof fogtab);
    c->ext[0] = lfb ? (rt_seen3d ? 0 : 1) : (batch_mask & 7);
}
static void flush(void)
{
    if (!nbatch) return;
    const RState *st = &batch_st;
    UINT vbytes = (UINT)nbatch * sizeof(RVertex);
    ring_reserve(vbytes + sizeof(DrawCB) + 512);
    D3D12_GPU_VIRTUAL_ADDRESS vgpu, cgpu;
    memcpy(ring_alloc(vbytes, 16, &vgpu, NULL), batch, vbytes);
    fill_cb((DrawCB *)ring_alloc(sizeof(DrawCB), 256, &cgpu, NULL), st, 0);
    ID3D12PipelineState *p = game_pso(state_key(st, batch_line) | (batch_mask < 2 ? K_2D : 0) | (batch_mask & 8 ? K_MONLY : 0) | (batch_mask & 16 ? K_2D : 0));   /* 16: blended car panel, mask blended by its alpha like a 2D draw */
    if (!p) { nbatch = 0; return; }
    set_pso(p, batch_line);
    int tex_ok = tex_valid(st->tex);
    int smp = tex_ok ? (st->clamp_s ? 1 : 0) | (st->clamp_t ? 2 : 0) | (filter_min(st) << 2) | (filter_mag(st) << 3) : SMP_NEAREST_CLAMP;
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 0, cgpu);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 1, gpu_at(srv_gpu0, srv_inc, tex_ok ? st->tex : SLOT_DUMMY));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 2, gpu_at(smp_gpu0, smp_inc, smp));
    D3D12_RECT r; clip_rect(st, &r);
    ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &r);
    D3D12_VERTEX_BUFFER_VIEW vb = { vgpu, vbytes, sizeof(RVertex) };
    ID3D12GraphicsCommandList_IASetVertexBuffers(cl, 0, 1, &vb);
    ID3D12GraphicsCommandList_DrawInstanced(cl, (UINT)nbatch, 1, 0, 0);
    perf.draws++;
    nbatch = 0;
}
static void add(int line, const RState *st, const RVertex *v, int n)
{
    if (!batch_valid || line != batch_line || batch_mask != cur_mask || memcmp(st, &batch_st, sizeof *st) || nbatch + n > 16384) {
        flush(); batch_st = *st; batch_line = line; batch_mask = cur_mask; batch_valid = 1;
    }
    memcpy(batch + nbatch, v, n * sizeof *v); nbatch += n;
}
/* polygon growth: see render_gl.c (gl_triangles) for the reasoning */
static float crack_px = -1;
extern volatile int gl_toggle_req;
/* PS1 project P0 (2026-12-09, env S2P0=1): per frame, the 3D triangles the game draws, the distinct textures they use and
 * their texel area (KB at 8 bits per texel), logged every 250 frames (avg / max). Use with the game's own renderer (S2NR3=0). */
static int p0_on = -1, p0_tris; static uint8_t p0_seen[MAXTEX]; static int p0_ntex; static long p0_texels;
static void p0_frame(void)
{
    static long n, st, sx, sk; static int mt, mx, mk;
    if (p0_on <= 0) return;
    n++; st += p0_tris; sx += p0_ntex; sk += p0_texels / 1024; if (p0_tris > mt) mt = p0_tris; if (p0_ntex > mx) mx = p0_ntex; if (p0_texels / 1024 > mk) mk = (int)(p0_texels / 1024);
    if (n % 250 == 0) { LOG("p0: %ld frames: per frame 3D triangles avg %ld max %d, textures avg %ld max %d, texels avg %ld KB max %d KB (8 bpp)", n, st / n, mt, sx / n, mx, sk / n, mk); st = sx = sk = 0; mt = mx = mk = 0; n = 0; }
    memset(p0_seen, 0, sizeof p0_seen); p0_ntex = 0; p0_tris = 0; p0_texels = 0;
}
static void d3d_triangles(const RState *st, const RVertex *v, int n)
{
    if (p0_on < 0) { const char *e = getenv("S2P0"); p0_on = e && atoi(e) > 0; if (p0_on) LOG("p0: per-frame draw statistics on (S2P0)"); }
    if (p0_on && n >= 3 && v[0].oow > 1e-7f && v[0].oow < 0.999f) {
        p0_tris += n / 3;
        if (st->tex >= 0 && st->tex < MAXTEX && tex[st->tex] && !p0_seen[st->tex]) { p0_seen[st->tex] = 1; p0_ntex++; p0_texels += (long)tex_info[st->tex].w * tex_info[st->tex].h; }
    }
    if (crack_px < 0) { const char *e = getenv("S2CRACK"); crack_px = e ? (float)atof(e) : port_growth(); }
    { extern int nr3_tri_grow; extern float nr3_grow_px;   /* NC5 fill: native car underpaint, grown like the game's polygons (polygon growth), never in the ray structure */
      if (nr3_tri_grow == 1) { float keep = crack_px; crack_px = nr3_grow_px; nr3_tri_grow = 2; d3d_triangles(st, v, n); nr3_tri_grow = 1; crack_px = keep; return; } }
    { extern int nr3_tri_sky, nr3_tri_grow; if (!nr3_tri_sky && !nr3_tri_grow) dxr_capture(st, v, n); }   /* SK2 sky dome: not in the ray structure */
    /* DXR mask: 2 = 3D (2D / HUD have oow = 1), 1 = 2D drawn before any 3D (background: sky), 0 = 2D after (HUD) */
    { extern int nr3_tri_rtonly; if (nr3_tri_rtonly) return; }   /* ray structure only (captured above): not drawn */
    if (sky_log_left > 0 && n >= 3) { sky_log_left--; uint32_t th = st->tex >= 0 && st->tex < MAXTEX && tex[st->tex] ? tex_info[st->tex].hash : 0;
        if (th && v[0].oow >= 0.999f && !rt_seen3d) dxr_dump_tex(st->tex);   /* the sky picture (once per texture) */
        extern int nr3_submitting; LOG("sky: tri n%d tex %08x %dx%d native %d blend %d,%d | %.1f,%.1f oow %.5f uv %.3f,%.3f | %.1f,%.1f oow %.5f uv %.3f,%.3f | %.1f,%.1f oow %.5f uv %.3f,%.3f", n, th, th ? tex_info[st->tex].w : 0, th ? tex_info[st->tex].h : 0, nr3_submitting, st->blend_src, st->blend_dst,
            v[0].x, v[0].y, v[0].oow, v[0].sow / (v[0].oow > 0 ? v[0].oow : 1), v[0].tow / (v[0].oow > 0 ? v[0].oow : 1), v[1].x, v[1].y, v[1].oow, v[1].sow / (v[1].oow > 0 ? v[1].oow : 1), v[1].tow / (v[1].oow > 0 ? v[1].oow : 1), v[2].x, v[2].y, v[2].oow, v[2].sow / (v[2].oow > 0 ? v[2].oow : 1), v[2].tow / (v[2].oow > 0 ? v[2].oow : 1)); }
    extern int nr3_tri_sky;
    if (nr3_tri_sky) cur_mask = 1;   /* SK2 sky dome: background, as the game's 2D sky */
    else if (n >= 3 && v[0].oow > 1e-7f && v[0].oow < 0.999f) {
        extern int nr3_tri_car, nr3_tri_glass, nr3_tri_panel; cur_mask = nr3_tri_panel ? 16 + 5 : nr3_tri_glass == 1 ? 8 + 3 : nr3_tri_glass ? 3 : nr3_submitting ? 4 : nr3_tri_car ? 5 : 2; rt_seen3d = 1;   /* 8 + 3: glass, mask only */
        if (cur_mask != 4 && cur_mask != 11 && !nr3_tri_glass && !nr3_tri_panel && st->tex >= 0 && st->tex < MAXTEX && tex[st->tex]) for (int h = 0; h < nrefl_hash; h++) if (tex_info[st->tex].hash == refl_hash[h]) { cur_mask = 3; break; }   /* car glass: reflections only on these pixels */
    } else cur_mask = rt_seen3d ? 0 : 1;
    int opaque = st->blend_src == 4 && st->blend_dst == 0;
    /* env S2ZBUF=1: the game draws without a depth buffer (painter's sort by object centre); with the
     * full track view far objects overlap and their order flips. 3D triangles then get a real w-buffer
     * test (less-equal, so a later coplanar polygon still wins); translucent ones test but do not write.
     * The depth buffer is cleared at every frame start (d3d_swap). */
    static int zbuf = -1; if (zbuf < 0) { const char *e = getenv("S2ZBUF"); zbuf = e && atoi(e) != 0; if (zbuf) LOG("d3d12: depth buffer for 3D triangles on (S2ZBUF)"); }
    RState zst;
    if (zbuf && cur_mask >= 2 && !st->depth_mode) {
        zst = *st; zst.depth_mode = 2; zst.depth_func = 3; zst.depth_mask = (uint8_t)opaque; zst.depth_bias = 0; st = &zst;
    }
    { extern int nr3_tri_sky, nr3_submitting, nr3_tri_car, nr3_tri_glass, nr3_tri_grow; if ((nr3_tri_sky || nr3_submitting || nr3_tri_car || nr3_tri_glass) && !nr3_tri_grow) { add(0, st, v, n); return; } }   /* native geometry (sky dome, world, cars): shared vertices + depth buffer, no cracks; growth only made seams (user 2026-12-08: squares in the sky at growth 4) */
    if (!opaque || crack_px <= 0) { add(0, st, v, n); return; }
    RVertex t[3];
    for (int i = 0; i + 2 < n; i += 3) {
        float x[3], y[3], nx[3], ny[3];
        for (int k = 0; k < 3; k++) { t[k] = v[i + k]; x[k] = v[i + k].x; y[k] = v[i + k].y; }
        float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        if (area == 0) { add(0, st, t, 3); continue; }
        float sg = area > 0 ? 1.f : -1.f;
        int ok = 1;
        for (int k = 0; k < 3; k++) {
            int k1 = (k + 1) % 3; float ex = x[k1] - x[k], ey = y[k1] - y[k], l = (float)sqrt(ex * ex + ey * ey);
            if (l < 1e-5f) { ok = 0; break; }
            nx[k] = sg * ey / l; ny[k] = -sg * ex / l;
        }
        if (ok) for (int k = 0; k < 3; k++) {
            int kp = (k + 2) % 3;
            float mx = nx[kp] + nx[k], my = ny[kp] + ny[k], dot = 1.f + nx[kp] * nx[k] + ny[kp] * ny[k];
            if (dot < 0.25f) dot = 0.25f;
            t[k].x = x[k] + crack_px * mx / dot; t[k].y = y[k] + crack_px * my / dot;
        }
        add(0, st, t, 3);
    }
}
static void d3d_lines(const RState *st, const RVertex *v, int n) { cur_mask = rt_seen3d ? 0 : 1; add(1, st, v, n); }

static void d3d_clear(uint32_t argb, uint16_t d, uint8_t cmask, uint8_t dmask, const RState *st)
{
    flush();
    D3D12_RECT r; clip_rect(st, &r);
    if (r.right > r.left && r.bottom > r.top) {
        if (cmask) {
            float c[4] = { (argb >> 16 & 255) / 255.f, (argb >> 8 & 255) / 255.f, (argb & 255) / 255.f, (argb >> 24) / 255.f };
            ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_at(rtv0, rtv_inc, cur), c, 1, &r);
        }
        if (dmask) {
            float dv = (st->depth_mode == 2 || st->depth_mode == 4) ? (d == 0xffff ? 1.0f : d / 65535.0f) : 1.0f - d / 65536.0f;
            if ((getenv("S2ZBUF") && atoi(getenv("S2ZBUF"))) || (getenv("S2NR3") && atoi(getenv("S2NR3")))) dv = 1.0f;     /* our w-buffer for 3D triangles (d3d_triangles, NR3) */
            ID3D12GraphicsCommandList_ClearDepthStencilView(cl, dsv0, D3D12_CLEAR_FLAG_DEPTH, dv, 0, 1, &r);
        }
    }
    batch_valid = 0;
}

static int d3d_tex_create(int w, int h, const uint32_t *argb)
{
    for (int i = 0; i < MAXTEX; i++) if (!slot_busy[i]) {
        ID3D12Resource *r = mk_tex(w, h, RT_FORMAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
        if (!r) return -1;
        tex_upload(r, RT_FORMAT, 4, 0, 0, w, h, argb, w * 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        make_srv(r, RT_FORMAT, i);
        tex[i] = r; slot_busy[i] = 1;
        {   uint32_t hsh = 2166136261u; uint64_t sr = 0, sg = 0, sb = 0; int np = w * h;
            for (int p = 0; p < np; p++) { uint32_t c = argb[p]; hsh = (hsh ^ c) * 16777619u; sr += c >> 16 & 255; sg += c >> 8 & 255; sb += c & 255; }
            hsh = (hsh ^ (uint32_t)(w << 16 | h)) * 16777619u;
            tex_info[i].hash = hsh; tex_info[i].w = (uint16_t)w; tex_info[i].h = (uint16_t)h;
            tex_info[i].avg = np ? (uint32_t)((sr / np) << 16 | (sg / np) << 8 | (sb / np)) : 0; }
        free(tex_info[i].px); tex_info[i].px = NULL;
        if ((dxr_keep_px || getenv("S2SKYPROBE")) && (tex_info[i].px = malloc((size_t)w * h * 4)) != NULL) memcpy(tex_info[i].px, argb, (size_t)w * h * 4);
        return i;
    }
    return -1;
}
/* A destroyed texture may still be named by this frame's ray-tracing materials (captured with the triangles, traced
 * at the swap, dxr_frame). It waits here until that pass is recorded, then joins the frame's dead list (released
 * when the frame's work is done). Released earlier, by a mid-frame gpu_sync (LFB read, a big upload filling the
 * ring), the trace read a freed texture: GPU hang 887a0006 leaving a time attack race (world change, 2026-12-21). */
static ID3D12Resource *pend_dead[MAXTEX + 8]; static int pend_slot[MAXTEX + 8], npend;
static void pend_to_frame(void)
{
    Frame *f = &frames[fi];
    if (f->ndead + npend > MAXTEX) gpu_sync();   /* retires the frames' lists (not this one) */
    for (int i = 0; i < npend; i++) { f->dead[f->ndead++] = pend_dead[i]; f->dead_slot[f->ndead_slot++] = pend_slot[i]; }
    npend = 0;
}
static void d3d_tex_destroy(int h)
{
    if (!tex_valid(h)) return;
    flush();
    pend_dead[npend] = tex[h]; pend_slot[npend++] = h;   /* the GPU may still use it, and this frame's trace too */
    tex[h] = NULL;
}
static void d3d_fog_table(const uint8_t t[64])
{
    flush();
    for (int i = 0; i < 64; i++) fogtab[i] = t[i];
}

static void d3d_lfb_read(int buffer, uint16_t *dst, int stride)
{
    flush();
    const uint8_t *px = read_rt(buffer == 0 ? cur ^ 1 : cur);
    if (px) {
        /* one sample per game pixel, the same texel the GL nearest blit picks */
        int ox = S / 2, oy = S - 1 - S / 2;
        for (int y = 0; y < H; y++) {
            const uint32_t *row = (const uint32_t *)(px + (size_t)(y * S + oy) * readback_pitch);
            for (int x = 0; x < W; x++) {
                uint32_t c = row[x * S + ox];
                dst[y * stride + x] = (uint16_t)(((c >> 19) & 31) << 11 | ((c >> 10) & 63) << 5 | ((c >> 3) & 31));
            }
        }
        read_rt_done();
    }
    batch_valid = 0;
}
static void d3d_lfb_write(int buffer, int x0, int y0, int w, int h, const uint32_t *argb, int stride, const RState *st)
{
    flush();
    (void)st;
    if (x0 < 0) { w += x0; argb -= x0; x0 = 0; }
    if (y0 < 0) { h += y0; argb -= (size_t)y0 * stride; y0 = 0; }
    if (x0 + w > W) w = W - x0;
    if (y0 + h > H) h = H - y0;
    if (w <= 0 || h <= 0) return;
    tex_upload(lfb_tex, RT_FORMAT, 4, x0, y0, w, h, argb, stride * 4,
               D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    lfb_frame_written = dxr_frame_no;
    RVertex q[6]; memset(q, 0, sizeof q);
    float X0 = (float)x0, Y0 = (float)y0, X1 = (float)(x0 + w), Y1 = (float)(y0 + h);
    float px[6] = { X0, X1, X0, X1, X1, X0 }, py[6] = { Y0, Y0, Y1, Y0, Y1, Y1 };
    for (int i = 0; i < 6; i++) { q[i].x = px[i]; q[i].y = py[i]; q[i].oow = 1; q[i].sow = px[i] / W; q[i].tow = py[i] / H; }
    ring_reserve(sizeof q + sizeof(DrawCB) + 512);
    D3D12_GPU_VIRTUAL_ADDRESS vgpu, cgpu;
    memcpy(ring_alloc(sizeof q, 16, &vgpu, NULL), q, sizeof q);
    RState none; memset(&none, 0, sizeof none); none.tex = -1;
    fill_cb((DrawCB *)ring_alloc(sizeof(DrawCB), 256, &cgpu, NULL), &none, 1);
    if (buffer == 0) bind_rt(cur ^ 1);
    ID3D12PipelineState *p = game_pso(K_CMASK | K_AMASK | K_2D);
    if (p) {
        set_pso(p, 0);
        ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 0, cgpu);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 1, gpu_at(srv_gpu0, srv_inc, SLOT_LFB));
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 2, gpu_at(smp_gpu0, smp_inc, SMP_NEAREST_CLAMP));
        D3D12_RECT r = { 0, 0, W * S, H * S };
        ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &r);
        D3D12_VERTEX_BUFFER_VIEW vb = { vgpu, sizeof q, sizeof(RVertex) };
        ID3D12GraphicsCommandList_IASetVertexBuffers(cl, 0, 1, &vb);
        ID3D12GraphicsCommandList_DrawInstanced(cl, 6, 1, 0, 0);
    }
    if (buffer == 0) bind_rt(cur);
    batch_valid = 0;
}

/* ---- port options overlay (portmenu.c), drawn on the window after the blit */
#include "font_atlas.h"
static float game_fps;
static void draw_overlay(int ww, int wh)
{
    if (!font_tex) {
        font_tex = mk_tex(FONT_W, FONT_H, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
        if (!font_tex) return;
        tex_upload(font_tex, DXGI_FORMAT_R8_UNORM, 1, 0, 0, FONT_W, FONT_H, font_atlas, FONT_W,
                   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        make_srv(font_tex, DXGI_FORMAT_R8_UNORM, SLOT_FONT);
    }
    static PmQuad q[1600]; static float vb[1600 * 6 * 8];
    int n = portmenu_build(q, 1600, ww, wh, game_fps), k = 0;
    for (int i = 0; i < n; i++) {
        float r = (q[i].rgba >> 24) / 255.f, g = ((q[i].rgba >> 16) & 255) / 255.f, b = ((q[i].rgba >> 8) & 255) / 255.f, a = (q[i].rgba & 255) / 255.f;
        float u0 = q[i].textured ? q[i].u0 : -1, u1 = q[i].textured ? q[i].u1 : -1, v0 = q[i].v0, v1 = q[i].v1;
        float c[6][4] = { { q[i].x0, q[i].y0, u0, v0 }, { q[i].x1, q[i].y0, u1, v0 }, { q[i].x1, q[i].y1, u1, v1 },
                          { q[i].x0, q[i].y0, u0, v0 }, { q[i].x1, q[i].y1, u1, v1 }, { q[i].x0, q[i].y1, u0, v1 } };
        for (int j = 0; j < 6; j++) { float *o = &vb[k]; o[0] = c[j][0]; o[1] = c[j][1]; o[2] = c[j][2]; o[3] = c[j][3]; o[4] = r; o[5] = g; o[6] = b; o[7] = a; k += 8; }
    }
    if (!k) return;
    UINT vbytes = (UINT)k * 4;
    ring_reserve(vbytes + sizeof(DrawCB) + 512);
    D3D12_GPU_VIRTUAL_ADDRESS vgpu, cgpu;
    memcpy(ring_alloc(vbytes, 16, &vgpu, NULL), vb, vbytes);
    DrawCB *c = (DrawCB *)ring_alloc(sizeof(DrawCB), 256, &cgpu, NULL);
    memset(c, 0, sizeof *c); c->misc[2] = 2.0f / ww; c->misc[3] = 2.0f / wh;
    set_pso(pso_overlay, 0);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(cl, 0, cgpu);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 1, gpu_at(srv_gpu0, srv_inc, SLOT_FONT));
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 2, gpu_at(smp_gpu0, smp_inc, SMP_LINEAR_CLAMP));
    D3D12_VIEWPORT vp = { 0, 0, (float)ww, (float)wh, 0, 1 };
    ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
    D3D12_VERTEX_BUFFER_VIEW v = { vgpu, vbytes, 32 };
    ID3D12GraphicsCommandList_IASetVertexBuffers(cl, 0, 1, &v);
    ID3D12GraphicsCommandList_DrawInstanced(cl, (UINT)(k / 8), 1, 0, 0);
}
static void resize_swapchain(int ww, int wh)
{
    ID3D12CommandQueue_Signal(queue, fence, ++fence_val);       /* earlier frames only: the open list is not submitted */
    wait_value(fence_val);
    for (int i = 0; i < NBACK; i++) if (backbuf[i]) { ID3D12Resource_Release(backbuf[i]); backbuf[i] = NULL; }
    HRESULT hr = IDXGISwapChain3_ResizeBuffers(swapchain, 0, (UINT)ww, (UINT)wh, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) LOG("d3d12: ResizeBuffers %dx%d failed (%08lx)", ww, wh, (unsigned long)hr);
    get_backbuffers();
    sc_w = ww; sc_h = wh;
    LOG("d3d12: window %dx%d", ww, wh);
}
/* scale the finished frame (rtgt[cur ^ 1]) into the window, overlay, present, start the next frame */
static void present_front(void)
{
    int ww, wh; host_video_size(&ww, &wh);
    int visible = ww > 0 && wh > 0;
    /* room for the overlay (and its font upload) now: a ring flush between
     * the barriers below would rebind the game render target */
    ring_reserve(1u << 20);
    if (visible) {
        if (ww != sc_w || wh != sc_h) resize_swapchain(ww, wh);
        int vw = ww, vh = ww * 3 / 4;
        if (vh > wh) { vh = wh; vw = wh * 4 / 3; }
        int ox = (ww - vw) / 2, oy = (wh - vh) / 2;
        UINT bb = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);
        barrier(rtgt[cur ^ 1], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        barrier(backbuf[bb], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE r = cpu_at(rtv0, rtv_inc, 2 + (int)bb);
        ID3D12GraphicsCommandList_OMSetRenderTargets(cl, 1, &r, FALSE, NULL);
        bound_rt = -1;
        float black[4] = { 0, 0, 0, 1 };
        ID3D12GraphicsCommandList_ClearRenderTargetView(cl, r, black, 0, NULL);
        D3D12_VIEWPORT vp = { (float)ox, (float)oy, (float)vw, (float)vh, 0, 1 };
        D3D12_RECT sr = { 0, 0, ww, wh };
        ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
        ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &sr);
        set_pso(pso_blit, 0);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 1, gpu_at(srv_gpu0, srv_inc, dxr_show_out() ? SLOT_RTOUT_SRV : SLOT_RT0 + (cur ^ 1)));
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cl, 2, gpu_at(smp_gpu0, smp_inc, SMP_LINEAR_CLAMP));
        ID3D12GraphicsCommandList_DrawInstanced(cl, 3, 1, 0, 0);
        { int port_toast_active(void); if (portmenu_open || port_toast_active()) draw_overlay(ww, wh); }
        barrier(backbuf[bb], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        barrier(rtgt[cur ^ 1], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    list_submit();
    if (visible) check_removed(IDXGISwapChain3_Present(swapchain, 1, 0), "Present");
    poll_debug_messages();
    host_pump();
    next_frame();
}

extern volatile int shot_request;
extern char shot_dir[];
/* rgba: the pixels are R8G8B8A8 (DXR debug image), else B8G8R8A8 */
static void save_shot_px(const uint8_t *px, int rgba)
{
    static int n; char p[600];
    int w = W * S, h = H * S;
    if (!px) return;
    HANDLE f = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 1000000 && f == INVALID_HANDLE_VALUE; tries++) {   /* was 1000: with 7900 files the first 7 F12 saved nothing */     /* never overwrite an earlier screenshot */
        sprintf(p, "%s\\shot_%03d.bmp", shot_dir, n++);
        f = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (f != INVALID_HANDLE_VALUE) {
        uint32_t sz = 54 + (uint32_t)w * h * 3;
        uint8_t hd[54]; memset(hd, 0, sizeof hd); hd[0] = 'B'; hd[1] = 'M';
        memcpy(hd + 2, &sz, 4); hd[10] = 54; hd[14] = 40;
        memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 24;
        DWORD wr; WriteFile(f, hd, 54, &wr, NULL);
        uint8_t *line = malloc((size_t)w * 3 + 4);
        for (int y = h - 1; y >= 0; y--) {          /* BMP rows go bottom-up */
            const uint8_t *s = px + (size_t)y * readback_pitch;
            for (int x = 0; x < w; x++) { line[x * 3] = s[x * 4 + (rgba ? 2 : 0)]; line[x * 3 + 1] = s[x * 4 + 1]; line[x * 3 + 2] = s[x * 4 + (rgba ? 0 : 2)]; }
            WriteFile(f, line, (DWORD)w * 3, &wr, NULL);
        }
        free(line);
        CloseHandle(f);
        LOG("d3d12: screenshot %s%s", p, rgba ? " (DXR image)" : "");
    }
    read_rt_done();
}
static void save_shot(void)
{
    save_shot_px(read_rt(cur), 0);
    /* debug view: also the ray-traced image of the same frame (dxr_frame just ran) */
    if (dxr_show_out())
        save_shot_px(read_res(rt_out, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, DXGI_FORMAT_R8G8B8A8_UNORM), 1);
}
static void apply_port_cfg(void)
{
    extern int subpix_on, simstate_off; extern volatile int fps_request;
    static int fps_now = -1; static float view_now = -1;
    { extern void set_view_distance(float); extern int fog_follow_on; fog_follow_on = port_cfg.fogfollow;
      float k = port_view_scale(), f = port_cfg.fogfollow ? 1.0f / k : 1.0f;
      if (k != view_now) { view_now = k; set_view_distance(k); }
      if (f != fogscale) { flush(); fogscale = f; } }
    if (gl_toggle_req) {
        if (gl_toggle_req == 1) { port_cfg.growth = port_cfg.growth == 0 ? 2 : port_cfg.growth < 4 ? 4 : 0; LOG("F9: polygon growth %.2f px", port_growth()); }
        else if (gl_toggle_req == 3) { port_cfg.subpix ^= 1; LOG("F11: sub-pixel vertices %d", port_cfg.subpix); }
        else { port_cfg.halftex ^= 1; LOG("F10: half-texel offset %d", port_cfg.halftex); }
        gl_toggle_req = 0;
    }
    if (!getenv("S2CRACK")) crack_px = port_growth();
    subpix_on = port_cfg.subpix; simstate_off = !port_cfg.interp;
    if (port_cfg.halftex != halftex) { flush(); halftex = port_cfg.halftex; }
    if (port_cfg.fps != fps_now) { if (fps_now >= 0) fps_request = port_cfg.fps; fps_now = port_cfg.fps; }
    batch_valid = 0;
}
static void d3d_swap(int interval)
{
    (void)interval;
    { static int n; if (n++ < 5 || n % 600 == 0) LOG("d3d12: swap %d", n); }
    flush();
    { static uint64_t t0; static int frames_n; uint64_t t = host_time_us(); frames_n++; if (!t0) t0 = t;
      if (t - t0 >= 500000) { game_fps = frames_n * 1e6f / (float)(t - t0); frames_n = 0; t0 = t; } }
    portmenu_frame();
    apply_port_cfg();
    if (getenv("S2HALFALT")) { flush(); halftex ^= 1; }
    if (getenv("S2CRACKALT")) { static float keep = -1; if (keep < 0) keep = crack_px; crack_px = crack_px > 0 ? 0 : keep; }
    dxr_frame();
    pend_to_frame();   /* the trace is recorded: textures destroyed this frame may now retire with it */
    p0_frame();
    { extern volatile int shot_burst; if (shot_burst > 0) { shot_burst--; shot_request = 1; } }   /* remote "burst N": N frames in a row */
    if (shot_request) { shot_request = 0; save_shot(); }
    if (rt_mrt) { float zero[4] = { 0, 0, 0, 0 }; flush(); ID3D12GraphicsCommandList_ClearRenderTargetView(cl, cpu_at(rtv0, rtv_inc, 2 + NBACK), zero, 0, NULL); }
    rt_seen3d = 0;
    { static uint64_t last; extern int sky_probe_on(void); uint64_t now = host_time_us(); if (now - last > 1000000 && sky_probe_on()) { last = now; sky_log_left = 6; } }   /* SK1 probe: the next frame's first triangles */
    cur ^= 1;                       /* old back becomes front */
    present_front();
    if ((getenv("S2ZBUF") && atoi(getenv("S2ZBUF"))) || (getenv("S2NR3") && atoi(getenv("S2NR3")))) ID3D12GraphicsCommandList_ClearDepthStencilView(cl, dsv0, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);   /* see d3d_triangles; NR3 native world */
    /* the options menu freezes the game: keep showing the last frame */
    while (portmenu_open) {
        host_sleep_ms(15);
        portmenu_frame(); apply_port_cfg();
        present_front();
    }
    batch_valid = 0;
}

const RBackend render_d3d12 = {
    "d3d12", d3d_init, d3d_shutdown, d3d_clear, d3d_triangles, d3d_lines, d3d_tex_create, d3d_tex_destroy, d3d_fog_table,
    d3d_lfb_read, d3d_lfb_write, d3d_swap, d3d_width, d3d_height
};
