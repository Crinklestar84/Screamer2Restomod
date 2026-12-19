/* OpenGL 3.3 backend for render.h.
 * The Glide combine units, chroma key, alpha test, fog table and z/w depth
 * are implemented in one fragment shader driven by uniforms. Triangles are
 * batched while the state is unchanged. Rendering happens in an offscreen
 * framebuffer at an integer multiple of the game resolution, then scaled to
 * the window with the 4:3 aspect preserved. */
#include "runtime.h"
#include "render.h"
#include "portmenu.h"
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>

int  host_video_open(int w, int h);
void host_video_size(int *w, int *h);
void *host_gl_proc(const char *name);
void host_present(void);

#ifdef _WIN32
#define GLAPI __stdcall
#else
#define GLAPI
#endif
typedef unsigned int GLenum, GLuint, GLbitfield; typedef int GLint, GLsizei; typedef float GLfloat; typedef unsigned char GLboolean;
typedef char GLchar; typedef ptrdiff_t GLsizeiptr, GLintptr; typedef double GLdouble;
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_DEPTH_BUFFER_BIT 0x0100
#define GL_TRIANGLES 0x0004
#define GL_LINES 0x0001
#define GL_TRIANGLE_STRIP 0x0005
#define GL_DEPTH_TEST 0x0B71
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_TEST 0x0C11
#define GL_TEXTURE_2D 0x0DE1
#define GL_RGBA 0x1908
#define GL_RGBA8 0x8058
#define GL_BGRA 0x80E1
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FLOAT 0x1406
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_REPEAT 0x2901
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_ARRAY_BUFFER 0x8892
#define GL_STREAM_DRAW 0x88E0
#ifndef GL_R8
#define GL_R8 0x8229
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_RENDERBUFFER 0x8D41
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_TEXTURE0 0x84C0
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_NEVER 0x0200
#define GL_ZERO 0
#define GL_ONE 1
#define GL_SRC_COLOR 0x0300
#define GL_ONE_MINUS_SRC_COLOR 0x0301
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DST_ALPHA 0x0304
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#define GL_DST_COLOR 0x0306
#define GL_ONE_MINUS_DST_COLOR 0x0307
#define GL_SRC_ALPHA_SATURATE 0x0308
#define GL_VERSION 0x1F02
#define GL_RENDERER 0x1F01

#define GLFN(ret, name, args) typedef ret (GLAPI *PFN_##name) args; static PFN_##name name;
GLFN(void, glViewport, (GLint, GLint, GLsizei, GLsizei))
GLFN(void, glClear, (GLbitfield))
GLFN(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))
GLFN(void, glClearDepth, (GLdouble))
GLFN(void, glEnable, (GLenum))
GLFN(void, glDisable, (GLenum))
GLFN(void, glBlendFunc, (GLenum, GLenum))
GLFN(void, glDepthFunc, (GLenum))
GLFN(void, glDepthMask, (GLboolean))
GLFN(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))
GLFN(void, glScissor, (GLint, GLint, GLsizei, GLsizei))
GLFN(void, glGenTextures, (GLsizei, GLuint *))
GLFN(void, glDeleteTextures, (GLsizei, const GLuint *))
GLFN(void, glBindTexture, (GLenum, GLuint))
GLFN(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))
GLFN(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))
GLFN(void, glTexParameteri, (GLenum, GLenum, GLint))
GLFN(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))
GLFN(void, glPixelStorei, (GLenum, GLint))
GLFN(void, glDrawArrays, (GLenum, GLint, GLsizei))
GLFN(const unsigned char *, glGetString, (GLenum))
GLFN(void, glActiveTexture, (GLenum))
GLFN(void, glGenBuffers, (GLsizei, GLuint *))
GLFN(void, glBindBuffer, (GLenum, GLuint))
GLFN(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))
GLFN(void, glGenVertexArrays, (GLsizei, GLuint *))
GLFN(void, glBindVertexArray, (GLuint))
GLFN(void, glEnableVertexAttribArray, (GLuint))
GLFN(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))
GLFN(GLuint, glCreateShader, (GLenum))
GLFN(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))
GLFN(void, glCompileShader, (GLuint))
GLFN(void, glGetShaderiv, (GLuint, GLenum, GLint *))
GLFN(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
GLFN(GLuint, glCreateProgram, (void))
GLFN(void, glAttachShader, (GLuint, GLuint))
GLFN(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))
GLFN(void, glLinkProgram, (GLuint))
GLFN(void, glGetProgramiv, (GLuint, GLenum, GLint *))
GLFN(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
GLFN(void, glUseProgram, (GLuint))
GLFN(GLint, glGetUniformLocation, (GLuint, const GLchar *))
GLFN(void, glUniform1i, (GLint, GLint))
GLFN(void, glUniform1f, (GLint, GLfloat))
GLFN(void, glUniform2f, (GLint, GLfloat, GLfloat))
GLFN(void, glUniform3f, (GLint, GLfloat, GLfloat, GLfloat))
GLFN(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))
GLFN(void, glUniform1fv, (GLint, GLsizei, const GLfloat *))
GLFN(void, glUniform1iv, (GLint, GLsizei, const GLint *))
GLFN(void, glGenFramebuffers, (GLsizei, GLuint *))
GLFN(void, glBindFramebuffer, (GLenum, GLuint))
GLFN(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))
GLFN(void, glGenRenderbuffers, (GLsizei, GLuint *))
GLFN(void, glBindRenderbuffer, (GLenum, GLuint))
GLFN(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))
GLFN(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))
GLFN(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum))
GLFN(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))

