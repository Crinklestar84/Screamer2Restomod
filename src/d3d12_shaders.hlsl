/* Direct3D 12 shaders for render_d3d12.c, compiled at build time by DXC
 * (build.cmd) into build_win\d3d12_*.h.
 * The game shader is a line-by-line port of the OpenGL backend's GLSL
 * (render_gl.c): Glide combine units, chroma key, alpha test, fog table,
 * z / w depth. Keep both in step. */

cbuffer Draw : register(b0)
{
    int4   cc0;      /* colour combine: func, factor, local, other */
    int4   cc1;      /* invert, texture on, chroma on, alpha test func */
    int4   ac0;      /* alpha combine: func, factor, local, other */
    int4   ac1;      /* invert, fog mode, depth mode, nearest */
    int4   tc0;      /* texture combine: rgb func, rgb factor, a func, a factor */
    int4   tc1;      /* rgb invert, a invert, half-texel, lfb blit */
    float4 konst;    /* constant colour (rgba 0..1) */
    float4 chroma;   /* chroma key rgb, tolerance */
    float4 fogcol;   /* fog rgb, fog w scale */
    float4 misc;     /* alpha ref (0..255), depth bias, 2/W, 2/H */
    float4 fogtab[16];
    int4   ext;      /* x: DXR mask value written to render target 1 */
};

Texture2D    tex : register(t0);
SamplerState smp : register(s0);

/* ------------------------------------------------------------ game */
struct VSIn  { float2 pos : POSITION; float ooz : OOZ; float oow : OOW; float4 col : COLOR; float2 st : TEXCOORD; };
struct PSIn  {
    float4 pos : SV_Position;
    noperspective float4 col : COLOR;
    noperspective float  ooz : OOZ;
    noperspective float  oow : OOW;
    float2 uv : TEXCOORD;
};
struct PSOut { float4 col : SV_Target; float4 mask : SV_Target1; float depth : SV_Depth; };   /* mask: DXR, r = ext.x / 2, a = blend weight */

PSIn VSMain(VSIn i)
{
    PSIn o;
    float w = i.oow > 1e-7 ? 1.0 / i.oow : 1.0;
    float2 ndc = float2(i.pos.x * misc.z - 1.0, 1.0 - i.pos.y * misc.w);
    o.pos = float4(ndc * w, 0.0, w);
    o.col = i.col / 255.0; o.ooz = i.ooz; o.oow = i.oow; o.uv = i.st * w;
    return o;
}

float2 tex_size() { float w, h; tex.GetDimensions(w, h); return float2(w, h); }
bool is_key(float3 c) { return all(abs(c - chroma.rgb) < chroma.aaa); }

/* chroma-keyed fetch: bilinear over the non-key texels only, so neither the
   key colour nor a fringe of it leaks into the image */
float4 tex_ck(float2 uv)
{
    float2 ts = tex_size();
    if (ac1.w != 0) { float4 t = tex.SampleLevel(smp, uv, 0); if (is_key(t.rgb)) discard; return t; }
    float2 p = uv * ts - 0.5; float2 f = frac(p); float2 b = floor(p);
    float4 acc = 0; float ws = 0;
    [unroll] for (int k = 0; k < 4; k++) {
        float2 o = float2(float(k & 1), float(k >> 1));
        float4 t = tex.SampleLevel(smp, (b + o + 0.5) / ts, 0);
        float wgt = (o.x > 0.5 ? f.x : 1.0 - f.x) * (o.y > 0.5 ? f.y : 1.0 - f.y);
        if (!is_key(t.rgb)) { acc += t * wgt; ws += wgt; }
    }
    if (ws < 0.5) discard;
    return acc / ws;
}

float fac(int f, float local, float other_a, float local_a, float tex_a)
{
    if (f == 0) return 0.0; if (f == 1) return local; if (f == 2) return other_a; if (f == 3) return local_a;
    if (f == 4) return tex_a; if (f == 9) return 1.0 - local; if (f == 10) return 1.0 - other_a;
    if (f == 11) return 1.0 - local_a; if (f == 12) return 1.0 - tex_a; return 1.0;
}
float comb(int fn, int f, float local, float other, float local_a, float other_a, float tex_a, int inv)
{
    float k = fac(f, local, other_a, local_a, tex_a); float r;
    if (fn == 0) r = 0.0; else if (fn == 1) r = local; else if (fn == 2) r = local_a;
    else if (fn == 3) r = k * other; else if (fn == 4) r = k * other + local; else if (fn == 5) r = k * other + local_a;
    else if (fn == 6) r = k * (other - local); else if (fn == 7) r = k * (other - local) + local;
    else if (fn == 8) r = k * (other - local) + local_a; else if (fn == 9) r = local - k * local;
    else if (fn == 16) r = local_a - k * local; else r = local;
    r = saturate(r); return inv != 0 ? 1.0 - r : r;
}
float fog_entry(int i) { return fogtab[i >> 2][i & 3]; }
float fog_w(int i) { return exp2(3.0 + float(i >> 2)) / float(8 - (i & 3)); }
float fog_lookup(float w)
{
    w *= fogcol.a;
    if (w <= 1.0) return fog_entry(0);
    for (int i = 1; i < 64; i++) {
        float wi = fog_w(i);
        if (w < wi) { float w0 = fog_w(i - 1); return lerp(fog_entry(i - 1), fog_entry(i), (w - w0) / (wi - w0)); }
    }
    return fog_entry(63);
}