static int load_gl(void)
{
#define L(n) n = (PFN_##n)host_gl_proc(#n); if (!n) { LOG("gl: missing %s", #n); return -1; }
    L(glViewport) L(glClear) L(glClearColor) L(glClearDepth) L(glEnable) L(glDisable) L(glBlendFunc) L(glDepthFunc)
    L(glDepthMask) L(glColorMask) L(glScissor) L(glGenTextures) L(glDeleteTextures) L(glBindTexture) L(glTexImage2D)
    L(glTexSubImage2D) L(glTexParameteri) L(glReadPixels) L(glPixelStorei) L(glDrawArrays) L(glGetString)
    L(glActiveTexture) L(glGenBuffers) L(glBindBuffer) L(glBufferData) L(glGenVertexArrays) L(glBindVertexArray)
    L(glEnableVertexAttribArray) L(glVertexAttribPointer) L(glCreateShader) L(glShaderSource) L(glCompileShader)
    L(glGetShaderiv) L(glGetShaderInfoLog) L(glCreateProgram) L(glAttachShader) L(glBindAttribLocation) L(glLinkProgram)
    L(glGetProgramiv) L(glGetProgramInfoLog) L(glUseProgram) L(glGetUniformLocation) L(glUniform1i) L(glUniform1f)
    L(glUniform2f) L(glUniform3f) L(glUniform4f) L(glUniform1fv) L(glUniform1iv) L(glGenFramebuffers) L(glBindFramebuffer)
    L(glFramebufferTexture2D) L(glGenRenderbuffers) L(glBindRenderbuffer) L(glRenderbufferStorage)
    L(glFramebufferRenderbuffer) L(glBlitFramebuffer) L(glBlendFuncSeparate)
#undef L
    return 0;
}

/* ------------------------------------------------------------------ shaders */
static const char *vs_src =
"#version 330\n"
"in vec2 a_pos; in float a_ooz; in float a_oow; in vec4 a_col; in vec2 a_st;\n"
"uniform vec2 u_scale;\n"
"noperspective out vec4 v_col; noperspective out float v_ooz; noperspective out float v_oow; out vec2 v_uv;\n"
"void main() {\n"
"  float w = a_oow > 1e-7 ? 1.0 / a_oow : 1.0;\n"
"  vec2 ndc = vec2(a_pos.x * u_scale.x - 1.0, 1.0 - a_pos.y * u_scale.y);\n"
"  gl_Position = vec4(ndc * w, 0.0, w);\n"
"  v_col = a_col / 255.0; v_ooz = a_ooz; v_oow = a_oow; v_uv = a_st * w;\n"
"}\n";

static const char *fs_src =
"#version 330\n"
"noperspective in vec4 v_col; noperspective in float v_ooz; noperspective in float v_oow; in vec2 v_uv;\n"
"out vec4 o_col;\n"
"uniform sampler2D u_tex; uniform int u_tex_on;\n"
"uniform int u_cc[5]; uniform int u_ac[5]; uniform int u_tc[6];\n"
"uniform vec4 u_const; uniform int u_chroma_on; uniform vec3 u_chroma;\n"
"uniform int u_atest; uniform float u_aref;\n"
"uniform int u_fog; uniform vec3 u_fogcol; uniform float u_fogtab[64]; uniform float u_fogscale;\n"
"uniform int u_depth_mode; uniform float u_bias;\n"
"uniform int u_lfb;\n"
"uniform int u_nearest; uniform float u_cktol; uniform int u_halftex;\n"
"bool is_key(vec3 c) { return all(lessThan(abs(c - u_chroma), vec3(u_cktol))); }\n"
"/* chroma-keyed fetch: bilinear over the non-key texels only, so neither the\n"
"   key colour nor a fringe of it leaks into the image */\n"
"vec4 tex_ck(vec2 uv) {\n"
"  vec2 ts = vec2(textureSize(u_tex, 0));\n"
"  if (u_nearest != 0) { vec4 t = texture(u_tex, uv); if (is_key(t.rgb)) discard; return t; }\n"
"  vec2 p = uv * ts - 0.5; vec2 f = fract(p); vec2 b = floor(p);\n"
"  vec4 acc = vec4(0.0); float ws = 0.0;\n"
"  for (int k = 0; k < 4; k++) { vec2 o = vec2(float(k & 1), float(k >> 1));\n"
"    vec4 t = textureLod(u_tex, (b + o + 0.5) / ts, 0.0);\n"
"    float wgt = (o.x > 0.5 ? f.x : 1.0 - f.x) * (o.y > 0.5 ? f.y : 1.0 - f.y);\n"
"    if (!is_key(t.rgb)) { acc += t * wgt; ws += wgt; } }\n"
"  if (ws < 0.5) discard;\n"
"  return acc / ws;\n"
"}\n"
"float fac(int f, float local, float other_a, float local_a, float tex_a) {\n"
"  if (f == 0) return 0.0; if (f == 1) return local; if (f == 2) return other_a; if (f == 3) return local_a;\n"
"  if (f == 4) return tex_a; if (f == 9) return 1.0 - local; if (f == 10) return 1.0 - other_a;\n"
"  if (f == 11) return 1.0 - local_a; if (f == 12) return 1.0 - tex_a; return 1.0;\n"
"}\n"
"float comb(int fn, int f, float local, float other, float local_a, float other_a, float tex_a, int inv) {\n"
"  float k = fac(f, local, other_a, local_a, tex_a); float r;\n"
"  if (fn == 0) r = 0.0; else if (fn == 1) r = local; else if (fn == 2) r = local_a;\n"
"  else if (fn == 3) r = k * other; else if (fn == 4) r = k * other + local; else if (fn == 5) r = k * other + local_a;\n"
"  else if (fn == 6) r = k * (other - local); else if (fn == 7) r = k * (other - local) + local;\n"
"  else if (fn == 8) r = k * (other - local) + local_a; else if (fn == 9) r = local - k * local;\n"
"  else if (fn == 16) r = local_a - k * local; else r = local;\n"
"  r = clamp(r, 0.0, 1.0); return inv != 0 ? 1.0 - r : r;\n"
"}\n"
"float fog_w(int i) { return exp2(3.0 + float(i >> 2)) / float(8 - (i & 3)); }\n"
"float fog_lookup(float w) {\n  w *= u_fogscale;\n"
"  if (w <= 1.0) return u_fogtab[0];\n"
"  for (int i = 1; i < 64; i++) { float wi = fog_w(i); if (w < wi) { float w0 = fog_w(i - 1);\n"
"    return mix(u_fogtab[i - 1], u_fogtab[i], (w - w0) / (wi - w0)); } }\n"
"  return u_fogtab[63];\n"
"}\n"
"void main() {\n"
"  if (u_lfb != 0) { vec4 t = texture(u_tex, v_uv); if (t.a < 0.5) discard; o_col = vec4(t.rgb, 1.0); gl_FragDepth = gl_FragCoord.z; return; }\n"
"  vec4 tx = vec4(0.0);\n"
"  if (u_tex_on != 0) {\n"
"    bool ck = u_chroma_on != 0 && u_cc[3] == 1;\n"
"    vec2 tuv = v_uv + (u_halftex != 0 && u_nearest == 0 ? 0.5 / vec2(textureSize(u_tex, 0)) : vec2(0.0));\n"
"    vec4 t = ck ? tex_ck(tuv) : texture(u_tex, tuv);\n"
"    tx.r = comb(u_tc[0], u_tc[1], t.r, 0.0, t.a, 0.0, t.a, u_tc[4]);\n"
"    tx.g = comb(u_tc[0], u_tc[1], t.g, 0.0, t.a, 0.0, t.a, u_tc[4]);\n"
"    tx.b = comb(u_tc[0], u_tc[1], t.b, 0.0, t.a, 0.0, t.a, u_tc[4]);\n"
"    tx.a = comb(u_tc[2], u_tc[3], t.a, 0.0, t.a, 0.0, t.a, u_tc[5]);\n"
"  }\n"
"  vec4 it = clamp(v_col, 0.0, 1.0);\n"
"  vec3 loc = u_cc[2] == 1 ? u_const.rgb : it.rgb;\n"
"  vec3 oth = u_cc[3] == 1 ? tx.rgb : (u_cc[3] == 2 ? u_const.rgb : it.rgb);\n"
"  float la = u_ac[2] == 1 ? u_const.a : it.a;\n"
"  float oa = u_ac[3] == 1 ? tx.a : (u_ac[3] == 2 ? u_const.a : it.a);\n"
"  if (u_chroma_on != 0 && !(u_tex_on != 0 && u_cc[3] == 1) && is_key(oth)) discard;\n"
"  vec3 c;\n"
"  c.r = comb(u_cc[0], u_cc[1], loc.r, oth.r, la, oa, tx.a, u_cc[4]);\n"
"  c.g = comb(u_cc[0], u_cc[1], loc.g, oth.g, la, oa, tx.a, u_cc[4]);\n"
"  c.b = comb(u_cc[0], u_cc[1], loc.b, oth.b, la, oa, tx.a, u_cc[4]);\n"
"  float a = comb(u_ac[0], u_ac[1], la, oa, la, oa, tx.a, u_ac[4]);\n"
"  if (u_atest != 7) { float A = floor(a * 255.0 + 0.5), R = u_aref; bool pass =\n"
"     u_atest == 1 ? A < R : u_atest == 2 ? A == R : u_atest == 3 ? A <= R : u_atest == 4 ? A > R :\n"
"     u_atest == 5 ? A != R : u_atest == 6 ? A >= R : false; if (!pass) discard; }\n"
"  float w = v_oow > 1e-7 ? 1.0 / v_oow : 1e7;\n"
"  if (u_fog != 0) { float f = (u_fog & 3) == 1 ? it.a : fog_lookup(w) / 255.0; c = mix(c, u_fogcol, f); }\n"
"  o_col = vec4(c, a);\n"
"  if (u_depth_mode == 2 || u_depth_mode == 4) gl_FragDepth = clamp(log2(max(w, 1.0)) / 19.0, 0.0, 1.0);\n"
"  else gl_FragDepth = clamp(1.0 - (v_ooz + u_bias) / 65536.0, 0.0, 1.0);\n"
"}\n";