PSOut PSMain(PSIn i)
{
    PSOut o; o.mask = float4(float(ext.x) * 0.125, 0, 0, 1);   /* 0 HUD, .125 background, .25 game 3D, .375 car glass, .5 native world, .625 car body */
    if (tc1.w != 0) {   /* linear frame buffer write */
        float4 t = tex.SampleLevel(smp, i.uv, 0); if (t.a < 0.5) discard;
        o.col = float4(t.rgb, 1.0); o.depth = i.pos.z; return o;
    }
    float4 tx = 0;
    if (cc1.y != 0) {
        bool ck = cc1.z != 0 && cc0.w == 1;
        float2 tuv = i.uv + (tc1.z != 0 && ac1.w == 0 ? 0.5 / tex_size() : float2(0.0, 0.0));
        float4 t = ck ? tex_ck(tuv) : tex.SampleLevel(smp, tuv, 0);
        tx.r = comb(tc0.x, tc0.y, t.r, 0.0, t.a, 0.0, t.a, tc1.x);
        tx.g = comb(tc0.x, tc0.y, t.g, 0.0, t.a, 0.0, t.a, tc1.x);
        tx.b = comb(tc0.x, tc0.y, t.b, 0.0, t.a, 0.0, t.a, tc1.x);
        tx.a = comb(tc0.z, tc0.w, t.a, 0.0, t.a, 0.0, t.a, tc1.y);
    }
    float4 it = saturate(i.col);
    float3 loc = cc0.z == 1 ? konst.rgb : it.rgb;
    float3 oth = cc0.w == 1 ? tx.rgb : (cc0.w == 2 ? konst.rgb : it.rgb);
    float la = ac0.z == 1 ? konst.a : it.a;
    float oa = ac0.w == 1 ? tx.a : (ac0.w == 2 ? konst.a : it.a);
    if (cc1.z != 0 && !(cc1.y != 0 && cc0.w == 1) && is_key(oth)) discard;
    float3 c;
    c.r = comb(cc0.x, cc0.y, loc.r, oth.r, la, oa, tx.a, cc1.x);
    c.g = comb(cc0.x, cc0.y, loc.g, oth.g, la, oa, tx.a, cc1.x);
    c.b = comb(cc0.x, cc0.y, loc.b, oth.b, la, oa, tx.a, cc1.x);
    float a = comb(ac0.x, ac0.y, la, oa, la, oa, tx.a, ac1.x);
    int at = cc1.w;
    if (at != 7) {
        float A = floor(a * 255.0 + 0.5), R = misc.x;
        bool pass = at == 1 ? A < R : at == 2 ? A == R : at == 3 ? A <= R : at == 4 ? A > R :
                    at == 5 ? A != R : at == 6 ? A >= R : false;
        if (!pass) discard;
    }
    float w = i.oow > 1e-7 ? 1.0 / i.oow : 1e7;
    if (ac1.y != 0) { float f = (ac1.y & 3) == 1 ? it.a : fog_lookup(w) / 255.0; c = lerp(c, fogcol.rgb, f); }
    o.col = float4(c, a); o.mask.a = a;
    if (ac1.z == 2 || ac1.z == 4) o.depth = saturate(log2(max(w - max(misc.y, 0.0), 1.0)) / 19.0);   /* w-buffer; bias = world units nearer (NR3: game triangles vs the native world) */
    else o.depth = saturate(1.0 - (i.ooz + misc.y) / 65536.0);
    return o;
}

/* ------------------------------------------------------------ present: scale the frame into the window */
struct BlitV { float4 pos : SV_Position; float2 uv : TEXCOORD; };
BlitV VSBlit(uint id : SV_VertexID)
{
    BlitV o; float2 t = float2((id << 1) & 2, id & 2);
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = t; return o;
}
float4 PSBlit(BlitV i) : SV_Target { return float4(tex.SampleLevel(smp, i.uv, 0).rgb, 1.0); }

/* ------------------------------------------------------------ port options overlay */
struct OvIn { float2 p : POSITION; float2 t : TEXCOORD; float4 c : COLOR; };
struct OvV  { float4 pos : SV_Position; float2 t : TEXCOORD; float4 c : COLOR; };
OvV VSOverlay(OvIn i)
{
    OvV o; o.pos = float4(i.p.x * misc.z - 1.0, 1.0 - i.p.y * misc.w, 0, 1); o.t = i.t; o.c = i.c; return o;
}
float4 PSOverlay(OvV i) : SV_Target
{
    float a = i.t.x < 0.0 ? 1.0 : tex.SampleLevel(smp, i.t, 0).r;
    return float4(i.c.rgb, i.c.a * a);
}

/* ------------------------------------------------------------ DXR (step 8, DXR plan items 2-3)
 * Debug view of the scene rebuilt in camera space (render_d3d12.c, dxr_*):
 * one ray per pixel from the eye through the game's projection. Inline ray
 * tracing (DXR 1.1 RayQuery), cs_6_5. BLAS geometry 0 = opaque triangles,
 * geometry 1 = masked (chroma key / alpha test), tested here per texel.
 * Camera space: X = (sx - cx) * w / f, Y = (sy / ys - cy) * w / f, Z = w. */
struct RtMat { int tex; uint flags; uint chroma; float tol; float uv[6]; uint color; uint atest; uint nrm; };   /* nrm: NC5, 1 + index of the triangle's 3 smoothed normals in rtnrm (native cars), 0 none; flags 0x20000 chrome */
RaytracingAccelerationStructure scene : register(t0, space1);
ByteAddressBuffer               rtverts : register(t1, space1);    /* float3 per vertex, 3 per triangle */
StructuredBuffer<RtMat>         rtmats : register(t2, space1);     /* one per triangle */
Texture2D<float4>               rttex[] : register(t0, space2);    /* every game texture slot */
SamplerState                    rtwrap : register(s0, space1);
SamplerState                    rtclamp : register(s1, space1);
SamplerState                    rtlin : register(s2, space1);    /* linear wrap: the sky env texture in reflections (point sampling drew long stretched lines on flat rear windows) */
RWTexture2D<float4>             rtout : register(u0, space1);
cbuffer Ray : register(b0, space1) { float4 rcam; float4 rsize; uint4 rinfo; float4 rparam; float4 rsun; float4 rsoft; float4 rsky; float4 rsky2; float4 rskyc; float4 rgi; float4 rcar; };   /* NC5 rcar: paint highlight, chrome strength, gloss exponent, smoothed normals present */   /* SK5 rgi: strength, range, rays per pixel, on */   /* SK3 sky (nrcam.c nr_sky_dxr): rsky = world up (camera space), u at the view direction ; rsky2 = horizon elevation, texture slot (bits), sky light, on ; rskyc = sky colour */   /* rsoft: sun radius (tangent), shadow rays per pixel */  /* cx, cy, f, ys ; out w, h, game/out x, y ; opaque count ; strength, road on, glass luma max ; sun direction (camera space, toward the sun), shadow strength (0 = off) */
Texture2D<float4>               rtframe : register(t3, space1);    /* the finished game frame */
Texture2D<float>                rtmask : register(t4, space1);     /* visible pixel: 1 opaque 3D, 0.5 background 2D (sky), 0 HUD */
ByteAddressBuffer               rtnrm : register(t8, space1);      /* NC5: smoothed car normals, 3 float3 per car triangle (render_d3d12.c dxr_smooth_cars) */

float3 rt_vert(uint i) { return asfloat(rtverts.Load3(i * 12)); }
uint rt_tri(uint geom, uint prim) { return geom == 0 ? prim : rinfo.x + prim; }
float3 rt_rgb(uint c) { return float3((c >> 16) & 255, (c >> 8) & 255, c & 255) / 255.0; }

float4 rt_texel_l(RtMat m, float2 b)   /* NC5b: linear filtering, for the colour of reflected points (point sampling drew blocky diamonds in the windows) */
{
    float2 uv = float2(m.uv[0], m.uv[1]) * (1.0 - b.x - b.y) + float2(m.uv[2], m.uv[3]) * b.x + float2(m.uv[4], m.uv[5]) * b.y;
    if (m.flags & 4) uv.x = saturate(uv.x);
    if (m.flags & 8) uv.y = saturate(uv.y);
    return rttex[NonUniformResourceIndex(m.tex)].SampleLevel(rtlin, uv, 0);
}
float4 rt_texel(RtMat m, float2 b)
{
    float2 uv = float2(m.uv[0], m.uv[1]) * (1.0 - b.x - b.y) + float2(m.uv[2], m.uv[3]) * b.x + float2(m.uv[4], m.uv[5]) * b.y;
    if (m.flags & 4) uv.x = saturate(uv.x);
    if (m.flags & 8) uv.y = saturate(uv.y);
    return rttex[NonUniformResourceIndex(m.tex)].SampleLevel(rtwrap, uv, 0);
}
/* the raster shader's chroma key / alpha test on one texel */
bool rt_pass(RtMat m, float4 t)
{
    if ((m.flags & 1) && all(abs(t.rgb - rt_rgb(m.chroma)) < m.tol)) return false;
    if (m.flags & 2) {
        uint f = m.atest & 255; float A = floor(t.a * 255.0 + 0.5), R = float(m.atest >> 8);
        bool p = f == 1 ? A < R : f == 2 ? A == R : f == 3 ? A <= R : f == 4 ? A > R : f == 5 ? A != R : f == 6 ? A >= R : f == 7;
        if (!p) return false;
    }
    return true;
}

[numthreads(8, 8, 1)]
void CSDebug(uint2 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)rsize.x || id.y >= (uint)rsize.y) return;
    float2 g = (float2(id) + 0.5) * rsize.zw;                       /* game pixels */
    float3 d = normalize(float3((g.x - rcam.x) / rcam.z, (g.y / rcam.w - rcam.y) / rcam.z, 1.0));
    RayDesc r; r.Origin = float3(0, 0, 0); r.Direction = d; r.TMin = 0.5; r.TMax = 1e7;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, 1, r);   /* debug view: the frame's triangles only */
    while (q.Proceed()) {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
            RtMat m = rtmats[rt_tri(q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex())];
            if ((m.flags & 128) != 0) continue;   /* debug view = camera rays */
            if (m.tex < 0 || rt_pass(m, rt_texel(m, q.CandidateTriangleBarycentrics()))) q.CommitNonOpaqueTriangleHit();
        }
    }
    float3 c = float3(0.10, 0.12, 0.25) * (1.0 - g.y / 600.0);     /* miss: dark sky gradient */
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        uint t = rt_tri(q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex());
        RtMat m = rtmats[t];
        float3 a = rt_vert(t * 3), b = rt_vert(t * 3 + 1), e = rt_vert(t * 3 + 2);
        float3 n = normalize(cross(b - a, e - a));
        if (dot(n, d) > 0) n = -n;
        float lit = 0.35 + 0.65 * saturate(dot(n, -d));
        float3 albedo = m.tex >= 0 ? rt_texel(m, q.CommittedTriangleBarycentrics()).rgb : rt_rgb(m.color);
        c = albedo * lit;
    }
    rtout[id] = float4(c, 1.0);
}

/* ------------------------------------------------------------ DXR reflections (step 8c), composited onto the game frame */
struct RtHit { bool hit; float t; float3 n; uint tri; float2 bary; };
/* SK4b: instance 1 = the static world (world space, render_d3d12.c dxr_static_world): its triangle ids carry bit 31 */
ByteAddressBuffer               stverts : register(t5, space1);
StructuredBuffer<RtMat>         stmats : register(t6, space1);
RtMat rt_m(uint t) { if ((t & 0x80000000u) != 0) return stmats[t & 0x7fffffffu]; return rtmats[t]; }
uint rt_tri_i(uint inst, uint id, uint geom, uint prim) { return (geom == 0 ? prim : id + prim) | (inst == 1 ? 0x80000000u : 0u); }
/* mask: 1 = the frame's triangles (camera space), 2 = the static world; vis = a camera ray (what the screen shows): mask 1
 * only, and the ray-structure-only triangles (flag 128: car back faces, out-of-view casters) are not seen */