static GLuint prog, vbo, vao, fbo[2], color_tex[2], depth_rb, lfb_tex;
static int W = 640, H = 480, S = 2, cur;      /* game size, internal scale, back buffer index */
static GLint u_scale, u_tex_on, u_cc, u_ac, u_tc, u_const, u_chroma_on, u_chroma, u_atest, u_aref, u_fog, u_fogcol, u_fogtab, u_depth_mode, u_bias, u_lfb, u_texs, u_nearest, u_cktol, u_halftex;
static float fogtab[64]; static GLint u_fogscale;
int fog_follow_on = 1;

#define MAXTEX 4096
static GLuint gltex[MAXTEX];

static RVertex batch[16384]; static int nbatch; static GLenum batch_prim; static RState batch_st; static int batch_valid;

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type); glShaderSource(s, 1, &src, NULL); glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, NULL, log); LOG("gl: shader error: %s", log); }
    return s;
}

static int gl_init(int w, int h)
{
    W = w; H = h;
    if (host_video_open(w, h)) return -1;
    if (load_gl()) { LOG("gl: OpenGL 3.3 functions missing"); return -1; }
    LOG("gl: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    const char *sc = getenv("S2SCALE"); S = sc ? atoi(sc) : port_cfg.scale; if (S < 1) S = 1; if (S > 8) S = 8;
    prog = glCreateProgram();
    glAttachShader(prog, compile(GL_VERTEX_SHADER, vs_src)); glAttachShader(prog, compile(GL_FRAGMENT_SHADER, fs_src));
    glBindAttribLocation(prog, 0, "a_pos"); glBindAttribLocation(prog, 1, "a_ooz"); glBindAttribLocation(prog, 2, "a_oow");
    glBindAttribLocation(prog, 3, "a_col"); glBindAttribLocation(prog, 4, "a_st");
    glLinkProgram(prog);
    GLint ok; glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { char log[2048]; glGetProgramInfoLog(prog, sizeof log, NULL, log); LOG("gl: link error: %s", log); return -1; }
    glUseProgram(prog);
#define U(v, n) v = glGetUniformLocation(prog, n)
    U(u_scale, "u_scale"); U(u_tex_on, "u_tex_on"); U(u_cc, "u_cc"); U(u_ac, "u_ac"); U(u_tc, "u_tc"); U(u_const, "u_const");
    U(u_chroma_on, "u_chroma_on"); U(u_chroma, "u_chroma"); U(u_atest, "u_atest"); U(u_aref, "u_aref"); U(u_fog, "u_fog");
    U(u_fogcol, "u_fogcol"); U(u_fogtab, "u_fogtab"); U(u_depth_mode, "u_depth_mode"); U(u_bias, "u_bias"); U(u_lfb, "u_lfb"); U(u_texs, "u_tex"); U(u_nearest, "u_nearest"); U(u_cktol, "u_cktol"); U(u_halftex, "u_halftex");
    u_fogscale = glGetUniformLocation(prog, "u_fogscale"); glUniform1f(u_fogscale, 1.0f);
    if (getenv("S2HALFTEX")) port_cfg.halftex = 1;
    glUseProgram(prog); glUniform1f(u_cktol, 4.5f / 255.f); glUniform1i(u_halftex, port_cfg.halftex);
#undef U
    glUniform1i(u_texs, 0);
    glUniform2f(u_scale, 2.0f / W, 2.0f / H);
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, 0, sizeof(RVertex), (void *)offsetof(RVertex, x));
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 1, GL_FLOAT, 0, sizeof(RVertex), (void *)offsetof(RVertex, ooz));
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 1, GL_FLOAT, 0, sizeof(RVertex), (void *)offsetof(RVertex, oow));
    glEnableVertexAttribArray(3); glVertexAttribPointer(3, 4, GL_FLOAT, 0, sizeof(RVertex), (void *)offsetof(RVertex, r));
    glEnableVertexAttribArray(4); glVertexAttribPointer(4, 2, GL_FLOAT, 0, sizeof(RVertex), (void *)offsetof(RVertex, sow));
    /* offscreen targets */
    glGenRenderbuffers(1, &depth_rb); glBindRenderbuffer(GL_RENDERBUFFER, depth_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W * S, H * S);
    glGenTextures(2, color_tex); glGenFramebuffers(2, fbo);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, color_tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W * S, H * S, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex[i], 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth_rb);
        glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    glGenTextures(1, &lfb_tex); glBindTexture(GL_TEXTURE_2D, lfb_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    cur = 1;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo[cur]);
    glViewport(0, 0, W * S, H * S);
    glPixelStorei(GL_PACK_ALIGNMENT, 1); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    LOG("gl: internal resolution %dx%d", W * S, H * S);
    return 0;
}
static void gl_shutdown(void) {}
static int gl_width(void) { return W; }
static int gl_height(void) { return H; }