RtHit rt_trace_k(float3 o, float3 d, float tmin, uint mask, bool vis, float tmax)
{
    RayDesc r; r.Origin = o; r.Direction = d; r.TMin = tmin; r.TMax = tmax;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, mask, r);
    while (q.Proceed()) {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
            RtMat m = rt_m(rt_tri_i(q.CandidateInstanceIndex(), q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex()));
            if (vis && (m.flags & 128) != 0) continue;
            if (m.tex < 0 || rt_pass(m, rt_texel(m, q.CandidateTriangleBarycentrics()))) q.CommitNonOpaqueTriangleHit();
        }
    }
    RtHit h; h.hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT; h.t = 0; h.n = float3(0, -1, 0); h.tri = 0; h.bary = 0;
    if (h.hit) {
        h.t = q.CommittedRayT(); h.tri = rt_tri_i(q.CommittedInstanceIndex(), q.CommittedInstanceID(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex()); h.bary = q.CommittedTriangleBarycentrics();
        if ((h.tri & 0x80000000u) != 0) {
            uint t = h.tri & 0x7fffffffu;
            float3 a = asfloat(stverts.Load3(t * 36)), b = asfloat(stverts.Load3(t * 36 + 12)), e = asfloat(stverts.Load3(t * 36 + 24));
            h.n = normalize(mul(q.CommittedObjectToWorld3x4(), float4(cross(b - a, e - a), 0)));
        } else {
            float3 a = rt_vert(h.tri * 3), b = rt_vert(h.tri * 3 + 1), e = rt_vert(h.tri * 3 + 2);
            h.n = normalize(cross(b - a, e - a));
        }
        if (dot(h.n, d) > 0) h.n = -h.n;
    }
    return h;
}
RtHit rt_trace_m(float3 o, float3 d, float tmin, bool vis) { return rt_trace_k(o, d, tmin, vis ? 1u : 0xffu, vis, 1e7); }
/* the nearest reflective glass triangle (flag 16) along a camera ray, through anything else: on a glass pixel the camera
 * ray may miss the crude glass polygon and hit the car's far side (its wheel then showed through the reflection) */
RtHit rt_trace_glass(float3 d)
{
    RayDesc r; r.Origin = float3(0, 0, 0); r.Direction = d; r.TMin = 0.5; r.TMax = 1e7;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> q;
    q.TraceRayInline(scene, RAY_FLAG_FORCE_NON_OPAQUE, 1, r);
    while (q.Proceed()) {
        uint t = rt_tri_i(q.CandidateInstanceIndex(), q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex());
        if ((rt_m(t).flags & 16) != 0) q.CommitNonOpaqueTriangleHit();
    }
    RtHit h; h.hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT; h.t = 0; h.n = float3(0, -1, 0); h.tri = 0; h.bary = 0;
    if (h.hit) {
        h.t = q.CommittedRayT(); h.tri = rt_tri_i(q.CommittedInstanceIndex(), q.CommittedInstanceID(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex()); h.bary = q.CommittedTriangleBarycentrics();
        float3 a = rt_vert(h.tri * 3), b = rt_vert(h.tri * 3 + 1), e = rt_vert(h.tri * 3 + 2);
        h.n = normalize(cross(b - a, e - a)); if (dot(h.n, d) > 0) h.n = -h.n;
    }
    return h;
}
RtHit rt_trace(float3 o, float3 d, float tmin) { return rt_trace_k(o, d, tmin, 0xffu, false, 1e7); }
/* SK3: the native sky dome (nrcam.c sky_dome) in a camera-space direction: same picture, same mapping */
float3 rt_sky(float3 rd)
{
    float3 U = rsky.xyz;
    float3 fh = float3(0, 0, 1) - U * U.z; fh = dot(fh, fh) > 1e-6 ? normalize(fh) : float3(0, 0, 1);
    float3 rh = cross(U, fh); if (rh.x < 0) rh = -rh;              /* screen right (+x) side */
    float rel = atan2(dot(rd, rh), dot(rd, fh)), e = asin(clamp(dot(rd, U), -1.0, 1.0));
    float2 uv = float2(rsky.w + rel / 3.14159265, clamp(0.996 - 0.497 * abs(e - rsky2.x), 0.004, 0.996));
    if (rsky2.x > 50.0) {   /* menus (nrcam.c, horizon sentinel 100): the background, all around */
        if (asuint(rsky2.y) == 0xfffffffdu) return rskyc.rgb;   /* G1 garage (3D room in the ray scene): a miss = neutral */
        if (asuint(rsky2.y) == 0xfffffffeu) {   /* drawn by the CPU (LFB): the finished frame's background pixels, upper band (the car sits in the middle) */
            float2 sp = float2((0.5 + 0.5 * rel / 3.14159265) * (rsize.x - 1), (0.40 - 0.25 * e) * (rsize.y - 1));
            [loop] for (int i = 0; i < 12; i++) {
                float2 c = clamp(float2(sp.x + ((i & 1) ? 1 : -1) * (i >> 1) * 24.0 * rsize.x / 640.0, sp.y + (i >> 2) * 12.0 * rsize.y / 480.0), float2(0, 0), rsize.xy - 1);
                float m = rtmask[uint2(c)]; if (m > 0.06 && m < 0.19) return rtframe[uint2(c)].rgb; }
            return rskyc.rgb; }
        uv = float2(0.5 + rel / 6.2831853, clamp(0.62 - 0.30 * e, 0.30, 0.92)); }
    Texture2D sk = rttex[NonUniformResourceIndex(asuint(rsky2.y))];
    float2 o = float2(0.004, 0.006);                                /* linear + 4 taps: soft, as seen through glass */
    return 0.25 * (sk.SampleLevel(rtlin, uv + o, 0).rgb + sk.SampleLevel(rtlin, uv - o, 0).rgb + sk.SampleLevel(rtlin, uv + float2(o.x, -o.y), 0).rgb + sk.SampleLevel(rtlin, uv + float2(-o.x, o.y), 0).rgb);
}

/* camera-space direction / point -> output pixel */
float2 rt_project(float3 p) { float2 g = float2(rcam.x + rcam.z * p.x / p.z, (rcam.y + rcam.z * p.y / p.z) * rcam.w); return g / rsize.zw; }
bool rt_onscreen(float2 px) { return all(px >= 0) && all(px < rsize.xy); }

/* mask levels (render target 1): .625 car body, .5 native world, .375 car glass (reflective texture), .25 other game 3D, .125 background 2D (sky), 0 HUD */
bool rt_is3d(uint2 p) { return rtmask[p] > 0.19; }
bool rt_isglass(uint2 p) { float m = rtmask[p]; return m > 0.31 && m < 0.44; }
bool rt_iscar(uint2 p) { float m = rtmask[p]; return m > 0.56 && m < 0.69; }
bool rt_isnative(uint2 p) { float m = rtmask[p]; return m > 0.44 && m < 0.56; }
bool rt_issky(uint2 p) { float m = rtmask[p]; return m > 0.06 && m < 0.19; }

/* ------------------------------------------------------------ SK5 sky occlusion + 1-bounce light (2026-12-08)
 * CSGi: per native world / car pixel, rgi.z cosine rays from the visible point, up to rgi.y units, through the whole scene
 * (static world + the frame's cars). A miss sees the sky (the dome's colour in that direction, SK3), a hit sees the hit
 * surface's texture lit by the sun (no shadow test) and the sky. The mean over the rays divided by the open-sky value is
 * the factor that modulates the game's baked lighting (1 = open sky). rgb = factor, a = view distance (denoise guide; < 0:
 * no value). The pattern is fixed per pixel (no temporal pass yet): the reflection pass blurs it, edge-aware. */
RWTexture2D<float4>             rtgi : register(u1, space1);
Texture2D<float4>               rtgis : register(t7, space1);
float3 rt_gi_ref() { return rsky2.w > 0.5 && rsky2.w < 1.5 && rsky2.x < 50.0 ? max(rskyc.rgb, 0.05) : float3(0.6, 0.6, 0.6); }

[numthreads(8, 8, 1)]
void CSGi(uint2 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)rsize.x || id.y >= (uint)rsize.y) return;
    float4 o = float4(1, 1, 1, -1);
    if ((rt_isnative(id) || rt_iscar(id) || rt_isglass(id)) && rsky2.w < 1.5) {          /* map07 (no sky): nothing */
        float2 g = (float2(id) + 0.5) * rsize.zw;
        float3 d = normalize(float3((g.x - rcam.x) / rcam.z, (g.y / rcam.w - rcam.y) / rcam.z, 1.0));
        RtHit h = rt_trace_m(float3(0, 0, 0), d, 0.5, true);
        if (h.hit && (rt_m(h.tri).flags & 64) == 0) {                 /* not the car in a tunnel (the game bakes that shade) */
            float3 n = dot(h.n, d) > 0 ? -h.n : h.n, p = d * h.t + n * (0.5 + 0.002 * h.t);
            float3 tx = normalize(abs(n.y) < 0.9 ? cross(n, float3(0, 1, 0)) : cross(n, float3(1, 0, 0))), ty = cross(n, tx);
            float3 ref = rt_gi_ref(), sum = 0;
            int nr = max(1, (int)rgi.z);
            float r0 = frac(52.9829189 * frac(dot(float2(id), float2(0.06711056, 0.00583715))));   /* interleaved gradient noise */
            float r1 = frac(r0 * 7.31 + dot(float2(id), float2(0.7548776, 0.5698403)));
            [loop] for (int i = 0; i < nr; i++) {
                float u = frac(r0 + (i + 0.5) / nr), v = frac(r1 + i * 0.6180340), s = sqrt(u), a = v * 6.2831853;
                float3 dir = normalize(tx * (s * cos(a)) + ty * (s * sin(a)) + n * sqrt(max(0.0, 1.0 - u)));
                RtHit c = rt_trace_k(p, dir, 0.5, 0xffu, false, rgi.y);
                float3 L;
                if (!c.hit) L = rsky2.w > 0.5 && rsky2.x < 50.0 ? rt_sky(dir) : ref;   /* (menus, x = 100: the background is for reflections only, not a light: neutral as before) */
                else {
                    RtMat m = rt_m(c.tri);
                    float3 alb = m.tex >= 0 ? rt_texel(m, c.bary).rgb * rt_rgb(m.color) : rt_rgb(m.color);
                    float sl = rsun.w > 0 ? saturate(dot(c.n, rsun.xyz)) : 0.5;
                    L = alb * (ref * 0.5 + sl);                         /* bounce: the hit surface lit by the sky and the sun */
                }
                sum += L;
            }
            o = float4(clamp(sum / nr / ref, 0.0, 2.0), h.t);
        }
    }
    rtgi[id] = o;
}
/* edge-aware blur of the GI buffer (7 x 7 taps, spaced), then the strength (rgi.x) and a clamp */
float3 rt_gi_factor(uint2 id)
{
    float4 c = rtgis[id];
    if (c.a <= 0) return float3(1, 1, 1);
    float st = max(1.0, rsize.x / 640.0), wsum = 0; float3 s = 0;
    [loop] for (int y = -3; y <= 3; y++) [loop] for (int x = -3; x <= 3; x++) {
        int2 q = clamp(int2(id) + int2(x, y) * (int)st, int2(0, 0), int2(rsize.xy) - 1);
        float4 t = rtgis[q];
        if (t.a <= 0) continue;
        float w = exp(-abs(t.a - c.a) / (0.03 * c.a + 1.0)) * exp(-(x * x + y * y) / 12.0);
        s += t.rgb * w; wsum += w;
    }
    float3 f = clamp(s / max(wsum, 1e-4), 0.45, 1.3);
    return lerp(float3(1, 1, 1), f, saturate(rgi.x));
}