static GLenum blend_gl(int f, int is_src)
{
    switch (f) {
    case 0: return GL_ZERO; case 1: return GL_SRC_ALPHA; case 2: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 3: return GL_DST_ALPHA; case 4: return GL_ONE; case 5: return GL_ONE_MINUS_SRC_ALPHA;
    case 6: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR; case 7: return GL_ONE_MINUS_DST_ALPHA;
    case 15: return GL_SRC_ALPHA_SATURATE; default: return GL_ONE;
    }
}
static GLenum depth_gl(int f, int invert)
{
    static const GLenum tab[8] = { 0x0200, 0x0201, 0x0202, 0x0203, 0x0204, 0x0205, 0x0206, 0x0207 }; /* NEVER LESS EQUAL LEQUAL GREATER NOTEQUAL GEQUAL ALWAYS */
    static const int inv[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
    return tab[invert ? inv[f & 7] : (f & 7)];
}

static void apply_state(const RState *st)
{
    int ccv[5] = { st->cc_func, st->cc_fac, st->cc_loc, st->cc_oth, st->cc_inv };
    int acv[5] = { st->ac_func, st->ac_fac, st->ac_loc, st->ac_oth, st->ac_inv };
    int tcv[6] = { st->tc_rgb_func, st->tc_rgb_fac, st->tc_a_func, st->tc_a_fac, st->tc_rgb_inv, st->tc_a_inv };
    glUniform1iv(u_cc, 5, ccv); glUniform1iv(u_ac, 5, acv); glUniform1iv(u_tc, 6, tcv);
    uint32_t k = st->constant_rgba;
    glUniform4f(u_const, (k >> 16 & 255) / 255.f, (k >> 8 & 255) / 255.f, (k & 255) / 255.f, (k >> 24) / 255.f);
    glUniform1i(u_chroma_on, st->chroma_on);
    glUniform3f(u_chroma, (st->chroma_rgb >> 16 & 255) / 255.f, (st->chroma_rgb >> 8 & 255) / 255.f, (st->chroma_rgb & 255) / 255.f);
    glUniform1i(u_atest, st->alpha_test_func); glUniform1f(u_aref, st->alpha_ref);
    glUniform1i(u_fog, st->fog_mode);
    glUniform3f(u_fogcol, (st->fog_rgb >> 16 & 255) / 255.f, (st->fog_rgb >> 8 & 255) / 255.f, (st->fog_rgb & 255) / 255.f);
    glUniform1i(u_depth_mode, st->depth_mode); glUniform1f(u_bias, st->depth_bias);
    glUniform1i(u_lfb, 0);
    int tex_ok = st->tex >= 0 && st->tex < MAXTEX && gltex[st->tex];
    glUniform1i(u_tex_on, tex_ok);
    if (tex_ok) {
        glBindTexture(GL_TEXTURE_2D, gltex[st->tex]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, st->clamp_s ? GL_CLAMP_TO_EDGE : GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, st->clamp_t ? GL_CLAMP_TO_EDGE : GL_REPEAT);
        int fmag = port_cfg.filter == 1 ? 1 : port_cfg.filter == 2 ? 0 : st->filter_mag == 1;
        int fmin = port_cfg.filter == 1 ? 1 : port_cfg.filter == 2 ? 0 : st->filter_min == 1;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, fmag ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, fmin ? GL_LINEAR : GL_NEAREST);
        glUniform1i(u_nearest, !fmag);
        /* 16-bit textures were quantised by the game's converter; its key colour
         * is the 24-bit original, so allow a few 565 steps of slack */
        glUniform1f(u_cktol, (st->tex_fmt >= 10 && st->tex_fmt <= 12 ? 12.5f : 4.5f) / 255.f);
    }
    if (st->blend_src == 4 && st->blend_dst == 0) glDisable(GL_BLEND);
    else { glEnable(GL_BLEND); glBlendFuncSeparate(blend_gl(st->blend_src, 1), blend_gl(st->blend_dst, 0), GL_ONE, GL_ZERO); }
    if (st->depth_mode) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(depth_gl(st->depth_func, !(st->depth_mode == 2 || st->depth_mode == 4)));
        glDepthMask(st->depth_mask ? 1 : 0);
    } else { glDisable(GL_DEPTH_TEST); glDepthMask(0); }
    glColorMask(st->color_mask, st->color_mask, st->color_mask, st->alpha_mask);
    glEnable(GL_SCISSOR_TEST);
    int y0 = H - st->clip_y1; if (y0 < 0) y0 = 0;
    glScissor(st->clip_x0 * S, y0 * S, (st->clip_x1 - st->clip_x0) * S, (st->clip_y1 - st->clip_y0) * S);
}

static void flush(void)
{
    if (!nbatch) return;
    apply_state(&batch_st);
    glBufferData(GL_ARRAY_BUFFER, nbatch * sizeof(RVertex), batch, GL_STREAM_DRAW);
    glDrawArrays(batch_prim, 0, nbatch);
    perf.draws++;
    nbatch = 0;
}
static void add(GLenum prim, const RState *st, const RVertex *v, int n)
{
    if (!batch_valid || prim != batch_prim || memcmp(st, &batch_st, sizeof *st) || nbatch + n > 16384) {
        flush(); batch_st = *st; batch_prim = prim; batch_valid = 1;
    }
    memcpy(batch + nbatch, v, n * sizeof *v); nbatch += n;
}
/* The original meshes have T-junctions and the game's own vertex snapping
 * leaves hairline cracks between neighbouring polygons; at 3x resolution
 * they show as lines and specks of background. Opaque triangles are grown
 * by a fraction of an original pixel around their centroid, which closes
 * the cracks without visibly changing the geometry. Blended triangles are
 * left alone (a grown overlap would blend twice). */
static float crack_px = -1;
volatile int gl_toggle_req;
static void gl_triangles(const RState *st, const RVertex *v, int n)
{
    if (crack_px < 0) { const char *e = getenv("S2CRACK"); crack_px = e ? (float)atof(e) : port_growth(); }
    int opaque = st->blend_src == 4 && st->blend_dst == 0;
    if (!opaque || crack_px <= 0) { add(GL_TRIANGLES, st, v, n); return; }
    RVertex t[3];
    for (int i = 0; i + 2 < n; i += 3) {
        /* push every edge outwards by crack_px along its normal (mitred
         * corners, miter capped), so thin far-away polygons grow across
         * their thin direction too */
        float x[3], y[3], nx[3], ny[3];
        for (int k = 0; k < 3; k++) { t[k] = v[i + k]; x[k] = v[i + k].x; y[k] = v[i + k].y; }
        float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        if (area == 0) { add(GL_TRIANGLES, st, t, 3); continue; }
        float sg = area > 0 ? 1.f : -1.f;
        int ok = 1;
        for (int k = 0; k < 3; k++) {
            int k1 = (k + 1) % 3; float ex = x[k1] - x[k], ey = y[k1] - y[k], l = (float)sqrt(ex * ex + ey * ey);
            if (l < 1e-5f) { ok = 0; break; }
            nx[k] = sg * ey / l; ny[k] = -sg * ex / l;          /* outward normal of edge k -> k+1 */
        }
        if (ok) for (int k = 0; k < 3; k++) {
            int kp = (k + 2) % 3;                                 /* edges meeting at vertex k: kp and k */
            float mx = nx[kp] + nx[k], my = ny[kp] + ny[k], dot = 1.f + nx[kp] * nx[k] + ny[kp] * ny[k];
            if (dot < 0.25f) dot = 0.25f;                         /* cap the miter at 4x */
            t[k].x = x[k] + crack_px * mx / dot; t[k].y = y[k] + crack_px * my / dot;
        }
        add(GL_TRIANGLES, st, t, 3);
    }
}
static void gl_lines(const RState *st, const RVertex *v, int n) { add(GL_LINES, st, v, n); }

static void gl_clear(uint32_t argb, uint16_t d, uint8_t cmask, uint8_t dmask, const RState *st)
{
    flush();
    glEnable(GL_SCISSOR_TEST);
    int y0 = H - st->clip_y1; if (y0 < 0) y0 = 0;
    glScissor(st->clip_x0 * S, y0 * S, (st->clip_x1 - st->clip_x0) * S, (st->clip_y1 - st->clip_y0) * S);
    glColorMask(cmask, cmask, cmask, cmask); glDepthMask(dmask ? 1 : 0);
    glClearColor((argb >> 16 & 255) / 255.f, (argb >> 8 & 255) / 255.f, (argb & 255) / 255.f, (argb >> 24) / 255.f);
    double dv = (st->depth_mode == 2 || st->depth_mode == 4) ? (d == 0xffff ? 1.0 : d / 65535.0) : 1.0 - d / 65536.0;
    glClearDepth(dv);
    glClear((cmask ? GL_COLOR_BUFFER_BIT : 0) | (dmask ? GL_DEPTH_BUFFER_BIT : 0));
    batch_valid = 0;
}

static int gl_tex_create(int w, int h, const uint32_t *argb)
{
    for (int i = 0; i < MAXTEX; i++) if (!gltex[i]) {
        glGenTextures(1, &gltex[i]); glBindTexture(GL_TEXTURE_2D, gltex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE, argb);
        return i;
    }
    return -1;
}
static void gl_tex_destroy(int h)
{
    if (h < 0 || h >= MAXTEX || !gltex[h]) return;
    flush();
    glDeleteTextures(1, &gltex[h]); gltex[h] = 0;
}
static void gl_fog_table(const uint8_t t[64])
{
    flush();
    for (int i = 0; i < 64; i++) fogtab[i] = t[i];
    glUniform1fv(u_fogtab, 64, fogtab);
}