[numthreads(8, 8, 1)]
void CSReflect(uint2 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)rsize.x || id.y >= (uint)rsize.y) return;
    float3 col = rtframe[id].rgb;
    if (rgi.w > 0.5) col *= rt_gi_factor(id);                      /* SK5: sky occlusion + bounce light, denoised (CSGi wrote the buffer) */
    rtout[id] = float4(col, 1.0);
    if ((rinfo.w & 1) != 0) {                                       /* S2REFLDBG=1: mask classes: glass blue, car body red, native world green, other game 3D yellow, sky cyan */
        float3 dc = rt_isglass(id) ? float3(0, 0.3, 1) : rt_iscar(id) ? float3(1, 0, 0) : rt_isnative(id) ? float3(0, 0.8, 0) : rt_is3d(id) ? float3(1, 1, 0) : rt_issky(id) ? float3(0, 1, 1) : col;
        rtout[id] = float4(lerp(col, dc, 0.6), 1.0); return;
    }
    if (!rt_is3d(id)) return;                                       /* HUD, sky, 2D: untouched */
    float2 g = (float2(id) + 0.5) * rsize.zw;
    float3 d = normalize(float3((g.x - rcam.x) / rcam.z, (g.y / rcam.w - rcam.y) / rcam.z, 1.0));
    RtHit h = rt_trace_m(float3(0, 0, 0), d, 0.5, true);
    if (rt_isglass(id) && (rinfo.w & 2) != 0 && (!h.hit || (rt_m(h.tri).flags & 16) == 0)) { RtHit hg = rt_trace_glass(d); if (hg.hit) h = hg; }   /* native glass pixel: the glass itself */
    if (!h.hit) return;
    bool recvcar = rt_iscar(id) || rt_isglass(id);
    float sunvis = 0;                                               /* NC5: the sun reaches this point (car paint highlights) */
    if (rsun.w > 0 && (rt_isnative(id) || recvcar)) {              /* sun shadows on the native world and the native cars (nrcam.c nr_sun_dxr; env S2SHADOW, S2SUN, S2SUNSIZE, S2SHADOWRAYS) */
        uint rf = rt_m(h.tri).flags;
        uint recv = (rf & 32) != 0 ? ((rf >> 8) & 255) : 0;         /* the receiving car's number (0: the world) */
        if (!recvcar || recv != 0) {                                /* a car pixel whose ray hit no car: depths disagree, leave it */
            float3 n = dot(h.n, d) > 0 ? -h.n : h.n;                /* the side the camera sees */
            bool carsonly = (rinfo.w & 8) != 0;                      /* only the native cars cast (S2SHADOWALL=0, default) */
            float lit = (carsonly || recvcar) ? 1.0 : saturate(dot(n, rsun.xyz) * 5.0);   /* facing away from the sun: in shade (world only; the car shading is in its textures) */
            bool indoor = false;
            if (rsoft.z > 0.5 && dot(rsky.xyz, rsky.xyz) > 0.5) {         /* SK4b: under a roof of the static world (tunnel, bridge: the game bakes that shade) = no sun
                                                                           shadow; only the static world is tested, so the car above the road is never a "roof" */
                float3 U = rsky.xyz, ro = d * h.t + n * (0.5 + 0.002 * h.t), ax = normalize(abs(U.x) < 0.9 ? cross(U, float3(1, 0, 0)) : cross(U, float3(0, 0, 1))), ay = cross(U, ax);
                int roof = 0;
                [unroll] for (int j = 0; j < 3; j++) { float a = j * 2.0943951; RtHit c = rt_trace_k(ro, normalize(U + (ax * cos(a) + ay * sin(a)) * 0.3), 0.5, 2u, false, 6000.0); if (c.hit) roof++; }
                indoor = roof == 3;
            }
            if (lit > 0 && !indoor) {
                /* soft edges: rays spread over the sun disc (radius rsoft.x), a golden-angle spiral turned per pixel */
                float3 sd = rsun.xyz;
                float3 tx = normalize(abs(sd.y) < 0.9 ? cross(sd, float3(0, 1, 0)) : cross(sd, float3(1, 0, 0))), ty = cross(sd, tx);
                int nr = max(1, (int)rsoft.y);
                float rot = frac(52.9829189 * frac(dot(float2(id), float2(0.06711056, 0.00583715)))) * 6.2831853;
                float3 o = d * h.t + n * (0.5 + 0.002 * h.t);
                float hits = 0;
                [loop] for (int i = 0; i < nr; i++) {
                    float r = nr > 1 ? sqrt((i + 0.5) / nr) * rsoft.x : 0.0, a = i * 2.39996323 + rot;
                    RtHit s = rt_trace(o, normalize(sd + (tx * cos(a) + ty * sin(a)) * r), 0.5);
                    if (s.hit) {
                        uint sf = rt_m(s.tri).flags; bool scar = (sf & 32) != 0; uint sid = (sf >> 8) & 255;
                        if ((!carsonly || scar) && !(scar && recv != 0 && sid == recv)) hits += 1.0;   /* a car never shades itself */
                    }
                }
                lit *= 1.0 - hits / nr;
            }
            float3 shade = 1.0 - rsun.w;                            /* in shadow: lit by the sky only */
            if (rsky2.w > 0) { float3 sc = rskyc.rgb / max(dot(rskyc.rgb, float3(0.299, 0.587, 0.114)), 0.05); shade *= lerp(float3(1, 1, 1), sc, saturate(rsky2.z)); }   /* SK3 sky light: shade takes the sky's colour */
            if (!indoor) col *= lerp(shade, float3(1, 1, 1), lit);
            sunvis = indoor || (rt_m(h.tri).flags & 64) != 0 ? 0.0 : lit * saturate(rsun.w * 3.0);
            rtout[id] = float4(col, 1.0);
        }
    }
    bool win = (rt_m(h.tri).flags & 16) != 0 && rt_isglass(id);   /* reflective texture (S2REFLTEX: car windows), and the screen really shows glass here (car depths are fudged: the ray may hit another part) */
    float gw = 1.0;                                                 /* glass weight: the game draws the window dark and the pillars light on the same glass triangles */
    bool clear = (rinfo.w & 2) != 0;                               /* native clear car glass (nrcam.c glass mode 2): the screen shows the inside, no darkness test, no tint */
    if (clear) {                                                    /* native glass (modes 2-3): the painted panels over it (roof, pillars, stripes) blend the mask toward car body (.625) by their alpha: reflect only where the glass really shows */
        float m = rtmask[id];
        win = (rt_m(h.tri).flags & 16) != 0 && m > 0.31 && m < 0.69;
        gw = saturate((0.625 - m) / 0.25);
        if (gw < 0.02) win = false;
    }
    if (win && !clear) {
        float L = 0, nL = 0; float st = 3.0 * rsize.x / 640.0;
        [unroll] for (int yy = -1; yy <= 1; yy++) [unroll] for (int xx = -1; xx <= 1; xx++) {
            uint2 q = uint2(clamp(float2(id) + float2(xx, yy) * st, float2(0, 0), rsize.xy - 1));
            if (rt_isglass(q)) { L += dot(rtframe[q].rgb, float3(0.299, 0.587, 0.114)); nL += 1; }
        }
        L /= max(nL, 1.0);
        gw = saturate((rparam.z - L) / 0.15);                       /* S2REFLDARK: the game pixel brightness above which it is a pillar, not glass */
        if (gw <= 0) win = false;
    }
    float up = -h.n.y;                                              /* camera y points down: road faces -y */
    float wet = rparam.y > 0.5 ? saturate((up - 0.80) / 0.15) : 0.0;   /* road: only with S2REFLROAD=1 */
    float paint = asfloat(rinfo.y);                                 /* car body strength (port menu) */
    RtMat mh = rt_m(h.tri);
    bool carpix = !win && rt_iscar(id) && (mh.flags & 32) != 0;
    bool metal = carpix && (mh.flags & 0x20000) != 0 && rcar.y > 0;   /* NC5: chrome (wheel rims) */
    bool body = carpix && (paint > 0 || metal || rcar.x > 0);
    if (wet <= 0 && !win && !body) return;
    float3 nb = h.n;                                                /* NC5: shading normal = the smoothed car normal (low-poly facets hidden) */
    bool nglass = win && clear;                                     /* NC5b: native car glass (modes 2-3) */
    if ((body || nglass) && rcar.w > 0 && mh.nrm != 0 && (h.tri & 0x80000000u) == 0) {
        uint b0 = (mh.nrm - 1) * 36;
        float3 ns = asfloat(rtnrm.Load3(b0)) * (1.0 - h.bary.x - h.bary.y) + asfloat(rtnrm.Load3(b0 + 12)) * h.bary.x + asfloat(rtnrm.Load3(b0 + 24)) * h.bary.y;
        if (dot(ns, ns) > 1e-8) { ns = normalize(ns); if (dot(ns, h.n) < 0) ns = -ns; nb = ns; }
    }
    float cosi = saturate(dot(-d, nb));
    float fres = 0.04 + 0.96 * pow(1.0 - cosi, 5.0);
    float g0 = (rinfo.w & 4) != 0 ? 0.6 : 0.25;                  /* dark opaque glass (mode 3): a mirror-like base, the inside is never seen */
    float k = win ? gw * saturate(rparam.w * (g0 + (1.0 - g0) * pow(1.0 - cosi, 3.0))) : min(rparam.x * wet * fres, 0.5 * rparam.x + 0.1);   /* glass: weak head-on, strong at grazing angles */
    float3 spec = 0, tint = 1;
    if (body) {                                                     /* car paint: clear coat, stronger at grazing angles, none on dark parts (tyres, grille) */
        float3 alb = mh.tex >= 0 ? rt_texel(mh, h.bary).rgb : rt_rgb(mh.color); float lb = dot(alb, float3(0.299, 0.587, 0.114));
        float shiny = saturate((lb - 0.08) * 4.0);
        k = saturate(paint * (0.25 + 0.75 * fres) * shiny);
        if (metal) { k = saturate(rcar.y * (0.55 + 0.45 * fres) * saturate((lb - 0.03) * 6.0)); tint = saturate(alb / max(lb, 0.05)) * saturate(0.35 + lb); }   /* chrome: a mirror tinted by its colour */
        if (sunvis > 0 && rcar.x > 0) {                             /* NC5: the sun's highlight in the clear coat (Blinn-Phong, sharp core + soft halo) */
            float3 L = rsun.xyz, H = normalize(L - d);
            float nh = saturate(dot(nb, H)), nl = saturate(dot(nb, L) * 4.0);
            float e = max(rcar.z, 4.0), sh = 1.6 * pow(nh, e) + 0.10 * pow(nh, e * 0.08);
            float fl = 0.5 + 0.5 * pow(1.0 - saturate(dot(H, -d)), 5.0);
            spec = rcar.x * sunvis * nl * sh * fl * (metal ? 1.5 * tint : lerp(0.25, 1.0, shiny)) * float3(1.0, 0.97, 0.9);
        }
    }
    if (nglass && sunvis > 0 && abs(rcar.w) > 1.001) {             /* NC5b: the sun in the window: sharper and stronger than on the paint (glass is smoother) */
        float3 L = rsun.xyz, H = normalize(L - d);
        float nh = saturate(dot(nb, H)), nl = saturate(dot(nb, L) * 4.0), e = max(rcar.z, 4.0) * 3.0;
        float fl = 0.5 + 0.5 * pow(1.0 - saturate(dot(H, -d)), 5.0);
        spec = (abs(rcar.w) - 1.0) * gw * sunvis * nl * fl * (2.5 * pow(nh, e) + 0.06 * pow(nh, e * 0.05)) * float3(1.0, 0.97, 0.9);
    }
    if (win && !clear) { col *= lerp(1.0, 0.45, saturate(rparam.w) * gw); rtout[id] = float4(col, 1.0); }   /* tinted glass: the dark car interior shows where the reflection is weak */
    if ((rinfo.w & 16) != 0 && rt_iscar(id)) { rtout[id] = float4(sunvis, saturate(dot(spec, 0.333)), ((body || nglass) && mh.nrm != 0) ? 0.25 + 0.75 * saturate(nb.y * -0.5 + 0.5) : 0.0, 1.0); return; }   /* S2CARDBG=1 */
    if (k < 0.004) { if (any(spec > 0)) rtout[id] = float4(col + spec, 1.0); return; }
    float3 p = d * h.t, rd = reflect(d, nb);
    if (dot(rd, h.n) < 0.05) rd = normalize(rd + h.n * (0.05 - dot(rd, h.n)));   /* the smoothed normal may send the ray into the flat triangle */
    RtHit r = rt_trace(p + h.n * 0.5, rd, 0.5);
    {   /* a car never reflects itself (its own wheels / fenders through the crude glass): go on past its own triangles */
        uint hf = rt_m(h.tri).flags, me = (hf & 32) != 0 ? ((hf >> 8) & 255) : 0xffffu; float tt = 0;
        [loop] for (int j = 0; j < 4 && r.hit; j++) {
            uint rf = rt_m(r.tri).flags; if ((rf & 32) == 0 || ((rf >> 8) & 255) != me) break;
            tt = r.t + 0.5; float3 o2 = p + h.n * 0.5 + rd * tt; RtHit r2 = rt_trace(o2, rd, 0.5); r2.t += tt; r = r2;
        } }
    float3 rc;
    if (r.hit) {
        float3 q = p + rd * r.t;
        float2 sp = q.z > 1.0 ? rt_project(q) : float2(-1, -1);
        bool seen = false;
        if (rt_onscreen(sp) && rt_is3d(uint2(sp))) {
            /* the game's own shading of that point, if the screen shows that point and not something in front */
            RtHit v = rt_trace_m(float3(0, 0, 0), normalize(q), 0.5, true);
            seen = v.hit && abs(v.t - length(q)) < 0.02 * length(q) + 2.0;
            bool hcar = (rt_m(r.tri).flags & 32) != 0, scar = rt_iscar(uint2(sp)) || rt_isglass(uint2(sp));
            if (hcar != scar) seen = false;                         /* the screen shows a car part the ray structure lacks (game-drawn wheels) in front of that point: not its colour */
        }
        if (seen) rc = rtframe[uint2(sp)].rgb;
        else {
            RtMat m = rt_m(r.tri);
            rc = (m.tex >= 0 ? rt_texel_l(m, r.bary).rgb * rt_rgb(m.color) : rt_rgb(m.color)) * (0.4 + 0.6 * saturate(dot(r.n, -rd)));
        }
    } else {
        if (rsky2.w > 0) {                                          /* SK3: the dome's sky, unless the point is under a roof (tunnel, bridge): the miss there is only a gap in the
                                                                       ray structure (the game draws what the camera sees), so the sky must not show: rays up from the point */
            float3 U = rsky.xyz, o = p + h.n * 0.5;
            float3 hz = rd - U * dot(rd, U); hz = dot(hz, hz) > 1e-6 ? normalize(hz) : float3(0, 0, 1);
            float cov = 0;
            if ((rt_m(h.tri).flags & 64) == 0 && rsky2.w < 1.5) [unroll] for (int j = 0; j < 3; j++) { float3 dir = normalize(U + hz * (j - 1) * 0.6 + cross(U, hz) * (j == 1 ? 0.5 : 0.0)); RtHit c = rt_trace(o, dir, 0.5); if (c.hit && c.t < 6000.0) cov += 1.0 / 3.0; }
            if ((rt_m(h.tri).flags & 64) != 0 || rsky2.w > 1.5) cov = 1;   /* the car is in a tunnel (game state), or the track has no sky (map07) */
            rc = cov >= 1 ? col * 0.45 : lerp(rt_sky(rd), col * 0.45, cov);
            rtout[id] = float4(lerp(col, rc * tint, k * (1.0 - 0.6 * cov)) + spec, 1.0); return; }
        if (rinfo.z != 0xffffffffu) {
            /* sky: the game's own glass env texture (cloudy sky), by direction: the screen holds no sky
               behind or above the camera (copying the top row made long streaks on rear windows) */
            float up = saturate(-rd.y);                             /* camera y points down */
            float2 uv = float2(atan2(rd.x, rd.z) * (2.0 / 3.14159265), (1.0 - up) * 0.9);   /* the texture 4 times around (v kept in 0..0.9: no wrap seam): a flat window shows a small cone of the sky, the low-res texture was magnified into lines */
            { Texture2D sk = rttex[NonUniformResourceIndex(rinfo.z)]; float2 o = float2(0.012, 0.02);   /* linear + 4 taps: soft clouds */
              rc = 0.25 * (sk.SampleLevel(rtlin, uv + o, 0).rgb + sk.SampleLevel(rtlin, uv - o, 0).rgb + sk.SampleLevel(rtlin, uv + float2(o.x, -o.y), 0).rgb + sk.SampleLevel(rtlin, uv + float2(-o.x, o.y), 0).rgb); }
            rtout[id] = float4(lerp(col, rc * tint, k) + spec, 1.0);
            return;
        }
        /* no env texture: the game frame in that direction, read only from background (sky) pixels, never the HUD */
        float2 sp = rd.z > 0.05 ? rt_project(rd) : float2(g.x / rsize.z, 0);
        sp = clamp(sp, float2(0, 0), rsize.xy - 1);
        bool found = false; rc = col;
        [loop] for (int i = 0; i < 12 && !found; i++) {
            float2 c = float2(sp.x + ((i & 1) ? 1 : -1) * (i >> 1) * 24.0 * rsize.x / 640.0, sp.y + (i >> 2) * 12.0 * rsize.y / 480.0);
            c = clamp(c, float2(0, 0), rsize.xy - 1);
            if (rt_issky(uint2(c))) { rc = rtframe[uint2(c)].rgb; found = true; }
        }
        if (!found) { if (any(spec > 0)) rtout[id] = float4(col + spec, 1.0); return; }
    }
    rtout[id] = float4(lerp(col, rc * tint, k) + spec, 1.0);
}