static uint32_t *readbuf;
static GLuint small_fbo, small_tex;
static void gl_lfb_read(int buffer, uint16_t *dst, int stride)
{
    flush();
    if (!readbuf) readbuf = malloc((size_t)W * H * 4);
    if (!small_fbo) {
        glGenTextures(1, &small_tex); glBindTexture(GL_TEXTURE_2D, small_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &small_fbo); glBindFramebuffer(GL_FRAMEBUFFER, small_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, small_tex, 0);
    }
    /* downscale on the GPU (nearest = one sample per game pixel), then read 640x480 */
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[buffer == 0 ? cur ^ 1 : cur]);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, small_fbo);
    glBlitFramebuffer(0, 0, W * S, H * S, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, small_fbo);
    glReadPixels(0, 0, W, H, GL_BGRA, GL_UNSIGNED_BYTE, readbuf);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo[cur]);
    for (int y = 0; y < H; y++) {
        const uint32_t *row = readbuf + (size_t)(H - 1 - y) * W;
        for (int x = 0; x < W; x++) {
            uint32_t c = row[x];
            dst[y * stride + x] = (uint16_t)(((c >> 19) & 31) << 11 | ((c >> 10) & 63) << 5 | ((c >> 3) & 31));
        }
    }
    batch_valid = 0;
}
static void gl_lfb_write(int buffer, int x0, int y0, int w, int h, const uint32_t *argb, int stride, const RState *st)
{
    flush();
    (void)st;
    if (x0 < 0) { w += x0; argb -= x0; x0 = 0; }
    if (y0 < 0) { h += y0; argb -= (size_t)y0 * stride; y0 = 0; }
    if (x0 + w > W) w = W - x0;
    if (y0 + h > H) h = H - y0;
    if (w <= 0 || h <= 0) return;
    if (buffer == 0) glBindFramebuffer(GL_FRAMEBUFFER, fbo[cur ^ 1]);
    glBindTexture(GL_TEXTURE_2D, lfb_tex);
    /* upload just the touched rectangle (rows are packed in a scratch buffer) */
    static uint32_t *pack; if (!pack) pack = malloc((size_t)W * H * 4);
    for (int y = 0; y < h; y++) memcpy(pack + (size_t)y * w, argb + (size_t)y * stride, (size_t)w * 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, pack);
    RVertex q[6]; memset(q, 0, sizeof q);
    float X0 = (float)x0, Y0 = (float)y0, X1 = (float)(x0 + w), Y1 = (float)(y0 + h);
    float px[6] = { X0, X1, X0, X1, X1, X0 }, py[6] = { Y0, Y0, Y1, Y0, Y1, Y1 };
    for (int i = 0; i < 6; i++) { q[i].x = px[i]; q[i].y = py[i]; q[i].oow = 1; q[i].sow = px[i] / W; q[i].tow = py[i] / H; }
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDepthMask(0); glColorMask(1, 1, 1, 1);
    glDisable(GL_SCISSOR_TEST);
    glUniform1i(u_lfb, 1);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glUniform1i(u_lfb, 0);
    if (buffer == 0) glBindFramebuffer(GL_FRAMEBUFFER, fbo[cur]);
    batch_valid = 0;
}

/* ---- port options overlay (portmenu.c), drawn on the window after the blit */
#include "font_atlas.h"
static GLuint ov_prog, ov_vao, ov_vbo, ov_tex; static GLint ov_u_size; static float game_fps;
static const char *ov_vs = "#version 330\nin vec2 p; in vec2 t; in vec4 c; uniform vec2 sz; out vec2 vt; out vec4 vc;\n"
    "void main(){ gl_Position = vec4(p.x / sz.x * 2.0 - 1.0, 1.0 - p.y / sz.y * 2.0, 0.0, 1.0); vt = t; vc = c; }\n";
static const char *ov_fs = "#version 330\nin vec2 vt; in vec4 vc; uniform sampler2D f; out vec4 o;\n"
    "void main(){ float a = vt.x < 0.0 ? 1.0 : texture(f, vt).r; o = vec4(vc.rgb, vc.a * a); }\n";
static void draw_overlay(int ww, int wh)
{
    if (!ov_prog) {
        ov_prog = glCreateProgram();
        glAttachShader(ov_prog, compile(GL_VERTEX_SHADER, ov_vs)); glAttachShader(ov_prog, compile(GL_FRAGMENT_SHADER, ov_fs));
        glBindAttribLocation(ov_prog, 0, "p"); glBindAttribLocation(ov_prog, 1, "t"); glBindAttribLocation(ov_prog, 2, "c");
        glLinkProgram(ov_prog); ov_u_size = glGetUniformLocation(ov_prog, "sz");
        glUseProgram(ov_prog); glUniform1i(glGetUniformLocation(ov_prog, "f"), 0);
        glGenVertexArrays(1, &ov_vao); glBindVertexArray(ov_vao);
        glGenBuffers(1, &ov_vbo); glBindBuffer(GL_ARRAY_BUFFER, ov_vbo);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, 0, 32, (void *)0);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, 0, 32, (void *)8);
        glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, 0, 32, (void *)16);
        glGenTextures(1, &ov_tex); glBindTexture(GL_TEXTURE_2D, ov_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, FONT_W, FONT_H, 0, GL_RED, GL_UNSIGNED_BYTE, font_atlas);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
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
    glDisable(GL_DEPTH_TEST); glColorMask(1, 1, 1, 1);
    glEnable(GL_BLEND); glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    glUseProgram(ov_prog); glUniform2f(ov_u_size, (float)ww, (float)wh);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, ov_tex);
    glBindVertexArray(ov_vao); glBindBuffer(GL_ARRAY_BUFFER, ov_vbo);
    glBufferData(GL_ARRAY_BUFFER, k * 4, vb, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, k / 8);
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo); glUseProgram(prog);
    batch_valid = 0;
}
static void present_front(void)
{
    int ww, wh; host_video_size(&ww, &wh);
    if (ww <= 0 || wh <= 0) return;
    int vw = ww, vh = ww * 3 / 4;
    if (vh > wh) { vh = wh; vw = wh * 4 / 3; }
    int ox = (ww - vw) / 2, oy = (wh - vh) / 2;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[cur ^ 1]);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, ww, wh);
    glClearColor(0, 0, 0, 1); glColorMask(1, 1, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
    glBlitFramebuffer(0, 0, W * S, H * S, ox, oy, ox + vw, oy + vh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    { int port_toast_active(void); if (portmenu_open || port_toast_active()) draw_overlay(ww, wh); }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    host_present();
    glBindFramebuffer(GL_FRAMEBUFFER, fbo[cur]);
    glViewport(0, 0, W * S, H * S);
}

extern volatile int shot_request;
extern char shot_dir[];
static void save_shot(void)
{
    static int n; char p[600];
    int w = W * S, h = H * S;
    uint8_t *px = malloc((size_t)w * h * 4);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[cur]);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, px);
    for (;;) {      /* never overwrite an earlier screenshot */
        snprintf(p, sizeof p, "%s\\shot_%03d.bmp", shot_dir, n++);
        FILE *e = fopen(p, "rb"); if (!e) break; fclose(e);
    }
    FILE *f = fopen(p, "wb");
    if (f) {
        uint32_t sz = 54 + (uint32_t)w * h * 3;
        uint8_t hd[54] = { 'B', 'M' }; memcpy(hd + 2, &sz, 4); hd[10] = 54; hd[14] = 40;
        memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 24;
        fwrite(hd, 1, 54, f);
        for (int i = 0; i < w * h; i++) fwrite(px + i * 4, 1, 3, f);
        fclose(f);
        LOG("gl: screenshot %s", p);
    }
    free(px);
}
static void apply_port_cfg(void)
{
    extern int subpix_on, simstate_off; extern volatile int fps_request;
    static int halftex_now = -1, fps_now = -1; static float view_now = -1, fog_now = -1;
    { extern void set_view_distance(float); extern int fog_follow_on; fog_follow_on = port_cfg.fogfollow;
      float k = port_view_scale(), f = port_cfg.fogfollow ? 1.0f / k : 1.0f;
      if (k != view_now) { view_now = k; set_view_distance(k); }
      if (f != fog_now) { fog_now = f; flush(); glUseProgram(prog); glUniform1f(u_fogscale, f); } }
    if (gl_toggle_req) {
        if (gl_toggle_req == 1) { port_cfg.growth = port_cfg.growth == 0 ? 2 : port_cfg.growth < 4 ? 4 : 0; LOG("F9: polygon growth %.2f px", port_growth()); }
        else if (gl_toggle_req == 3) { port_cfg.subpix ^= 1; LOG("F11: sub-pixel vertices %d", port_cfg.subpix); }
        else { port_cfg.halftex ^= 1; LOG("F10: half-texel offset %d", port_cfg.halftex); }
        gl_toggle_req = 0;
    }
    if (!getenv("S2CRACK")) crack_px = port_growth();
    subpix_on = port_cfg.subpix; simstate_off = !port_cfg.interp;
    if (port_cfg.halftex != halftex_now) { halftex_now = port_cfg.halftex; flush(); glUseProgram(prog); glUniform1i(u_halftex, halftex_now); }
    if (port_cfg.fps != fps_now) { if (fps_now >= 0) fps_request = port_cfg.fps; fps_now = port_cfg.fps; }
    batch_valid = 0;
}
static void gl_swap(int interval)
{
    (void)interval;
    { static int n; if (n++ < 5 || n % 600 == 0) LOG("gl: swap %d", n); }
    flush();
    { static uint64_t t0; static int frames; uint64_t t = host_time_us(); frames++; if (!t0) t0 = t;
      if (t - t0 >= 500000) { game_fps = frames * 1e6f / (float)(t - t0); frames = 0; t0 = t; } }
    portmenu_frame();
    apply_port_cfg();
    if (getenv("S2HALFALT")) { static int h; h ^= 1; flush(); glUseProgram(prog); glUniform1i(u_halftex, h); }
    if (getenv("S2CRACKALT")) { static float keep = -1; if (keep < 0) keep = crack_px; crack_px = crack_px > 0 ? 0 : keep; }
    if (shot_request) { shot_request = 0; save_shot(); }
    cur ^= 1;                       /* old back becomes front */
    present_front();
    /* the options menu freezes the game: keep showing the last frame */
    while (portmenu_open) {
        host_sleep_ms(15);
        portmenu_frame(); apply_port_cfg();
        present_front();
    }
    batch_valid = 0;
}

const RBackend render_gl = {
    "opengl", gl_init, gl_shutdown, gl_clear, gl_triangles, gl_lines, gl_tex_create, gl_tex_destroy, gl_fog_table,
    gl_lfb_read, gl_lfb_write, gl_swap, gl_width, gl_height
};
