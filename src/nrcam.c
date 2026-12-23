/* NR2, new renderer: the game camera (2026-12-05).
 *
 * Guest camera, found in 83d68 (called once per view by 34954) and 84734:
 *   [0x8383c] -> camera object (same layout as a world object / SR transforms.md):
 *     +00 / +04 / +08 angles (11 bits, sine table c6300), +0C / +10 / +14 position x, y, z,
 *     +18 rotation (9 int32, 7ade0, 1.0 = [0x83e80] inverse), +48 its transpose (camera
 *     inverse rotation), +3C copy of the position, +6C -(+48) * position (7ad90).
 *   83d68 then publishes for the per-object code: [0x83e84 / 88 / 8C] = camera position (int32),
 *   0x83e50 = float 3x3 = (+48) * [0x83e80]; the game works relative to the camera.
 * Game camera space -> screen (glide.c subpix_ingest, step 8 measurement): d = z - 128 (< 0 in
 *   front), sx = 319 + 256 x / d, sy = (centre + 256 y / d) * 1.2 (window, 480 lines);
 *   mode-1 vertices use 128 instead of 256 for y.
 *
 * Probe (remote command "nr2" in <exe>.cmd, any renderer): at the next frame end it reads the
 * camera, the subpix log (every vertex the game projected this frame, with its camera-space
 * x, y, z), decodes the world (world_dump), then transforms the world vertices with 16
 * candidate conventions (matrix rows / columns, axis signs) and counts how many logged camera
 * space vertices each one reproduces. Writes nr2_NN.txt in the game folder (camera, scores,
 * logged vertices for an offline fit) and a log line.
 *
 * RESULT (2026-12-05, 4 probes: demo, race start, driving): convention 1 only (matrix by
 * columns, no sign change), mean error 2.5 units; world -> pixel matches the game's packed
 * screen positions within 1.5 px (= its truncation to whole pixels). So:
 *   c_i = sum_j F[3j+i] (p_j - pos_j)   (F = 0x83e50, pos = 0x83e84; world y up)
 *   w = 128 - c_z (> 0 in front), sx = 319 - 256 c_x / w, sy = 1.2 (260 - 256 c_y / w),
 *   oow = 1 / w (the Glide oow measured in step 8). nr_view() returns this as one matrix.
 * Unmatched logged vertices are cars (near) and the rest of the game's own scene; on-screen
 * world vertices missing from the log are beyond its visibility lists / far plane / LOD. */
#include "runtime.h"
#include "render.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#define _mkdir(d) mkdir(d, 0755)
#endif

uint32_t va_to_lin_pub(uint32_t va);
void world_dump(void);
long world_tri_count(void);
const float *world_tri_vertex(long i, int k);
extern char shot_dir[];
void world_tex_bmp(int, const char *, uint32_t *);
extern uint32_t subpix_ok;

volatile int nr2_request;

static int okl(uint32_t lin, uint32_t len)
{
    uint32_t e = lin + len;
    if (e < lin) return 0;
    if (lin >= 0x10000 && e <= 0x110000) return 1;
    if (lin >= rt.img.lo && e <= rt.img.hi) return 1;
    if (lin >= rt_heap_base && e <= rt_heap_base + HEAP_SIZE) return 1;
    if (lin >= SUBPIX_BUF && e <= SUBPIX_BUF + SUBPIX_SIZE) return 1;
    return 0;
}
static int32_t g32(uint32_t lin) { int32_t v = 0; if (okl(lin, 4)) memcpy(&v, LIN(lin), 4); return v; }
static float gf(uint32_t lin) { float v = 0; if (okl(lin, 4)) memcpy(&v, LIN(lin), 4); return v; }

typedef struct {
    uint32_t obj;          /* camera object (guest linear) */
    int32_t ang[3], pos[3], rot[9], inv[9], t6c[3];
    float fm[9], scale;    /* 0x83e50, [0x83e80] */
    int32_t fpos[3];       /* 0x83e84 */
} NrCam;

static int nr_cam_read(NrCam *c)
{
    memset(c, 0, sizeof *c);
    c->obj = (uint32_t)g32(va_to_lin_pub(0x8383c));
    if (!okl(c->obj, 0x78)) return 0;
    for (int i = 0; i < 3; i++) { c->ang[i] = g32(c->obj + 4 * i); c->pos[i] = g32(c->obj + 0xc + 4 * i); c->t6c[i] = g32(c->obj + 0x6c + 4 * i); }
    for (int i = 0; i < 9; i++) { c->rot[i] = g32(c->obj + 0x18 + 4 * i); c->inv[i] = g32(c->obj + 0x48 + 4 * i); c->fm[i] = gf(va_to_lin_pub(0x83e50) + 4 * i); }
    c->scale = gf(va_to_lin_pub(0x83e80));
    for (int i = 0; i < 3; i++) c->fpos[i] = g32(va_to_lin_pub(0x83e84) + 4 * i);
    return 1;
}

/* candidate k: bit 0 = matrix applied by columns (o_i = sum_j m[3j+i] d_j) instead of rows,
 * bits 1..3 = negate camera x / y / z */
static void cam_space(const NrCam *c, int k, const float p[3], double o[3])
{
    double d[3] = { p[0] - c->fpos[0], p[1] - c->fpos[1], p[2] - c->fpos[2] };
    for (int i = 0; i < 3; i++) {
        double s = 0;
        for (int j = 0; j < 3; j++) s += (k & 1 ? c->fm[3 * j + i] : c->fm[3 * i + j]) * d[j];
        o[i] = (k >> (1 + i) & 1) ? -s : s;
    }
}

/* logged vertices: camera x, y, z, mode, packed screen x, y */
typedef struct { int32_t x, y, z, mode, kx, ky; int next, hit; } LogV;
#define HB 65536
static LogV *lv; static int nlv; static int *head;
static uint32_t hkey(int32_t x, int32_t y, int32_t z) { return ((uint32_t)(x >> 6) * 73856093u ^ (uint32_t)(y >> 6) * 19349663u ^ (uint32_t)(z >> 6) * 83492791u) & (HB - 1); }

static void read_log(void)
{
    if (!lv) { lv = malloc(sizeof *lv * (SUBPIX_SIZE / 16)); head = malloc(sizeof *head * HB); }
    nlv = 0;
    if (!subpix_ok) return;
    uint32_t end = (uint32_t)g32(SUBPIX_BUF);
    if (end < SUBPIX_BUF + 16 || end > SUBPIX_BUF + SUBPIX_SIZE) return;
    for (uint32_t a = SUBPIX_BUF + 16; a + 16 <= end; a += 16) {
        int32_t key = g32(a);
        if ((uint32_t)key == 0x10001000u) continue;
        LogV *v = &lv[nlv++];
        v->x = g32(a + 4); v->y = g32(a + 8); v->z = g32(a + 12) >> 1; v->mode = g32(a + 12) & 1;
        v->kx = (int16_t)((uint32_t)key >> 16); v->ky = (int16_t)key; v->hit = 0;
    }
}
static void build_hash(void)
{
    for (int i = 0; i < HB; i++) head[i] = -1;
    for (int i = 0; i < nlv; i++) { uint32_t h = hkey(lv[i].x, lv[i].y, lv[i].z); lv[i].next = head[h]; head[h] = i; lv[i].hit = 0; }
}
/* nearest logged vertex within tolerance, -1 if none */
static int find_log(const double o[3], double *err)
{
    int32_t x = (int32_t)o[0], y = (int32_t)o[1], z = (int32_t)o[2];
    double az = o[2] < 0 ? -o[2] : o[2], tol = 4 + az * 0.004, best = tol; int bi = -1;
    for (int dx = -64; dx <= 64; dx += 64) for (int dy = -64; dy <= 64; dy += 64) for (int dz = -64; dz <= 64; dz += 64) {
        uint32_t h = hkey(x + dx, y + dy, z + dz);
        for (int i = head[h]; i >= 0; i = lv[i].next) {
            double ex = lv[i].x - o[0], ey = lv[i].y - o[1], ez = lv[i].z - o[2];
            double e = (ex < 0 ? -ex : ex) + (ey < 0 ? -ey : ey) + (ez < 0 ? -ez : ez);
            if (e < best) { best = e; bi = i; }
        }
    }
    if (err) *err = best;
    return bi;
}

static void nr2_probe(void)
{
    static int seq; seq++;
    NrCam c;
    if (!nr_cam_read(&c)) { LOG("nr2: no camera ([0x8383c] = %08x)", c.obj); return; }
    read_log();
    world_dump();                               /* fresh world decode (also writes world_NN.*) */
    long nt = world_tri_count();
    char path[600]; snprintf(path, sizeof path, "%s\\nr2_%02d.txt", shot_dir, seq);
    FILE *f = fopen(path, "w");
    if (!f) { LOG("nr2: cannot write %s", path); return; }
    fprintf(f, "NR2 camera probe %d: %d logged vertices (subpix %s), %ld world triangles\n", seq, nlv, subpix_ok ? "on" : "OFF", nt);
    fprintf(f, "camera object %08x: angles %d %d %d, position %d %d %d\n", c.obj, c.ang[0], c.ang[1], c.ang[2], c.pos[0], c.pos[1], c.pos[2]);
    fprintf(f, "rot +18:"); for (int i = 0; i < 9; i++) fprintf(f, " %d", c.rot[i]); fprintf(f, "\n");
    fprintf(f, "inv +48:"); for (int i = 0; i < 9; i++) fprintf(f, " %d", c.inv[i]); fprintf(f, "\n");
    fprintf(f, "+6C: %d %d %d\n", c.t6c[0], c.t6c[1], c.t6c[2]);
    fprintf(f, "float 0x83e50:"); for (int i = 0; i < 9; i++) fprintf(f, " %.6f", c.fm[i]); fprintf(f, "\n");
    fprintf(f, "scale [0x83e80] %.9g (1/scale %.3f), position 0x83e84 %d %d %d\n", c.scale, c.scale ? 1.0 / c.scale : 0.0, c.fpos[0], c.fpos[1], c.fpos[2]);

    /* screen centres from the log (same arithmetic as glide.c subpix_ingest) */
    double cxs = 0, cys[2] = { 0, 0 }; int ncx = 0, ncy[2] = { 0, 0 };
    for (int i = 0; i < nlv; i++) {
        int32_t d = lv[i].z - 128; if (d > -128) continue;
        int32_t q = 0x800000 / d;
        int64_t X2 = (int64_t)lv[i].x * q * 2; if (X2 != (int32_t)X2) continue;
        int32_t X = ((int32_t)X2 + 0x13f0000) >> 16, Y = (int32_t)((uint32_t)lv[i].y * (uint32_t)q);
        Y = lv[i].mode ? Y >> 16 : Y >> 15;
        cxs += lv[i].kx - X + 319; ncx++; cys[lv[i].mode] += lv[i].ky - Y; ncy[lv[i].mode]++;
    }
    fprintf(f, "screen centre from the log: x %.3f (%d), y mode 0 %.3f (%d), mode 1 %.3f (%d)\n",
            ncx ? cxs / ncx : 0, ncx, ncy[0] ? cys[0] / ncy[0] : 0, ncy[0], ncy[1] ? cys[1] / ncy[1] : 0, ncy[1]);

    int best = -1, bestn = 0;
    if (nlv && nt) {
        fprintf(f, "\ncandidate  (bit0 columns, bit1..3 negate x/y/z): logged vertices reproduced, mean error\n");
        for (int k = 0; k < 16; k++) {
            build_hash();
            double esum = 0; long ne = 0;
            for (long t = 0; t < nt; t++) for (int j = 0; j < 3; j++) {
                double o[3], e; cam_space(&c, k, world_tri_vertex(t, j), o);
                if (o[2] > 0 || o[2] < -60000) continue;      /* in front: the game drops d = z - 128 > -128 */
                int i = find_log(o, &e);
                if (i >= 0 && !lv[i].hit) { lv[i].hit = 1; esum += e; ne++; }
            }
            fprintf(f, "  %2d: %6ld / %d (%.1f %%), mean |error| %.2f\n", k, ne, nlv, 100.0 * ne / nlv, ne ? esum / ne : 0);
            if (ne > bestn) { bestn = (int)ne; best = k; }
        }
        fprintf(f, "best candidate %d: %d / %d\n", best, bestn, nlv);
    }
    /* logged vertices (for an offline fit): camera x y z mode, packed screen x y, matched by the best */
    if (best >= 0) {
        build_hash();
        for (long t = 0; t < nt; t++) for (int j = 0; j < 3; j++) {
            double o[3]; cam_space(&c, best, world_tri_vertex(t, j), o);
            if (o[2] > 0 || o[2] < -60000) continue;
            int i = find_log(o, 0); if (i >= 0) lv[i].hit = 1;
        }
    }
    fprintf(f, "\nlogged: x y z mode screen_x screen_y matched\n");
    for (int i = 0; i < nlv; i++) fprintf(f, "%d %d %d %d %d %d %d\n", lv[i].x, lv[i].y, lv[i].z, lv[i].mode, lv[i].kx, lv[i].ky, lv[i].hit);
    fclose(f);
    LOG("nr2: probe %d: camera pos %d %d %d angles %d %d %d, %d logged vertices, best convention %d reproduces %d (%.1f %%) -> %s",
        seq, c.pos[0], c.pos[1], c.pos[2], c.ang[0], c.ang[1], c.ang[2], nlv, best, bestn, nlv ? 100.0 * bestn / nlv : 0.0, path);
}

/* NR2 result for the native renderer (NR3): world (x, y, z, 1) -> Glide pixel space, row-major
 * 4x4: X = row 0, Y = row 1 (window lines, already * 1.2), W = row 3 (= 1 / oow); sx = X / W,
 * sy = Y / W. Row 2 = W too (depth left to the backend: e.g. a w-buffer from W). Valid for the
 * view the game drew last (83d68 publishes it once per view). Returns 0 if no camera.
 * The y centre 260 is the race / demo one (all 4 probes); menus may use another (step 8). */
float nr_fm_draw[9]; int nr_fm_ok;   /* the camera matrix of the frame being drawn (nr_view): the ray-traced sun / sky vectors use it, not 0x83e50 at the swap, which may already hold the next view */
static int nr3_ready;   /* (defined below) */
static int nr3_menu_world;
int nr_view(float m[16])
{
    NrCam c;
    if (!nr_cam_read(&c)) return 0;
    memcpy(nr_fm_draw, c.fm, sizeof nr_fm_draw); nr_fm_ok = 1;
    double V[3][4];                              /* camera space = V * (p, 1) */
    for (int i = 0; i < 3; i++) {
        double t = 0;
        for (int j = 0; j < 3; j++) { V[i][j] = c.fm[3 * j + i]; t -= V[i][j] * c.fpos[j]; }
        V[i][3] = t;
    }
    /* screen centre: the race's 319 / 260; in the menus (no world) the one measured from the game's projected vertices
     * (glide.c, last frame: car selection ~200) */
    double cx = 319.0, cy = 260.0;
    { extern double glide_centre_x, glide_centre_y; extern long glide_centre_n;
      static double mcx = 319.0, mcy = 260.0; static int mok;   /* a menu room keeps the last measured centre (frames without a measure) */
      if ((!nr3_ready || nr3_menu_world) && glide_centre_n) { mok = 1; mcx = (double)(long)(glide_centre_x + 1.0); mcy = (double)(long)(glide_centre_y + 1.0); }
      if (!nr3_ready) mok = mok && glide_centre_n;
      if ((!nr3_ready || nr3_menu_world) && mok) {   /* (menu rooms drawn natively too: user 2026-12-20 "pas aux mêmes positions") */ cx = mcx; cy = mcy;   /* + 0.5: the logged screen coordinates are truncated (mean bias -0.5) */
          static double lcy = -1; if (cy != lcy) { lcy = cy; LOG("nr_view: menu screen centre %.0f %.0f (measured from %ld vertices)", cx, cy, glide_centre_n); } } }
    for (int j = 0; j < 4; j++) {
        double w = (j == 3 ? 128.0 : 0.0) - V[2][j];
        m[0 + j] = (float)(cx * w - 256.0 * V[0][j]);
        m[4 + j] = (float)(1.2 * (cy * w - 256.0 * V[1][j]));
        m[8 + j] = (float)w;
        m[12 + j] = (float)w;
    }
    return 1;
}

/* called once per frame (glide swap), before the subpix log is reset */
static void nr3_frame(void);
static void cam_note_car(uint32_t o);
static void sky_frame_reset(void);
/* ---- NC2, car placement probe (2026-12-06). env S2NC2=1 (with S2NR3=1). The engine places a part
 * from the object's own per-part record when the object pointer is tagged 0x40000000 (83ecb ->
 * [edx+C8h] = object + 40h, 32 bytes per part, 8411c: angles +08 +0C +10, position +14 +18 +1C,
 * in place of the model's placement record +04..+18). Each non-track object drawn is copied at
 * draw time (nr_obj_draw -> nc2_snap); at frame end every vertex of every level of every part is
 * placed (worlddump.c model_part_world) with the records and with the model's static placement,
 * put in camera space (NR2 convention) and looked up in the game's projected-vertex log.
 * Every 100 frames: per car, per part, matched / total for the best level, both ways, and the
 * wheel records. A part reproduced with the records = NC2 placement is exact for it. */
int model_part_world(uint32_t model, int L, int s, const int32_t rec[6], const int32_t oang[3], const int32_t opos[3], float (*out)[3], int max);
#define NC2_MAX 32
#define NC2_BYTES (0x40 + 13 * 32)
static int nc2_env = -1, nc2_n; static long nc2_frames;
static struct { uint32_t o; int tag; uint8_t b[NC2_BYTES]; } nc2_s[NC2_MAX];
static void nc2_snap(uint32_t raw)
{
    if (nc2_env <= 0 || nc2_n >= NC2_MAX) return;
    uint32_t o = raw & ~0x40000000u;
    for (int i = 0; i < nc2_n; i++) if (nc2_s[i].o == o) return;
    if (!okl(o, NC2_BYTES)) return;
    nc2_s[nc2_n].o = o; nc2_s[nc2_n].tag = (raw & 0x40000000u) != 0; memcpy(nc2_s[nc2_n].b, LIN(o), NC2_BYTES); nc2_n++;
}
static void nc2_frame(void)
{
    if (nc2_env < 0) { const char *e = getenv("S2NC2"); nc2_env = e && atoi(e) != 0; if (nc2_env) LOG("nc2: car placement probe on"); }
    if (nc2_env <= 0) return;
    int n = nc2_n; nc2_n = 0;
    if (!n || ++nc2_frames % 100) return;
    NrCam c; if (!nr_cam_read(&c)) return;
    read_log(); if (!nlv) return;
    build_hash();
    uint32_t mtab = (uint32_t)g32(va_to_lin_pub(0x154760));
    static float wv[4096][3];
    for (int i = 0; i < n; i++) {
        const uint8_t *b = nc2_s[i].b; int32_t h[16]; memcpy(h, b, sizeof h);
        if (h[0] < 0 || h[0] >= 8192) continue;
        uint32_t model = (uint32_t)g32(mtab + 4u * (uint32_t)h[0]);
        int parts = g32(model + 0x14); if (parts < 1 || parts > 13) continue;
        if (parts < 4) continue;                         /* shadows, smoke, debris: not cars */
        char line[1200]; int ln = 0; long tm[2] = { 0, 0 }, tn = 0;
        for (int s = 0; s < parts; s++) {
            int bestL = -1, bm[2] = { 0, 0 }, bn = 0;
            for (int L = 0; L < 3; L++) for (int way = 0; way < 2; way++) {
                int32_t rec[6]; memcpy(rec, b + 0x40 + 32 * s + 8, sizeof rec);
                int nv = model_part_world(model, L, s, way == 0 && nc2_s[i].tag ? rec : 0, h + 5, h + 2, wv, 4096);
                if (!nv) continue;
                int m = 0;
                for (int k = 0; k < nv; k++) { double o[3]; cam_space(&c, 1, wv[k], o); if (o[2] > -128) continue; if (find_log(o, 0) >= 0) m++; }
                if (way == 0 && (bestL < 0 || m * (bn ? bn : 1) > bm[0] * nv)) { bestL = L; bm[0] = m; bn = nv; }
                if (way == 1 && L == bestL) bm[1] = m;
            }
            if (bestL < 0) continue;
            tm[0] += bm[0]; tm[1] += bm[1]; tn += bn;
            ln += snprintf(line + ln, sizeof line - (size_t)ln, " %d:L%d %d/%d/%d", s, bestL, bm[0], bm[1], bn);
        }
        LOG("nc2: frame %ld obj %08x model %d tag %d pos %d %d %d ang %d %d %d: matched records/static/verts %ld/%ld/%ld |%s",
            nc2_frames, nc2_s[i].o, h[0], nc2_s[i].tag, h[2], h[3], h[4], h[5], h[6], h[7], tm[0], tm[1], tn, line);
        for (int s = 4; s < parts && nc2_s[i].tag; s++) {
            const int32_t *r = (const int32_t *)(b + 0x40 + 32 * s);
            if (s == 4 || s == 8) LOG("nc2:   part %d record: %08x %08x ang %d %d %d pos %d %d %d", s, (uint32_t)r[0], (uint32_t)r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        }
    }
}

/* ---- NC3 probe (2026-12-06), env S2NC3PROBE=1: how the game draws car triangles (states, colours),
 * the material draw table 0x7b310, raw material entries / untextured polygon headers of a car. */
static int nr3_is_ready(void);
static uint32_t nc3_cur_tag;   /* object being drawn: a tagged car (per-part records), else 0 */
static int nc3p_env = -1, nc3p_any; static long nc3p_frames;
typedef struct { RState s; long n; float cmin[4], cmax[4]; RVertex ex[3]; } Nc3pState;
static Nc3pState nc3p[64]; static int nc3p_n;
static void nc3p_tri(const RState *st, const RVertex *v)
{
    if (nc3p_env <= 0 || !nc3_cur_tag) return;
    nc3p_any = 1;
    RState k = *st; k.clip_x0 = k.clip_y0 = k.clip_x1 = k.clip_y1 = 0; k.tex = st->tex >= 0 ? 0 : -1;
    int i; for (i = 0; i < nc3p_n; i++) if (!memcmp(&nc3p[i].s, &k, sizeof k)) break;
    if (i == nc3p_n) { if (nc3p_n == 64) return; memset(&nc3p[i], 0, sizeof nc3p[i]); nc3p[i].s = k; memcpy(nc3p[i].ex, v, sizeof nc3p[i].ex); for (int c = 0; c < 4; c++) { nc3p[i].cmin[c] = 1e9f; nc3p[i].cmax[c] = -1e9f; } nc3p_n++; }
    Nc3pState *p = &nc3p[i]; p->n++;
    for (int j = 0; j < 3; j++) { const float c4[4] = { v[j].r, v[j].g, v[j].b, v[j].a }; for (int c = 0; c < 4; c++) { if (c4[c] < p->cmin[c]) p->cmin[c] = c4[c]; if (c4[c] > p->cmax[c]) p->cmax[c] = c4[c]; } }
}
static void nc3p_frame(void)
{
    if (nc3p_env < 0) { const char *e = getenv("S2NC3PROBE"); nc3p_env = e && atoi(e) != 0; if (nc3p_env) LOG("nc3: probe on"); }
    if (nc3p_env <= 0 || !nr3_is_ready()) return;
    if (nc3p_any) nc3p_frames++; nc3p_any = 0;
    if (nc3p_frames != 300) return; nc3p_frames++;
    for (int i = 0; i < nc3p_n; i++) { const Nc3pState *p = &nc3p[i]; const RState *s = &p->s;
        LOG("nc3: state %d: %ld tris, tex %s fmt %d, cc %d %d %d %d %d, ac %d %d %d %d %d, tc %d %d %d %d %d %d, blend %d %d %d %d, chroma %d %06x, atest %d %d, fog %d, cull %d, depth %d %d %d, const %08x; rgba min %.0f %.0f %.0f %.0f max %.0f %.0f %.0f %.0f; ex %.0f,%.0f,%.0f,%.0f %.0f,%.0f,%.0f %.0f,%.0f,%.0f",
            i, p->n, s->tex >= 0 ? "yes" : "no", s->tex_fmt, s->cc_func, s->cc_fac, s->cc_loc, s->cc_oth, s->cc_inv, s->ac_func, s->ac_fac, s->ac_loc, s->ac_oth, s->ac_inv,
            s->tc_rgb_func, s->tc_rgb_fac, s->tc_a_func, s->tc_a_fac, s->tc_rgb_inv, s->tc_a_inv, s->blend_src, s->blend_dst, s->blend_asrc, s->blend_adst, s->chroma_on, s->chroma_rgb,
            s->alpha_test_func, s->alpha_ref, s->fog_mode, s->cull, s->depth_mode, s->depth_func, s->depth_mask, s->constant_rgba,
            p->cmin[0], p->cmin[1], p->cmin[2], p->cmin[3], p->cmax[0], p->cmax[1], p->cmax[2], p->cmax[3],
            p->ex[0].r, p->ex[0].g, p->ex[0].b, p->ex[0].a, p->ex[1].r, p->ex[1].g, p->ex[1].b, p->ex[2].r, p->ex[2].g, p->ex[2].b); }
    uint32_t t = va_to_lin_pub(0x7b310);
    for (int ty = 0; ty < 0x140; ty += 0x10) { char b[200]; int n = 0; for (int v = 0; v < 16; v += 4) n += snprintf(b + n, sizeof b - (size_t)n, " %05x", (uint32_t)g32(t + (uint32_t)(ty + v))); LOG("nc3: draw table type %03x:%s", ty, b); }
    uint32_t o = nc2_s[0].o; (void)o;
    uint32_t mtab = (uint32_t)g32(va_to_lin_pub(0x154760)), model = 0;
    for (int mi = 712; mi <= 715 && !model; mi++) model = (uint32_t)g32(mtab + 4u * (uint32_t)mi);
    if (!okl(model, 0xc0)) return;
    uint32_t mb = (uint32_t)g32(model + 0xb4);
    for (int i = 0; i < 24; i++) { char b[200]; int n = 0; for (int k = 0; k < 8; k++) n += snprintf(b + n, sizeof b - (size_t)n, " %08x", (uint32_t)g32(mb + 0x20u * (uint32_t)i + 4u * (uint32_t)k)); LOG("nc3: material +%03x:%s", 0x20 * i, b); }
    int parts = g32(model + 0x14), shown = 0, n80 = 0; if (parts > 13) parts = 13;
    for (int s = 0; s < parts; s++) {
        uint32_t part = model + (uint32_t)g32(model + 0x18 + 4u * (uint32_t)s);
        for (int k = 0; k < 16; k++) {
            uint32_t ord = part + (uint32_t)g32(part + 0x28 + 4u * (uint32_t)k);
            for (int j = 0; j < 256; j++) {
                int16_t off; memcpy(&off, LIN(ord + 2u * (uint32_t)j), 2); if (off <= 0) break;
                uint32_t poly = part + (uint32_t)off; uint16_t w[8]; memcpy(w, LIN(poly), 16);
                uint32_t ty = (uint32_t)g32(mb + (w[2] & ~15u));
                if (ty == 0x80) n80++;
                if (shown >= 24 || (ty != 0x80 && shown >= 4)) continue;
                LOG("nc3: part %d poly +%x: %04x %04x %04x %04x %04x %04x %04x %04x (type %x)", s, off, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], ty); shown++;
            }
        }
    }
    LOG("nc3: model %08x: %d polygon orders entries of type 80h", model, n80);
}

static void cam_look_restore(void);
void nr_cam_frame(void)
{
    cam_look_restore();   /* look around: the camera object back as the game left it */
    sky_frame_reset();
    nc3p_frame();
    if (nr2_request) { nr2_request = 0; nr2_probe(); }
    nc2_frame();
    nr3_frame();
}

/* ============================================================================================
 * NR3, hybrid frame (2026-12-05). env S2NR3=1 (S2ZBUF is not needed: only the native world writes
 * depth; the game's own 3D triangles only test it). The decoded world is drawn natively (nr_view, depth)
 * at the first 3D triangle of each frame, through the same backend as the Glide triangles; the
 * game's own world triangles are dropped. Everything else (cars, shadows, smoke, sky, HUD)
 * stays the game's.
 * - Which Glide triangles are world: int FE at 84033 (patch_funcs.h; 84028 runs once per drawn
 *   object, sorted, right after 83e9c stored the object at [0x7d4e4 + D8h]) -> nr_obj_draw: the
 *   object is world when it lies in a cell list (address ranges from world_decode). Only opaque
 *   (not blended) 3D triangles are dropped, so particles drawn after the last object stay.
 * - Render state: the game's own state of its last world triangle (one for opaque, one for
 *   colour-keyed), texture replaced; vertex colour = mean colour of the game's world triangles
 *   of the previous frame; fog alpha = the game's own alpha-vs-distance curve (glide.c).
 * - Back faces culled (the game culls: trees carry reversed copies); the front side is found
 *   from the ground (most horizontal triangles face up). Near clip at w = 64.
 * - Distance: like the game, up to the farthest w of its own 3D triangles of the previous
 *   frame (env S2NR3FAR=N: N units, 0 = no limit). Full view is NR4.
 * - A world is used when it has >= 64 cell lists (menu scenes have 9), 50 frames after its
 *   grid appears; textures are made once per world (backend texture slots). */
#include "render.h"
int sim_in_race(void);
void world_decode(int files);
const float *world_tri_vert5(long i, int k);
int world_tri_mat(long i);
int world_mat_count(void);
int world_mat_info(int mi, int *type, int *tex);
const uint8_t *world_tex_rgba(int id, int keyed, int *w, int *h, uint32_t *key);
int model_flat_quad(uint32_t mi);
int world_obj_ranges(const uint32_t (**r)[2]);
float glide_fog_at(float w);

int nr3_on; volatile int nr3_toggle;   /* remote "nr3": native world on / off (with env S2NR3=1) */
int nr3_bias = 200;   /* env S2NR3BIAS: the game's kept 3D triangles pass the depth test up to this many units behind the native world (tyres, shadows, smoke touch the road) */
static int nr3_garage, garage_seen, mw_seen_cur, mw_seen_prev;   /* menu world: the game drew its scenery this / last frame */
#define NR3_WORLD_SHOWN (!nr3_menu_world || mw_seen_cur || mw_seen_prev)   /* a menu world only on the screens that show it (user 2026-12-20: the garage over the league map) */
static uint8_t pl_model[8192]; static void car_preload_queue(uint32_t mi); static void menu_cars_preload(void);
static int hd_defer_on(void); static void hd_queue_add(int id, int keyed); static void hd_queue_step(void);   /* car textures loaded ahead in the menus */   /* G1 menu scene (see nr3_scene_build) */
static uint32_t scene_obj[512], gframe_obj[256]; static int scene_n, scene_dirty, gframe_n, scene_wait;   /* G1 */
static void nr3_static_frame(const float M[16]);
static int nr3_env = -1, nr3_ready, nr3_wait, nr3_cur_world, nr3_drawn, nr3_native, front_sign = 1;
static int nr3_cur_car;   /* the object being drawn is not part of the track (a car) */
int nr3_tri_car;          /* the triangle being submitted is an opaque car triangle (render_d3d12.c: DXR mask, car body reflections) */
int nr3_tri_glass;        /* native car glass being submitted: 1 = mask only (clear), 2 = drawn (dark opaque); both (render_d3d12.c: no colour, DXR mask 3, reflective in the ray structure) */
static volatile int nr_shadow_live;   /* > 0: ray-traced shadows were requested lately (nr_sun_dxr): the game's flat car shadow (model 711) is hidden */
int nr3_car_id;           /* number (1-255) of the native car being drawn */
int nr3_car_dark;         /* the native car being drawn is in a tunnel (game state, car object +20h >= 80000h) */
int nr3_tri_rtonly;        /* the triangles go to the ray structure only, not drawn (render_d3d12.c): the native cars' back faces, for complete shadows */
int nr3_tri_grow;         /* NC5 fill: the native car triangles being submitted are grown by nr3_grow_px (render_d3d12.c d3d_triangles), not captured */
float nr3_grow_px;
int nr3_tri_metal;        /* NC5: the native car triangles being submitted are chrome (wheel rim faces): render_d3d12.c flag 0x20000 */
int nr3_tri_panel;        /* blended native car panel (glass modes 2-3): writes the DXR mask by its alpha (render_d3d12.c), so the glass reflection follows the painted parts */
int nc3_glass_dark;        /* glass mode 3 (dark opaque): stronger reflection (shader bit 2) */
int nc3_glass_rt;          /* car glass mode 2 on: the reflection shader treats glass as clear (no darkness test, no tint) */
static uint32_t nr3_tab, nr3_mtab;
static RState tmpl[2]; static int have_tmpl[2];
static uint32_t nc3_menu_obj;   /* the menu car being drawn natively (no world loaded) */
/* menus: the background picture (the texture covering the most screen in a frame: a 2D picture, or a far full-screen 3D quad)
 * is the sky that the cars' reflected rays see (user 2026-12-20). Counted per frame in nr3_tri, picked in nr_sky_dxr. */
static int menu_bg_tex = -1, menu_bg_cand[32]; static double menu_bg_area[32]; static int menu_bg_n, menu_bg_seen3d;
static double csum[2][3]; static long cn[2]; static float ccol[2][3] = { { 255, 255, 255 }, { 255, 255, 255 } };
static float maxw_prev, maxw_cur, far_env = -1;
static int nmat3, *mat_tex, *mat_type; static uint32_t *mat_key;
/* texture edge lines (user 2026-12-20): the world textures are small (16..256 texels) and every polygon's uv stays in
 * 0..1 (England: 0 of 34979 outside; the designers inset by 2/256 only, 1/8 texel on a 16-texel texture), but the
 * game's state samples with WRAP: bilinear blends the opposite edge in along every seam. A material whose triangles
 * all stay inside its texture is drawn with CLAMP (env S2NR3CLAMP=0: as the game). */
static uint8_t *mat_inside; int nr3_clamp = -1;   /* remote "clamp" toggles it (host_win32.c) */
static int tex_handle[0xc00];
static long ntri3, *order; static float (*tnorm)[3];
static uint32_t (*rng)[2]; static int nrng;
static long st_drop, st_drawn, st_frames, st_culled, st_hidden;
static float nr4_k = 1; static int nr4_ext = 0, vis_all, vis_ncells, vis_lists;   /* NR4, see nr4_vis */
extern int32_t far_now;

/* objects left to the game (play test 2026-12-05: windmills, animals, the donut sign were wrong):
 * special models / materials (worlddump.c WObj) and any object whose placement changes while the
 * race runs (spinning signs etc.: checked every frame against the decode-time placement) */
int world_tri_obj(long i);
int world_obj_count(void);
uint32_t world_obj_addr(int i, int32_t snap[6], int *special);
static int nobj3, *ospec, nexcl, nspec[4]; static uint32_t *oaddr, *excl; static int32_t (*osnap)[6];
static void excl_build(void)
{
    nexcl = 0;
    for (int i = 0; i < nobj3; i++) if (ospec[i]) excl[nexcl++] = oaddr[i];
    for (int i = 1; i < nexcl; i++) { uint32_t a = excl[i]; int j = i - 1; while (j >= 0 && excl[j] > a) { excl[j + 1] = excl[j]; j--; } excl[j + 1] = a; }
}
static int excl_has(uint32_t a)
{
    int lo = 0, hi = nexcl - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (a < excl[m]) hi = m - 1; else if (a > excl[m]) lo = m + 1; else return 1; }
    return 0;
}
static void objs_load(void)
{
    nobj3 = world_obj_count();
    free(ospec); free(oaddr); free(excl); free(osnap);
    ospec = calloc((size_t)nobj3 + 1, sizeof *ospec); oaddr = malloc(sizeof *oaddr * (size_t)(nobj3 + 1));
    excl = malloc(sizeof *excl * (size_t)(nobj3 + 1)); osnap = malloc(sizeof *osnap * (size_t)(nobj3 + 1));
    memset(nspec, 0, sizeof nspec);
    for (int i = 0; i < nobj3; i++) { oaddr[i] = world_obj_addr(i, osnap[i], &ospec[i]); if (ospec[i] > 0 && ospec[i] < 4) nspec[ospec[i]]++; }
    excl_build();
}
static void objs_check(void)                 /* once per frame: objects that moved go to the game */
{
    int changed = 0;
    for (int i = 0; i < nobj3; i++) if (!ospec[i]) {
        for (int q = 0; q < 6; q++) if (g32(oaddr[i] + 8 + 4 * (uint32_t)q) != osnap[i][q]) { ospec[i] = 3; nspec[3]++; changed = 1; break; }
    }
    if (changed) { excl_build(); LOG("nr3: objects that move, left to the game: %d", nspec[3]); }
}

static int rng_has(uint32_t a)
{
    int lo = 0, hi = nrng - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (a < rng[m][0]) hi = m - 1; else if (a >= rng[m][1]) lo = m + 1; else return 1; }
    return 0;
}
/* ---- NC1, native car renderer probe (2026-12-06). env S2NC1=1 (with S2NR3=1, in a race): every
 * object drawn that is not in a track cell list (nr3_cur_car) is logged once (16 dwords); 200
 * frames after the first one, every distinct model index is dumped in model space
 * (worlddump.c model_dump -> <game>\cars\mNNN.obj / .mtl / .txt / _tex), the car object pointer
 * table 0x13dec0 (2cfd0 stores car placement at entry 7 * car) is logged, and 8 samples 5 frames
 * apart log every car object's model / flags / position / angles (wheels: own objects?). */
int model_dump(uint32_t model, const char *base);
int _mkdir(const char *);
static int nc1_env = -1, nc1_n, nc1_t = -1;
static uint32_t nc1_obj[256]; static long nc1_hits[256];
static void nc1_seen(uint32_t o)
{
    for (int i = 0; i < nc1_n; i++) if (nc1_obj[i] == o) { nc1_hits[i]++; return; }
    if (nc1_n >= 256) return;
    nc1_obj[nc1_n] = o; nc1_hits[nc1_n++] = 1;
    if (nc1_t < 0) nc1_t = 0;
    char b[200]; int n = 0;
    for (int i = 0; i < 16; i++) n += snprintf(b + n, sizeof b - (size_t)n, " %08x", (uint32_t)g32(o + 4u * (uint32_t)i));
    LOG("nc1: object %d at %08x:%s", nc1_n - 1, o, b);
}
static void nc1_frame(void)
{
    if (nc1_t < 0) return;
    nc1_t++;
    if (nc1_t >= 200 && nc1_t < 240 && nc1_t % 5 == 0) {
        LOG("nc1: sample t=%d, %d objects", nc1_t, nc1_n);
        for (int i = 0; i < nc1_n; i++) { uint32_t o = nc1_obj[i];
            LOG("nc1:  obj %2d %08x model %4d flags %08x pos %d %d %d ang %d %d %d +20 %08x %08x %08x %08x hits %ld", i, o, g32(o), (uint32_t)g32(o + 4),
                g32(o + 8), g32(o + 12), g32(o + 16), g32(o + 20), g32(o + 24), g32(o + 28), (uint32_t)g32(o + 32), (uint32_t)g32(o + 36), (uint32_t)g32(o + 40), (uint32_t)g32(o + 44), nc1_hits[i]); }
    }
    if (nc1_t != 200) return;
    uint32_t tb = va_to_lin_pub(0x13dec0);
    for (int i = 0; i < 64; i += 8) {
        char b[200]; int n = 0;
        for (int k = 0; k < 8; k++) n += snprintf(b + n, sizeof b - (size_t)n, " %08x", (uint32_t)g32(tb + 4u * (uint32_t)(i + k)));
        LOG("nc1: car table 13dec0[%d..]:%s", i, b);
    }
    uint32_t mtab = (uint32_t)g32(va_to_lin_pub(0x154760)); int nmodels = 0;
    while (nmodels < 8192 && okl(mtab + 4u * (uint32_t)nmodels, 4) && (uint32_t)g32(mtab + 4u * (uint32_t)nmodels) != 0xffffffffu) nmodels++;
    LOG("nc1: model table %08x, %d models", mtab, nmodels);
    char dir[600]; snprintf(dir, sizeof dir, "%s\\cars", shot_dir); _mkdir(dir);
    int done[256], nd = 0;
    for (int i = 0; i < nc1_n; i++) {
        int mi = g32(nc1_obj[i]), dup = 0;
        for (int k = 0; k < nd; k++) if (done[k] == mi) dup = 1;
        if (dup || nd >= 256) continue;
        done[nd++] = mi;
        if (mi < 0 || mi >= nmodels) { LOG("nc1: object %d model %d outside the table", i, mi); continue; }
        char base[700]; snprintf(base, sizeof base, "%s\\m%03d", dir, mi);
        uint32_t md = (uint32_t)g32(mtab + 4u * (uint32_t)mi);
        LOG("nc1: model %d at %08x: %d L0 polygons -> %s.obj", mi, md, model_dump(md, base), base);
    }
}

/* ---- NC3, native cars (2026-12-06). env S2NC3=1 (with S2NR3=1; F4 = on / off in game). Each car
 * object (tagged, NC2) is drawn natively when the engine reaches it in its draw list (84033: the
 * camera of the current view is published), with the per-part record placement, level 0 of
 * every part, depth written (w-buffer like the native world), and its game triangles are
 * dropped. Shadows (model 711), smoke and debris stay the game's. How the game draws car
 * triangles (probe S2NC3PROBE, 2026-12-06): colour = texture (combine 3 8 1 1, no lighting,
 * vertex colour unused), fog off, no culling, alpha always; 40h colour key (record key),
 * 80h untextured = colour from the vertex = black; 100h / 120h (4444) and some others blended
 * src alpha / 1 - src alpha with the texture alpha. Native: pass 1 opaque (10h, 40h, 80h, A0h),
 * pass 2 blended (100h, 120h; depth tested, not written). The rim faces (parts of 1 polygon)
 * lie on the tyre side planes: drawn with a small depth bias so they win. */
typedef struct { float p[3][5]; float n[3]; int type, tex, part, var; } CarTri;   /* n = the polygon's stored normal (poly +14h, int32 x3) in world space, for the game's back-face test */
static CarTri nc3_back[4096]; static int nc3_nback;   /* the current car's back faces (ray structure only) */
int car_mesh(uint32_t o, CarTri *out, int max, const float cam[3], int ordmode, long stat[4]);
#ifndef NR_NEAR
#define NR_NEAR 64.0f
#endif
static void nr3_draw_world(void); static void menu_obj_probe(void);
static void sky_dome(const float M[16], const NrCam *c);
static void sky_frame_reset(void);
static int nc3_env = -1, nc3_on, nc3_drop, nc3_glass_kept, nc3_glassmode, nc3_dbg; volatile int nc3_toggle, nc3_ab, nc3_glass_next;
/* car glass modes (env S2NC3GLASS, Shift+F4 cycles): 0 = the game's glass (env-mapped sky), 1 = clear (no glass: the
 * inside of the car shows), 2 = clear + ray-traced reflections (needs S2DXR=3: the glass is drawn into the DXR mask and
 * the ray structure only, CSReflect adds the reflection by Fresnel over the inside), 3 = opaque dark glass + ray-traced
 * reflections (the inside is never seen: the cars are empty shells, the game was made so) */
static const char *nc3_glass_name[4] = { "game glass (sky env map)", "clear windows", "clear windows + ray-traced reflections", "dark windows + ray-traced reflections" };
uint32_t (*nr_tex_hash)(int);    /* set by the D3D12 backend: texture content hash */
static uint32_t nc3_glass = 0x381232b5u;   /* the game's glass env texture (first word of S2REFLTEX) */
int nc3_glass_bias = 8;           /* glide.c: kept glass triangles pass this many units behind the native car */
static long st_nc3_cars, st_nc3_tris, st_nc3_drop, st_nc3_frames, st_nc3_glass, st_nc3_shadow; static uint32_t nc3_frame_no = 1;
/* glass (A0h) of the car being drawn, projected: the game's triangles whose 3 corners land on these are kept */
static float nc3_gv[2048][3]; static int nc3_ngv;
static int nc3_is_glass(const RVertex *v)
{
    for (int j = 0; j < 3; j++) {
        float w = 1.0f / v[j].oow; int hit = 0;
        for (int i = 0; i < nc3_ngv && !hit; i++) { float dx = v[j].x - nc3_gv[i][0], dy = v[j].y - nc3_gv[i][1], dw = w - nc3_gv[i][2];
            if (dx > -2.5f && dx < 2.5f && dy > -2.5f && dy < 2.5f && dw > -(4 + 0.03f * w) && dw < 4 + 0.03f * w) hit = 1; }
        if (!hit) return 0;
    }
    return 1;
}
extern int nr3_submitting;
/* HD car textures (user 2026-12-08: "upscale les textures des voitures, même % que le ciel"): every native car texture is
 * saved once to car_src\<id>.bmp (colour-keyed texels filled from their neighbours, so the upscaler sees no key colour);
 * an AI-upscaled version (tools\sky_hd.ps1 -Kind car) in car_hd\<id>.bmp replaces it. The transparency comes from the
 * original texels (bilinear, threshold): key texels get the exact key colour back, alpha 0. env S2CARHD=0 = off. */
void sky_bmp_save(const char *fn, const uint32_t *px, int w, int h);
uint32_t *sky_bmp_load(const char *fn, int *ow, int *oh);
static int nc3_hd_handle[0xc00]; static uint8_t nc3_hd_tried[0xc00]; static uint64_t nc3_hd_us, nc3_tex_us, nc3_mesh_us, nc3_hd_us_last, nc3_hd_alpha_us, nc3_hd_create_us; static long nc3_tex_calls, nc3_hd_looks;
/* A car picture with the brake lights on is the plain picture with other lamps, lit by the game itself: car_hd\lit.txt (lines
 * "<lit id> <plain id>", written by the installer) names the pairs. Its HD version = the HD plain picture + the difference between
 * the two small pictures (smooth). NULL when the pair is not listed or the plain picture was not seen yet. */
static uint32_t *hd_lit(uint32_t hs, const uint8_t *px, int w, int h, int *W, int *H)
{
    static struct { uint32_t lit, off; } t[128]; static int n = -1; uint32_t off = 0;
    if (n < 0) { n = 0; FILE *f = fopen("car_hd/lit.txt", "r"); if (f) { char ln[64]; unsigned a, b; while (n < 128 && fgets(ln, sizeof ln, f)) if (sscanf(ln, "%x %x", &a, &b) == 2) { t[n].lit = a; t[n].off = b; n++; } fclose(f); } }
    for (int i = 0; i < n; i++) if (t[i].lit == hs) off = t[i].off;
    if (!off) return NULL;
    char fn[64]; int sw, sh; snprintf(fn, sizeof fn, "car_src/%08x.bmp", off); uint32_t *s = sky_bmp_load(fn, &sw, &sh); if (!s) return NULL;
    snprintf(fn, sizeof fn, "car_hd/%08x.bmp", off); uint32_t *hd = sw == w && sh == h ? sky_bmp_load(fn, W, H) : NULL;
    if (hd) for (int Y = 0; Y < *H; Y++) for (int X = 0; X < *W; X++) {
        float fx = (X + 0.5f) * w / *W - 0.5f, fy = (Y + 0.5f) * h / *H - 0.5f; int x0 = (int)(fx + 1) - 1, y0 = (int)(fy + 1) - 1; float tx = fx - x0, ty = fy - y0, d[3] = { 0, 0, 0 };
        for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) { int xx = x0 + i < 0 ? 0 : x0 + i >= w ? w - 1 : x0 + i, yy = y0 + j < 0 ? 0 : y0 + j >= h ? h - 1 : y0 + j, q = yy * w + xx;
            if (px[4 * q + 3] < 128) continue;
            float k = (i ? tx : 1 - tx) * (j ? ty : 1 - ty); for (int c = 0; c < 3; c++) d[c] += k * ((int)px[4 * q + c] - (int)(s[q] >> (16 - 8 * c) & 255)); }
        uint32_t *o = &hd[(size_t)Y * *W + X], v = 0;
        for (int c = 0; c < 3; c++) { int z = (int)((float)(*o >> (16 - 8 * c) & 255) + d[c] + 0.5f); v |= (uint32_t)(z < 0 ? 0 : z > 255 ? 255 : z) << (16 - 8 * c); }
        *o = (*o & 0xff000000u) | v; }
    free(s); return hd;
}
static int nc3_tex_hd(int id, const uint8_t *px, int w, int h, uint32_t key)
{
    if (nc3_hd_tried[id]) return nc3_hd_handle[id];
    nc3_hd_tried[id] = 1; nc3_hd_handle[id] = -1;
    nc3_hd_looks++; { static int tm = -1, nl; if (tm < 0) tm = getenv("S2CARTIME") != 0; if (tm && nl++ < 400) LOG("car time: HD look-up texture %d %dx%d", id, w, h); }
    static int on = -1; if (on < 0) { const char *e = getenv("S2CARHD"); on = e ? atoi(e) : 1; }
    if (!on || w < 8 || h < 8) return -1;
    uint32_t hs = 2166136261u; for (int i = 0; i < w * h * 4; i++) hs = (hs ^ px[i]) * 16777619u;
    char fn[64]; _mkdir("car_src"); snprintf(fn, sizeof fn, "car_src/%08x.bmp", hs);
    {   FILE *t = fopen(fn, "rb");
        if (t) fclose(t);
        else {   /* fill transparent texels from the nearest opaque ones (a few passes), so no key colour bleeds into the upscale */
            uint32_t *o = malloc(sizeof *o * (size_t)(w * h)); uint8_t *ok = malloc((size_t)(w * h));
            for (int i = 0; i < w * h; i++) { o[i] = 0xff000000u | (uint32_t)px[4 * i] << 16 | (uint32_t)px[4 * i + 1] << 8 | px[4 * i + 2]; ok[i] = px[4 * i + 3] >= 128; }
            for (int pass = 0; pass < 8; pass++) { int ch = 0;
                for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { int i = y * w + x; if (ok[i]) continue;
                    unsigned s[3] = { 0, 0, 0 }, c = 0;
                    for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) { int xx = x + dx, yy = y + dy; if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                        int j = yy * w + xx; if (ok[j] != 1) continue; s[0] += o[j] >> 16 & 255; s[1] += o[j] >> 8 & 255; s[2] += o[j] & 255; c++; }
                    if (c) { o[i] = 0xff000000u | (s[0] / c) << 16 | (s[1] / c) << 8 | (s[2] / c); ok[i] = 2; ch++; } }
                for (int i = 0; i < w * h; i++) if (ok[i] == 2) ok[i] = 1;
                if (!ch) break; }
            sky_bmp_save(fn, o, w, h); free(o); free(ok);
        }
    }
    int W, H; snprintf(fn, sizeof fn, "car_hd/%08x.bmp", hs);
    uint64_t host_time_us(void); uint64_t t0_ = host_time_us();
    uint32_t *hd = sky_bmp_load(fn, &W, &H); if (!hd) hd = hd_lit(hs, px, w, h, &W, &H); nc3_hd_us_last = host_time_us() - t0_; nc3_hd_us += nc3_hd_us_last; if (!hd) return -1;
    int anyt = 0; for (int i = 0; i < w * h && !anyt; i++) anyt = px[4 * i + 3] < 128;
    if (anyt) for (int Y = 0; Y < H; Y++) for (int X = 0; X < W; X++) {   /* alpha: bilinear of the original, threshold 0.5 */
        float fx = (X + 0.5f) * w / W - 0.5f, fy = (Y + 0.5f) * h / H - 0.5f; int x0 = (int)(fx + 1) - 1, y0 = (int)(fy + 1) - 1; float tx = fx - x0, ty = fy - y0, a = 0;
        for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) { int xx = x0 + i < 0 ? 0 : x0 + i >= w ? w - 1 : x0 + i, yy = y0 + j < 0 ? 0 : y0 + j >= h ? h - 1 : y0 + j;
            a += (i ? tx : 1 - tx) * (j ? ty : 1 - ty) * px[4 * (yy * w + xx) + 3]; }
        uint32_t *d = &hd[(size_t)Y * W + X];
        if (a < 128) *d = key & 0xffffffu;
        else { *d |= 0xff000000u; if ((*d & 0xffffffu) == (key & 0xffffffu)) *d ^= 1; }   /* an opaque texel never equals the key */
    }
    uint64_t t1_ = host_time_us(); nc3_hd_alpha_us += t1_ - t0_ - (nc3_hd_us_last);
    nc3_hd_handle[id] = render->texture_create(W, H, hd); free(hd); nc3_hd_create_us += host_time_us() - t1_;
    { static int nl; if (nl++ < 40) LOG("nc3: HD car texture %s (%dx%d, was %dx%d) for texture %d", fn, W, H, w, h, id); }
    return nc3_hd_handle[id];
}
/* the texture caches per game texture id (tex_handle, nc3_hd_handle) hold a picture the game may replace at the same
 * id (menu screens: each team's garage reloads the texture pages; user 2026-12-20: wrong textures on the cars).
 * Once per texture re-read (worlddump.c world_tex_gen) each cached id compares a hash of its current picture. */
static unsigned th_gen[0xc00]; static uint32_t th_hash[0xc00];
static void tex_cache_check(int id, const uint8_t *px, int w, int h)
{
    extern unsigned world_tex_gen;
    static int on = -1; if (on < 0) { const char *e = getenv("S2TEXCHECK"); on = e ? atoi(e) : 1; } if (!on) return;
    if (th_gen[id] == world_tex_gen + 1) return;   /* (+1: 0 = never seen) */
    th_gen[id] = world_tex_gen + 1;
    uint32_t world_tex_sig(int); uint32_t hsh = world_tex_sig(id) ^ (uint32_t)(w * 65536 + h); (void)px;   /* the record's content signature (the texels change when keyed in place) */
    if (hsh == th_hash[id]) return;
    { static int tm = -1, nl; if (tm < 0) tm = getenv("S2CARTIME") != 0; if (tm && th_hash[id] && nl++ < 60) LOG("car time: texture %d changed (%08x -> %08x, %dx%d, gen %u)", id, th_hash[id], hsh, w, h, world_tex_gen); }
    th_hash[id] = hsh;
    if (tex_handle[id] >= 0) {
        render->texture_destroy(tex_handle[id]); tex_handle[id] = -1; }
    if (nc3_hd_tried[id]) { if (nc3_hd_handle[id] >= 0) render->texture_destroy(nc3_hd_handle[id]); nc3_hd_tried[id] = 0; nc3_hd_handle[id] = -1; }
}
static int nc3_tex_(int id, int keyed, uint32_t *key);
static int nc3_tex(int id, int keyed, uint32_t *key)
{
    uint64_t host_time_us(void); uint64_t t0 = host_time_us(); int r = nc3_tex_(id, keyed, key); nc3_tex_us += host_time_us() - t0; nc3_tex_calls++; return r;
}
static int nc3_tex_(int id, int keyed, uint32_t *key)
{
    if (id < 0 || id >= 0xc00) return -1;
    int w, h; const uint8_t *px = world_tex_rgba(id, keyed, &w, &h, key);
    if (!px) return -1;
    tex_cache_check(id, px, w, h);
    {   /* debug S2SCENEDUMP: car textures, once per decode generation, with a noise score (neighbour difference) */
        static int dbg = -1; static unsigned seen[0xc00]; extern unsigned world_tex_gen;
        if (dbg < 0) dbg = getenv("S2SCENEDUMP") != 0;
        if (dbg && seen[id] != world_tex_gen + 1) { seen[id] = world_tex_gen + 1; double sc = 0; long nn = 0;
            for (int y = 0; y < h; y++) for (int x = 0; x + 1 < w; x++) { const uint8_t *p0 = px + 4 * (y * w + x); for (int c = 0; c < 3; c++) sc += abs((int)p0[c] - (int)p0[4 + c]); nn++; }
            uint32_t inf[4] = { 0 }; char fn[400]; snprintf(fn, sizeof fn, "%s\\car_tex_%04d.bmp", shot_dir, id); world_tex_bmp(id, fn, inf);
            LOG("car tex %d: %dx%d fmt %u lod %u asp %u data %08x noise %.1f", id, w, h, inf[0], inf[1], inf[2], inf[3], nn ? sc / nn : 0); } }
    if (hd_defer_on() && !nc3_hd_tried[id]) { hd_queue_add(id, keyed); }   /* menu room: the HD picture comes later (no freeze) */
    else { int hd = nc3_tex_hd(id, px, w, h, *key); if (hd >= 0) return hd; }   /* HD car texture */
    if (tex_handle[id] < 0) {
        uint32_t *argb = malloc(sizeof *argb * (size_t)(w * h));
        for (int i = 0; i < w * h; i++) argb[i] = (uint32_t)px[4 * i + 3] << 24 | (uint32_t)px[4 * i] << 16 | (uint32_t)px[4 * i + 1] << 8 | px[4 * i + 2];
        tex_handle[id] = render->texture_create(w, h, argb); free(argb);
    }
    return tex_handle[id];
}
static RVertex nc3_vb[3 * 4096]; static int nc3_nvb;
static void nc3_flush(const RState *s, int opaque)
{
    if (!nc3_nvb) return;
    extern int nr3_tri_car; int keep = nr3_tri_car; nr3_tri_car = opaque;   /* DXR mask: car body (glass found by its texture) */
    nr3_tri_panel = nc3_glassmode >= 2 && !nr3_tri_glass && !(s->blend_src == 4 && s->blend_dst == 0);   /* blended panels only: not the glass, not the depth-only pass */
    render->triangles(s, nc3_vb, nc3_nvb); nr3_tri_car = keep; nr3_tri_panel = 0; nc3_nvb = 0;
}
static void nc3_emit(const float M[16], const float (*p)[5], const float col[3])
{
    float P[3][5]; int nin = 0;
    for (int j = 0; j < 3; j++) {
        for (int r = 0; r < 3; r++) { int q = r == 2 ? 3 : r; P[j][r] = M[4 * q] * p[j][0] + M[4 * q + 1] * p[j][1] + M[4 * q + 2] * p[j][2] + M[4 * q + 3]; }
        P[j][3] = p[j][3]; P[j][4] = p[j][4];
        if (P[j][2] >= NR_NEAR) nin++;
    }
    if (!nin) return;
    if (nin == 3) {
        int ox = 0, oX = 0, oy = 0, oY = 0;
        for (int j = 0; j < 3; j++) { float x = P[j][0] / P[j][2], y = P[j][1] / P[j][2]; ox += x < 0; oX += x > 640; oy += y < 0; oY += y > 480; }
        if (ox == 3 || oX == 3 || oy == 3 || oY == 3) return;
    }
    float Q[4][5]; int nq = 0;
    for (int j = 0; j < 3; j++) {
        const float *a = P[j], *b = P[(j + 1) % 3];
        int ain = a[2] >= NR_NEAR, bin = b[2] >= NR_NEAR;
        if (ain) { memcpy(Q[nq], a, sizeof Q[0]); nq++; }
        if (ain != bin) { float f = (NR_NEAR - a[2]) / (b[2] - a[2]); for (int r = 0; r < 5; r++) Q[nq][r] = a[r] + f * (b[r] - a[r]); nq++; }
    }
    RVertex rv[4];
    for (int j = 0; j < nq; j++) {
        float oow = 1.0f / Q[j][2];
        rv[j].x = Q[j][0] * oow; rv[j].y = Q[j][1] * oow; rv[j].oow = oow; rv[j].ooz = 0;
        rv[j].r = col[0]; rv[j].g = col[1]; rv[j].b = col[2]; rv[j].a = 255;
        rv[j].sow = Q[j][3] * oow; rv[j].tow = Q[j][4] * oow;
    }
    for (int j = 1; j + 1 < nq; j++) { nc3_vb[nc3_nvb++] = rv[0]; nc3_vb[nc3_nvb++] = rv[j]; nc3_vb[nc3_nvb++] = rv[j + 1]; st_nc3_tris++; }
}
/* ---- NC4 HD car models (2026-12-07, env S2HDCARS=1, default on when a model exists): a car type (car_signature, the L0
 * vertex / polygon counts of its parts) is replaced by an external model: <game>\cars_hd\<name>\car.txt holds
 *   sig <signature as logged>      obj <file.obj>      [rot <deg about y>] [mirror 0/1] [scale k] [lift y]
 * The OBJ (+ .mtl, map_Kd = 32-bit or 24-bit TGA) is fitted to the game car: its box is turned (rot), mirrored on x
 * (mirror: the game's axes are left-handed; default 1), scaled to the game car's length (z) and centred, wheels on y = 0.
 * Drawn with the car object's transform (no per-part motion yet: the wheels are part of the model). */
static double cam_sin(double), cam_cos(double);
typedef struct { char sig[160]; int ntri; float (*v)[5]; int *mat; int nmat; int tex[16]; int ok; } HdCar;
static HdCar hd_car[8]; static int hd_ncar = -1, hd_on = -1;
static int hd_int(char **ps) { char *s = *ps; int neg = 0, v = 0; if (*s == '-') { neg = 1; s++; } while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); *ps = s; return neg ? -v : v; }
static unsigned char *hd_tga(const char *p, int *w, int *h)
{
    FILE *f = fopen(p, "rb"); if (!f) return 0;
    unsigned char hd[18]; if (fread(hd, 1, 18, f) != 18 || hd[2] != 2 || (hd[16] != 32 && hd[16] != 24)) { fclose(f); return 0; }
    *w = hd[12] | hd[13] << 8; *h = hd[14] | hd[15] << 8; int bpp = hd[16] / 8;
    size_t n = (size_t)*w * *h; unsigned char *raw = malloc(n * bpp); uint32_t *px = malloc(n * 4);
    fseek(f, 18 + hd[0], SEEK_SET);
    if (!raw || !px || fread(raw, bpp, n, f) != n) { fclose(f); free(raw); free(px); return 0; }
    fclose(f);
    int top = (hd[17] & 0x20) != 0;
    for (int y = 0; y < *h; y++) for (int x = 0; x < *w; x++) {
        const unsigned char *s = raw + ((size_t)(top ? y : *h - 1 - y) * *w + x) * bpp;
        px[(size_t)y * *w + x] = (uint32_t)(bpp == 4 ? s[3] : 255) << 24 | (uint32_t)s[2] << 16 | (uint32_t)s[1] << 8 | s[0];
    }
    free(raw); return (unsigned char *)px;   /* ARGB, top row first */
}
static void hd_load_one(const char *dir, HdCar *c)
{
    char p[700], l[512], obj[256] = ""; float rotd = 0, scale = 1, lift = 0; int mirror = 1;
    snprintf(p, sizeof p, "%s\\car.txt", dir); FILE *f = fopen(p, "r"); if (!f) return;
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "sig ", 4)) { snprintf(c->sig, sizeof c->sig, "%s", l + 4); c->sig[strcspn(c->sig, "\r\n")] = 0; }
        else if (!strncmp(l, "obj ", 4)) { snprintf(obj, sizeof obj, "%s", l + 4); obj[strcspn(obj, "\r\n")] = 0; }
        else sscanf(l, "rot %f", &rotd), sscanf(l, "mirror %d", &mirror), sscanf(l, "scale %f", &scale), sscanf(l, "lift %f", &lift);
    }
    fclose(f);
    if (!c->sig[0] || !obj[0]) return;
    snprintf(p, sizeof p, "%s\\%s", dir, obj); f = fopen(p, "r"); if (!f) { LOG("hdcar: %s missing", p); return; }
    int cv = 1 << 16, ct = 1 << 16, nv = 0, nt = 0, ntr = 0, ctr = 1 << 16, curm = 0;
    float (*V)[3] = malloc(sizeof *V * cv), (*T)[2] = malloc(sizeof *T * ct); int (*F)[7] = malloc(sizeof *F * ctr);
    char mnames[16][64]; int nm = 0; char mtl[256] = "";
    while (fgets(l, sizeof l, f)) {
        if (l[0] == 'v' && l[1] == ' ') { if (nv == cv) V = realloc(V, sizeof *V * (cv *= 2)); sscanf(l + 2, "%f %f %f", &V[nv][0], &V[nv][1], &V[nv][2]); nv++; }
        else if (l[0] == 'v' && l[1] == 't') { if (nt == ct) T = realloc(T, sizeof *T * (ct *= 2)); T[nt][0] = T[nt][1] = 0; sscanf(l + 3, "%f %f", &T[nt][0], &T[nt][1]); nt++; }
        else if (!strncmp(l, "mtllib ", 7)) { snprintf(mtl, sizeof mtl, "%s", l + 7); mtl[strcspn(mtl, "\r\n")] = 0; }
        else if (!strncmp(l, "usemtl ", 7)) { char nmn[64]; snprintf(nmn, sizeof nmn, "%s", l + 7); nmn[strcspn(nmn, "\r\n")] = 0; curm = -1;
            for (int i = 0; i < nm; i++) if (!strcmp(mnames[i], nmn)) curm = i;
            if (curm < 0) { if (nm < 16) { snprintf(mnames[nm], 64, "%s", nmn); curm = nm++; } else curm = 0; } }
        else if (l[0] == 'f' && l[1] == ' ') {
            int vi[16], ti[16], k = 0; char *s = l + 2;
            while (*s && k < 16) { while (*s == ' ' || *s == '\t') s++; if (!*s || *s == '\r' || *s == '\n') break;
                int a = 0, b = 0; a = hd_int(&s); if (*s == '/') { s++; if (*s != '/') b = hd_int(&s); if (*s == '/') { s++; hd_int(&s); } }
                vi[k] = a < 0 ? nv + a : a - 1; ti[k] = b < 0 ? nt + b : b - 1; k++; while (*s && *s != ' ' && *s != '\t') s++; }
            for (int j = 1; j + 1 < k; j++) { if (ntr == ctr) F = realloc(F, sizeof *F * (ctr *= 2)); int id[3] = { 0, j, j + 1 };
                for (int q = 0; q < 3; q++) { F[ntr][q] = vi[id[q]]; F[ntr][3 + q] = ti[id[q]]; } F[ntr][6] = curm; ntr++; }
        }
    }
    fclose(f);
    /* fit: turn about y, mirror x, then scale the length (z) to the game car's (m650 box z -718..731: the game cars are ~1450 units) */
    float cr = cam_cos(rotd * 3.14159265f / 180), sr = cam_sin(rotd * 3.14159265f / 180), mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
    for (int i = 0; i < nv; i++) { float x = V[i][0], z = V[i][2]; V[i][0] = (cr * x + sr * z) * (mirror ? -1 : 1); V[i][2] = -sr * x + cr * z;
        for (int a = 0; a < 3; a++) { if (V[i][a] < mn[a]) mn[a] = V[i][a]; if (V[i][a] > mx[a]) mx[a] = V[i][a]; } }
    float k = mx[2] > mn[2] ? 1450.0f * scale / (mx[2] - mn[2]) : 1;
    for (int i = 0; i < nv; i++) { V[i][0] = (V[i][0] - 0.5f * (mn[0] + mx[0])) * k; V[i][1] = (V[i][1] - mn[1]) * k + lift; V[i][2] = (V[i][2] - 0.5f * (mn[2] + mx[2])) * k; }
    c->v = malloc(sizeof *c->v * 3 * (size_t)ntr); c->mat = malloc(sizeof *c->mat * (size_t)ntr); c->ntri = 0;
    for (int t = 0; t < ntr; t++) { int okt = 1; for (int q = 0; q < 3; q++) if (F[t][q] < 0 || F[t][q] >= nv) okt = 0; if (!okt) continue;
        for (int q = 0; q < 3; q++) { float *d = c->v[3 * c->ntri + q]; const float *s = V[F[t][q]]; d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
            int ti = F[t][3 + q]; d[3] = ti >= 0 && ti < nt ? T[ti][0] : 0; d[4] = ti >= 0 && ti < nt ? 1.0f - T[ti][1] : 0; }
        c->mat[c->ntri++] = F[t][6]; }
    free(V); free(T); free(F);
    /* textures: map_Kd of each material, TGA */
    c->nmat = nm ? nm : 1; for (int i = 0; i < 16; i++) c->tex[i] = -1;
    if (mtl[0]) { snprintf(p, sizeof p, "%s\\%s", dir, mtl); f = fopen(p, "r"); int cm = -1;
        if (f) { while (fgets(l, sizeof l, f)) { char a[256]; if (sscanf(l, "newmtl %255s", a) == 1) { cm = -1; for (int i = 0; i < nm; i++) if (!strcmp(mnames[i], a)) cm = i; }
                else if (cm >= 0 && sscanf(l, " map_Kd %255s", a) == 1) { char tp[700]; snprintf(tp, sizeof tp, "%s\\%s", dir, a); size_t L = strlen(tp);
                    if (L > 4 && strcmp(tp + L - 4, ".tga")) { char *dot = strrchr(tp, '.'); if (dot) strcpy(dot, ".tga"); }   /* the PNG / JPEG was converted to TGA beside it */
                    int w, h; unsigned char *px = hd_tga(tp, &w, &h);
                    if (px) { c->tex[cm] = render->texture_create(w, h, (const uint32_t *)px); free(px); LOG("hdcar: texture %s %dx%d", tp, w, h); } else LOG("hdcar: texture %s not loaded (32/24-bit TGA)", tp); } }
            fclose(f); } }
    c->ok = c->ntri > 0;
    LOG("hdcar: %s: %d triangles, %d materials, box %.0f %.0f %.0f (game units), sig \"%s\"", dir, c->ntri, c->nmat, (mx[0] - mn[0]) * k, (mx[1] - mn[1]) * k, (mx[2] - mn[2]) * k, c->sig);
}
static void hd_load_all(void)
{
    hd_ncar = 0;
    const char *e = getenv("S2HDCARS"); hd_on = e ? atoi(e) : 1;
    if (!hd_on) { LOG("hdcar: off (S2HDCARS=0)"); return; }
    char p[600]; snprintf(p, sizeof p, "%s\\cars_hd\\list.txt", shot_dir);   /* one folder name per line */
    FILE *f = fopen(p, "r"); if (!f) { LOG("hdcar: no %s", p); return; }
    char l[256]; while (fgets(l, sizeof l, f) && hd_ncar < 8) { l[strcspn(l, "\r\n")] = 0; if (!l[0] || l[0] == '#') continue;
        char d[600]; snprintf(d, sizeof d, "%s\\cars_hd\\%s", shot_dir, l); memset(&hd_car[hd_ncar], 0, sizeof hd_car[0]); hd_load_one(d, &hd_car[hd_ncar]); if (hd_car[hd_ncar].ok) hd_ncar++; }
    fclose(f);
}
volatile int hd_toggle;
static int hd_draw(uint32_t o)
{
    if (hd_ncar < 0) hd_load_all();
    if (hd_toggle) { hd_toggle = 0; hd_on ^= 1; void port_toast(const char *); port_toast(hd_on ? "HD cars ON" : "HD cars OFF (game models)"); }
    if (!hd_on || !hd_ncar) return 0;
    int car_signature(uint32_t, char *, int); char sig[160]; if (!car_signature(o, sig, sizeof sig)) return 0;
    HdCar *c = 0; for (int i = 0; i < hd_ncar; i++) if (!strcmp(hd_car[i].sig, sig)) c = &hd_car[i];
    { static char seen[16][160]; static int ns; int k = 0; for (int i = 0; i < ns; i++) if (!strcmp(seen[i], sig)) k = 1;
      if (!k && ns < 16) { snprintf(seen[ns++], 160, "%s", sig); LOG("hdcar: car type \"%s\" (model %u) -> %s", sig, g32(o), c ? "HD model" : "game model"); } }
    if (!c) return 0;
    float M[16]; if (!nr_view(M)) return 0;
    int car_object_xform(uint32_t, double R[9], double T[3]); double R[9], Tt[3]; car_object_xform(o, R, Tt);
    RState b = tmpl[0];
    b.cc_func = 3; b.cc_fac = 8; b.cc_loc = 1; b.cc_oth = 1; b.cc_inv = 0; b.ac_func = 3; b.ac_fac = 8; b.ac_loc = 1; b.ac_oth = 1; b.ac_inv = 0;
    b.tc_rgb_func = 1; b.tc_rgb_fac = 0; b.tc_a_func = 1; b.tc_a_fac = 0; b.tc_rgb_inv = 0; b.tc_a_inv = 0;
    b.fog_mode = 0; b.cull = 0; b.alpha_test_func = 7; b.alpha_ref = 0; b.chroma_on = 0;
    b.depth_mode = 2; b.depth_func = 3; b.depth_mask = 1; b.depth_bias = 0; b.tex_fmt = 10; b.blend_src = 4; b.blend_dst = 0;
    b.clamp_s = 0; b.clamp_t = 0;
    static const float white[3] = { 255, 255, 255 }, grey[3] = { 160, 160, 160 };
    for (int m = 0; m < c->nmat; m++) {
        RState s = b; s.tex = c->tex[m]; if (s.tex < 0) { s.cc_oth = 0; s.ac_oth = 0; }
        nc3_nvb = 0;
        for (int t = 0; t < c->ntri; t++) {
            if (c->mat[t] != m) continue;
            float w[3][5];
            for (int q = 0; q < 3; q++) { const float *v = c->v[3 * t + q];
                for (int a = 0; a < 3; a++) w[q][a] = (float)(R[a] * v[0] + R[3 + a] * v[1] + R[6 + a] * v[2] + Tt[a]);
                w[q][3] = v[3]; w[q][4] = v[4]; }
            if (nc3_nvb + 12 > 3 * 4096) nc3_flush(&s, 1);
            nc3_emit(M, (const float (*)[5])w, s.tex < 0 ? grey : white);
        }
        nc3_flush(&s, 1);
    }
    st_nc3_cars++;
    return 1;
}
static int nc3_draw_car(uint32_t o)
{
    static CarTri ct[4096]; static int prim[4096];
    { extern int nr3_car_dark; int32_t v20 = (int32_t)g32(o + 0x20); nr3_car_dark = v20 >= 0x80000; }   /* the game's own "car in a tunnel" (darker car) state: its reflections never show the sky (render_d3d12.c flag 64) */
    { static int seq; seq = seq % 255 + 1; nr3_car_id = seq; }
    { void sun_note_car(uint32_t, const int32_t *); NrCam tc; if (nr_cam_read(&tc)) sun_note_car(o, tc.fpos); }   /* SK4: the camera car's tunnel state */
    if (hd_draw(o)) return 1;   /* NC4: an HD model replaces this car type */
    if (0) { }   /* car number in the ray structure (render_d3d12.c flags bits 8-15): a car receives the shadows of the others, not its own */
    float M[16]; if (!nr_view(M)) return 0;
    NrCam cc; if (!nr_cam_read(&cc)) return 0;
    /* the engine draws ONE of the 16 polygon orders of each part, picked by the view (838dc); the sign of the
     * camera offset is chosen from the data (the picked order whose polygons pass the back-face test best),
     * env S2NC3ORD = 1 / -1 forces it, 0 = every polygon (union of the orders) */
    static int ordm = 99, ordlock; static long st4[4];
    if (ordm == 99) { const char *e = getenv("S2NC3ORD"); ordm = e ? atoi(e) : 0; ordlock = 1; LOG("nc3: polygon orders %s (S2NC3ORD: 0 = every polygon, default; 1 / -1 = the order the engine picks, 2 = auto)", e ? e : "0"); if (ordm == 2) ordlock = 0; }
    int mode = ordm != 2 ? ordm : (st4[1] && st4[3] && (double)st4[2] / st4[3] > (double)st4[0] / st4[1]) ? -1 : 1;
    float camf[3] = { (float)cc.fpos[0], (float)cc.fpos[1], (float)cc.fpos[2] };
    uint64_t host_time_us(void); uint64_t tm0_ = host_time_us();
    int n = car_mesh(o, ct, 4096, camf, mode, ordlock ? 0 : st4); nc3_mesh_us += host_time_us() - tm0_; if (!n) return 0;
    int n0_dbg = n; float cen_dbg[3] = { 0, 0, 0 }; for (int i = 0; i < n; i++) for (int k = 0; k < 3; k++) cen_dbg[k] += ct[i].p[0][k] / n;
    if (!ordlock && st4[1] > 200000) { ordlock = 1; ordm = (double)st4[2] / st4[3] > (double)st4[0] / st4[1] ? -1 : 1;
        LOG("nc3: picked-order polygons passing the back-face test: d = camera - centre %.1f %%, centre - camera %.1f %% -> sign %d", 100.0 * st4[0] / st4[1], 100.0 * st4[2] / st4[3], ordm); }
    /* the game's back-face test (7c7b0): a polygon is drawn when (v0 - camera) . n >= 0, n = its stored
     * normal; env S2NC3CULL = 1 (default, as the game), -1 inverted, 0 off (both sides) */
    { static int cs = 2; if (cs == 2) { const char *e = getenv("S2NC3CULL"); cs = e ? atoi(e) : 1; LOG("nc3: back-face test %d (S2NC3CULL)", cs); }
      static long agree, total; int m = 0; nc3_nback = 0;
      for (int i = 0; i < n; i++) {
          const float *p = ct[i].p[0], *q = ct[i].p[1], *r = ct[i].p[2];
          float e1[3] = { q[0] - p[0], q[1] - p[1], q[2] - p[2] }, e2[3] = { r[0] - p[0], r[1] - p[1], r[2] - p[2] };
          float g[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
          if (total < 20000) { total++; if (g[0] * ct[i].n[0] + g[1] * ct[i].n[1] + g[2] * ct[i].n[2] > 0) agree++; if (total == 20000) LOG("nc3: stored normals agree with the winding normal on %.1f %% of %ld triangles", 100.0 * agree / total, total); }
          float d = (p[0] - cc.fpos[0]) * ct[i].n[0] + (p[1] - cc.fpos[1]) * ct[i].n[1] + (p[2] - cc.fpos[2]) * ct[i].n[2];
          if (cs && (cs > 0 ? d < 0 : d > 0)) { if (nc3_nback < 4096) nc3_back[nc3_nback++] = ct[i]; continue; }   /* back faces: not drawn, but put in the ray structure (shadow casters) after the passes */
          ct[m] = ct[i]; m++;
      }
      n = m; }
    { static int dbg = -1; static long calls; if (dbg < 0) dbg = getenv("S2NC3DBG2") != 0; if (dbg && calls++ % 61 == 0) { float dx = cen_dbg[0] - camf[0], dy = cen_dbg[1] - camf[1], dz = cen_dbg[2] - camf[2];
        LOG("nc3 dbg: car %08x model %u: %d triangles, %d front, %d back, centre-camera distance^2 %.0f", o, (unsigned)g32(o), n0_dbg, n, nc3_nback, dx * dx + dy * dy + dz * dz); } }   /* test: the invisible player car (map 6) */
    { static int logged; if (!logged) { long cntv[8][4] = { { 0 } }; for (int i = 0; i < n; i++) { int ty = ct[i].type, k = ty == 0x10 ? 0 : ty == 0x40 ? 1 : ty == 0x80 ? 2 : ty == 0xa0 ? 3 : ty == 0x100 ? 4 : ty == 0x120 ? 5 : 6; cntv[k][(ct[i].var >> 2) & 3]++; }
        logged = 1; LOG("nc3: first car, visible triangles by type / variant 0 4 8 C: 10h %ld %ld %ld %ld, 40h %ld %ld %ld %ld, 80h %ld %ld %ld %ld, A0h %ld %ld %ld %ld, 100h %ld %ld %ld %ld, 120h %ld %ld %ld %ld",
            cntv[0][0], cntv[0][1], cntv[0][2], cntv[0][3], cntv[1][0], cntv[1][1], cntv[1][2], cntv[1][3], cntv[2][0], cntv[2][1], cntv[2][2], cntv[2][3], cntv[3][0], cntv[3][1], cntv[3][2], cntv[3][3], cntv[4][0], cntv[4][1], cntv[4][2], cntv[4][3], cntv[5][0], cntv[5][1], cntv[5][2], cntv[5][3]); } }
    nc3_ngv = 0;   /* projected glass corners (front faces only, as the game draws) */
    for (int i = 0; i < n; i++) if (ct[i].type == 0xa0) for (int j = 0; j < 3 && nc3_ngv < 2048; j++) {
        const float *p = ct[i].p[j]; float X = M[0] * p[0] + M[1] * p[1] + M[2] * p[2] + M[3], Y = M[4] * p[0] + M[5] * p[1] + M[6] * p[2] + M[7], W = M[12] * p[0] + M[13] * p[1] + M[14] * p[2] + M[15];
        if (W >= NR_NEAR) { nc3_gv[nc3_ngv][0] = X / W; nc3_gv[nc3_ngv][1] = Y / W; nc3_gv[nc3_ngv][2] = W; nc3_ngv++; }
    }
    /* parts with a single polygon (rim faces) */
    int ppart[13] = { 0 }; for (int i = 0; i < n; i++) if (ct[i].part < 13) ppart[ct[i].part]++;
    for (int i = 0; i < n; i++) prim[i] = ct[i].part < 13 && ppart[ct[i].part] <= 2;
    /* tyres (user 2026-12-20, SUV: the wheels looked transparent): parts made only of untextured 80h polygons. They are
     * not the black inner shell (80h mixed into a body part, painted first without depth): opaque, with depth */
    uint8_t not80[13] = { 0 }; for (int i = 0; i < n; i++) if (ct[i].part < 13 && ct[i].type != 0x80) not80[ct[i].part] = 1;
    #define NC3_SHELLPOLY(i) (ct[i].type == 0x80 && (ct[i].part >= 13 || not80[ct[i].part]))
    RState b = tmpl[0];
    b.cc_func = 3; b.cc_fac = 8; b.cc_loc = 1; b.cc_oth = 1; b.cc_inv = 0;
    b.ac_func = 3; b.ac_fac = 8; b.ac_loc = 1; b.ac_oth = 1; b.ac_inv = 0;
    b.tc_rgb_func = 1; b.tc_rgb_fac = 0; b.tc_a_func = 1; b.tc_a_fac = 0; b.tc_rgb_inv = 0; b.tc_a_inv = 0;
    b.fog_mode = 0; b.cull = 0; b.alpha_test_func = 7; b.alpha_ref = 0; b.chroma_on = 0;
    b.depth_mode = 2; b.depth_func = 3; b.depth_mask = 1; b.depth_bias = 0; b.tex_fmt = 10;
    static int shell = -1; if (shell < 0) { const char *e = getenv("S2NC3SHELL"); shell = e ? atoi(e) : 1; }   /* 1: the black inner shell (80h) first, no depth write, as the game paints it (the body covers it, it shows only through the glass) */
    /* NC5 fill (2026-12-09): the body polygons do not all share their corners (T-junctions between parts / polygons), so 1-pixel
     * cracks showed the black inner shell painted under them (dashed dark lines along the window frames, also with the game's own
     * look). Step 1 = an underpaint: the opaque body polygons again, grown by S2NC3FILL game pixels (default 0 since the watertight repair of 2026-12-20, 0 = off), no depth
     * write, no ray structure, right after the shell: the cracks then show the body's own colour. */
    static float fillpx = -1; if (fillpx < 0) { const char *e = getenv("S2NC3FILL"); fillpx = e ? (float)atof(e) : 0.0f; if (fillpx < 0) fillpx = 0; LOG("nc3: crack fill under the body %.2f px (S2NC3FILL)", fillpx); }
    for (int step = 0; step < 4; step++) {
        int pass = step == 0 ? -1 : step == 3 ? 1 : 0, fillp = step == 1;
        if ((step == 0 && !shell) || (fillp && (fillpx <= 0 || nc3_dbg))) continue;
        nr3_tri_grow = fillp; nr3_grow_px = fillpx;
        if (pass == 1) {   /* glass between the opaque body (it hides the car's black inside behind it) and the painted panels (always over it) */
        if (nc3_glassmode == 2 && !nc3_dbg) {   /* glass after the body (the painted panels then blend the mask by their alpha): no colour, DXR mask 3 + reflective triangles (render_d3d12.c) */
            RState s = b; s.tex = -1; s.cc_oth = 0; s.ac_oth = 0; s.depth_mask = 0; s.blend_src = 4; s.blend_dst = 0;
            static const float blk[3] = { 0, 0, 0 };
            for (int i = 0; i < n; i++) if (ct[i].type == 0xa0) { if (nc3_nvb + 12 > 3 * 4096) { nr3_tri_glass = 1; nc3_flush(&s, 0); nr3_tri_glass = 0; } nc3_emit(M, (const float (*)[5])ct[i].p, blk); }
            nr3_tri_glass = 1; nc3_flush(&s, 0); nr3_tri_glass = 0;
        }
        if (nc3_glassmode == 3 && !nc3_dbg) {   /* opaque dark glass after the body, NO depth write: the painted panels (100h, on the same polygons but not exactly coplanar) always
                                                   lie over it; its depth is written after the passes. DXR mask 3 + reflective (render_d3d12.c) */
            static float gc[3] = { -1, 0, 0 };
            if (gc[0] < 0) { const char *e = getenv("S2NC3GLASSCOL"); unsigned v = 0x14181c; if (e) sscanf(e, "%x", &v); gc[0] = (float)(v >> 16 & 255); gc[1] = (float)(v >> 8 & 255); gc[2] = (float)(v & 255); }
            RState s = b; s.tex = -1; s.cc_oth = 0; s.ac_oth = 0; s.blend_src = 4; s.blend_dst = 0; s.depth_mask = 0;
            for (int i = 0; i < n; i++) if (ct[i].type == 0xa0) { if (nc3_nvb + 12 > 3 * 4096) { nr3_tri_glass = 2; nc3_flush(&s, 0); nr3_tri_glass = 0; } nc3_emit(M, (const float (*)[5])ct[i].p, gc); }
            nr3_tri_glass = 2; nc3_flush(&s, 0); nr3_tri_glass = 0;
        }
        }
        RState s = b; int cur_tex = -2, cur_type = -1, cur_prim = -1;
        for (int i = 0; i < n; i++) {
            int ty = ct[i].type, alpha = ty == 0x100 || ty == 0x120;
            if (pass < 0 ? !NC3_SHELLPOLY(i) : (alpha != pass || (pass == 0 && shell && NC3_SHELLPOLY(i)))) continue;
            if (fillp && (ty == 0x80 || prim[i])) continue;   /* fill: the painted body only (not the shell, not the rim faces) */
            if (ty == 0xa0) continue;      /* glass: the game draws it (mode 0, see nr3_tri), none (1), or mask only after the passes (2) */
            if (ct[i].tex != cur_tex || ty != cur_type || prim[i] != cur_prim || nc3_nvb + 12 > 3 * 4096) {
                nr3_tri_metal = cur_prim == 1; nc3_flush(&s, pass <= 0); nr3_tri_metal = 0;   /* NC5: rim faces (1-quad wheel parts) = chrome */
                s = b; cur_tex = ct[i].tex; cur_type = ty; cur_prim = prim[i];
                uint32_t key = 0;
                int keyed = ty == 0x40, h = ty == 0x80 ? -1 : nc3_tex(ct[i].tex, keyed, &key);
                s.tex = h;
                if (h < 0) { s.cc_oth = 0; s.ac_oth = 0; }          /* untextured (80h): vertex colour */
                if (keyed && h >= 0) { s.chroma_on = 1; s.chroma_rgb = key; }
                if (pass > 0) { s.blend_src = 1; s.blend_dst = 5; s.depth_mask = 0; } else { s.blend_src = 4; s.blend_dst = 0; if (pass < 0 || fillp) s.depth_mask = 0; }
                { static int bb = -1; if (bb < 0) { const char *e = getenv("S2NC3BLKBIAS"); bb = e ? atoi(e) : 0; }   /* (default 0 since the shell is painted first, S2NC3SHELL) the black inner shell (80h, ~100 polygons) pokes through the body along creases: the game paints the body over it, we draw the body this many units nearer */
                  s.depth_bias = (int16_t)((prim[i] ? 4 : 0) + (ty != 0x80 ? bb : 0)); }
                if (nc3_dbg) { s.tex = -1; s.cc_oth = 0; s.ac_oth = 0; s.chroma_on = 0; }   /* debug: flat colour by material type */
            }
            { static const float white[3] = { 255, 255, 255 }, blk[3] = { 0, 0, 0 }; float dc[3];
              if (nc3_dbg) { int c = ty == 0x10 ? 0xe0e0e0 : ty == 0x40 ? 0x30d030 : ty == 0x80 ? 0x404040 : ty == 0xa0 ? 0x3060ff : ty == 0x100 ? (ct[i].var == 0 ? 0xff3030 : ct[i].var == 4 ? 0xff9020 : ct[i].var == 8 ? 0x20e0e0 : 0x8020c0) : ty == 0x120 ? 0xff30ff : 0xffff00; dc[0] = (float)(c >> 16); dc[1] = (float)(c >> 8 & 255); dc[2] = (float)(c & 255); }
              nc3_emit(M, (const float (*)[5])ct[i].p, nc3_dbg ? dc : s.tex < 0 ? blk : white); }
        }
        nr3_tri_metal = cur_prim == 1; nc3_flush(&s, pass <= 0); nr3_tri_metal = 0;
        nr3_tri_grow = 0;
    }
    if (shell) {   /* the shell's depth only (no colour, no mask, not in the ray structure): what comes later stays behind it */
        RState s = b; s.blend_src = 4; s.blend_dst = 0; s.color_mask = 0; s.alpha_mask = 0; s.tex = -1; s.cc_oth = 0; s.ac_oth = 0;
        static const float blk[3] = { 0, 0, 0 };
        for (int i = 0; i < n; i++) if (NC3_SHELLPOLY(i)) { if (nc3_nvb + 12 > 3 * 4096) nc3_flush(&s, 0); nc3_emit(M, (const float (*)[5])ct[i].p, blk); }
        nc3_flush(&s, 0);
    }
    if (nc3_glassmode == 3 && !nc3_dbg) {   /* the dark glass depth only (no colour, no mask, not in the ray structure): what lies behind stays hidden */
        RState s = b; s.tex = -1; s.cc_oth = 0; s.ac_oth = 0; s.blend_src = 4; s.blend_dst = 0; s.color_mask = 0; s.alpha_mask = 0;
        static const float blk[3] = { 0, 0, 0 };
        for (int i = 0; i < n; i++) if (ct[i].type == 0xa0) { if (nc3_nvb + 12 > 3 * 4096) nc3_flush(&s, 0); nc3_emit(M, (const float (*)[5])ct[i].p, blk); }
        nc3_flush(&s, 0);
    }
    if (nr_shadow_live > 0 && nc3_nback && !nc3_dbg) {   /* back faces into the ray structure only (D3D12 DXR; nr_shadow_live is set only there): the car's
                                                       underside and far side cast their shadow too */
        /* with their texture and colour key, as drawn: the keyed rim faces (40h) of the wheels must not cast square shadows */
        RState s = b; int cur_tex = -2, cur_type = -1;
        static const float white[3] = { 255, 255, 255 }, blk[3] = { 0, 0, 0 };
        nr3_tri_rtonly = 1;
        for (int i = 0; i < nc3_nback; i++) {
            int ty = nc3_back[i].type;
            if (nc3_back[i].tex != cur_tex || ty != cur_type || nc3_nvb + 12 > 3 * 4096) {
                nc3_flush(&s, 1);
                s = b; s.blend_src = 4; s.blend_dst = 0; cur_tex = nc3_back[i].tex; cur_type = ty;
                uint32_t key = 0; int keyed = ty == 0x40, h = ty == 0x80 ? -1 : nc3_tex(nc3_back[i].tex, keyed, &key);
                s.tex = h;
                if (h < 0) { s.cc_oth = 0; s.ac_oth = 0; }
                if (keyed && h >= 0) { s.chroma_on = 1; s.chroma_rgb = key; }
            }
            nc3_emit(M, (const float (*)[5])nc3_back[i].p, s.tex < 0 ? blk : white);
        }
        nc3_flush(&s, 1); nr3_tri_rtonly = 0;
    }
    st_nc3_cars++;
    return 1;
}

/* the menu scene's cars (user 2026-12-20, garage cars popping in): the garage screens put their cars in the object slot
 * table [13dacc] (180 slots, ffffffff = free) only while the scene is drawn (7a740 -> 839ec culls them by distance /
 * box). Read during a car draw, once per frame: every car of the scene, drawn or not. */
static uint32_t mcar_obj[32]; static int mcar_n, mcar_ok[32]; static uint32_t mcar_frame, mcar_drawn_frame;
static void menu_cars_capture(void)
{
    if (mcar_frame == nc3_frame_no) return; mcar_frame = nc3_frame_no;
    uint32_t gl = va_to_lin_pub(0x13dacc), mt = (uint32_t)g32(va_to_lin_pub(0x154760)); int n = 0;
    for (int i = 0; i < 180; i++) { uint32_t w = (uint32_t)g32(gl + 4 * (uint32_t)i); if (!w) break; if (w == 0xffffffffu || (w & 0x40000000u) || !okl(w, 0x40)) continue;
        uint32_t mi = (uint32_t)g32(w); int parts = mi < 8192 && okl(mt + 4 * mi, 4) ? g32((uint32_t)g32(mt + 4 * mi) + 0x14) : 0;
        if (parts >= 4 && n < 32) mcar_obj[n++] = w; }
    { static int nl, lastn = -1; if (n != lastn && nl++ < 30) { char b2[300]; int l = 0; b2[0] = 0; for (int i = 0; i < n; i++) l += snprintf(b2 + l, sizeof b2 - l, " %08x:m%u", mcar_obj[i], (unsigned)g32(mcar_obj[i]));
        LOG("menu cars: %d in the scene's object table:%s", n, b2); } lastn = n; }
    int same = n == mcar_n; static uint32_t prev[32]; for (int i = 0; i < n && same; i++) same = prev[i] == mcar_obj[i];
    mcar_n = n; memcpy(prev, mcar_obj, sizeof prev);
    if (!same && n) menu_cars_preload();
}
/* every car of the menu scene, drawn natively right after the room, each frame, whether the game draws it or not
 * (user 2026-12-20: "les voitures pop encore": the game's 30-year-old visibility test decided). env S2MENUCARS=0 off. */
static void menu_scene_cars_draw(void)
{
    if (mcar_drawn_frame == nc3_frame_no) return; mcar_drawn_frame = nc3_frame_no;
    static int own = -1; if (own < 0) { const char *e = getenv("S2MENUCARS"); own = e ? atoi(e) : 1; }
    if (!own || !nc3_on || !have_tmpl[0]) return;
    menu_cars_capture();
    uint32_t sv_tag = nc3_cur_tag; int sv_car = nr3_cur_car, sv_drop = nc3_drop, sv_world = nr3_cur_world;
    for (int j = 0; j < mcar_n; j++) { nc3_cur_tag = mcar_obj[j]; nr3_cur_car = 1; nr3_cur_world = 0; mcar_ok[j] = nc3_draw_car(mcar_obj[j]); }
    nc3_cur_tag = sv_tag; nr3_cur_car = sv_car; nc3_drop = sv_drop; nr3_cur_world = sv_world;
}
void nr_obj_draw(CPU *c)               /* int FE at 0x84033, replaces sub eax,eax */
{
    c->eax = 0;
    {   /* probe (env S2NC3MENUPROBE): objects drawn outside a race (menus: the car viewer), with the camera */
        static int pr = -1; static uint32_t last_t; if (pr < 0) pr = getenv("S2NC3MENUPROBE") != 0;
        if (pr && !nr3_ready) { extern uint32_t host_ticks_ms(void); uint32_t t = host_ticks_ms();
            if (t - last_t > 700) { last_t = t; uint32_t o = (uint32_t)g32(c->edx + 0xd8); uint32_t ob = o & ~0x40000000u, mt = (uint32_t)g32(va_to_lin_pub(0x154760)), mi = okl(ob, 0x24) ? (uint32_t)g32(ob) : 0xffffffffu;
                int parts = mi < 8192 && okl(mt + 4 * mi, 4) ? g32((uint32_t)g32(mt + 4 * mi) + 0x14) : -1; NrCam cc; int okc = nr_cam_read(&cc);
                LOG("menu probe: obj %08x model %u parts %d flags %08x | cam %d pos %d %d %d fm %.3f %.3f %.3f / %.3f %.3f %.3f / %.3f %.3f %.3f scale %.3f",
                    o, mi, parts, okl(ob, 8) ? (unsigned)g32(ob + 4) : 0, okc, cc.fpos[0], cc.fpos[1], cc.fpos[2], cc.fm[0], cc.fm[1], cc.fm[2], cc.fm[3], cc.fm[4], cc.fm[5], cc.fm[6], cc.fm[7], cc.fm[8], cc.scale); } } }
    {   /* probe (env S2GARAGEPROBE): every distinct object drawn outside a race (garage geometry?) */
        static int gp = -1; if (gp < 0) gp = getenv("S2GARAGEPROBE") != 0;
        if (gp && !nr3_ready) { static uint32_t seen[512]; static int ns;
            uint32_t raw = (uint32_t)g32(c->edx + 0xd8), ob = raw & ~0x40000000u, mt = (uint32_t)g32(va_to_lin_pub(0x154760));
            uint32_t mi = okl(ob, 0x24) ? (uint32_t)g32(ob) : 0xffffffffu; int k = 0; while (k < ns && seen[k] != ob) k++;
            if (k == ns && ns < 512) { seen[ns++] = ob;
                int parts = mi < 8192 && okl(mt + 4 * mi, 4) ? g32((uint32_t)g32(mt + 4 * mi) + 0x14) : -1;
                LOG("garage probe: obj %08x tag %d model %u parts %d flags %08x pos %d %d %d", ob, (raw >> 30) & 1, mi, parts, okl(ob, 8) ? (unsigned)g32(ob + 4) : 0,
                    okl(ob, 0x14) ? (int)g32(ob + 8) : 0, okl(ob, 0x14) ? (int)g32(ob + 12) : 0, okl(ob, 0x14) ? (int)g32(ob + 16) : 0); } } }
    if (!nr3_ready) {   /* menus (user 2026-12-20 "applique le nouveau render aux menus"): the car viewer's cars natively, no world.
                           env S2NC3MENU=0: the game's own cars there */
        static int menu = -1; if (menu < 0) { const char *e = getenv("S2NC3MENU"); menu = e ? atoi(e) : 1; }
        nr3_cur_world = 0; nr3_cur_car = 0; nc3_cur_tag = 0; nc3_drop = 0; nc3_menu_obj = 0;
        uint32_t raw = (uint32_t)g32(c->edx + 0xd8), o = raw & ~0x40000000u;
        {   static int ge = -1; if (ge < 0) { const char *e = getenv("S2GARAGE"); ge = e ? atoi(e) : 1; }
            if (ge && !(raw & 0x40000000u) && okl(o, 0x40) && !(g32(o + 4) & 0x8000)) {   /* G1: an untagged object (garage wall, barrel...) */
                int k = 0; while (k < gframe_n && gframe_obj[k] != o) k++;
                if (k == gframe_n && gframe_n < 256) { gframe_obj[gframe_n++] = o;
                    if (gframe_n == 4 && nr3_garage) { float M[16]; int ok = nr_view(M); if (ok) nr3_static_frame(M);   /* this frame's world -> ray camera transform */
                        static int lg; if (!lg++) LOG("nr3: menu scene on screen, ray transform %s", ok ? "set" : "NOT set (no camera)"); } } } }
        if (!menu || !nc3_on) return;
        if (!(raw & 0x40000000u) || !okl(o, 0x40)) return;
        uint32_t mt = (uint32_t)g32(va_to_lin_pub(0x154760)), mi = (uint32_t)g32(o);
        int parts = mi < 8192 && okl(mt + 4 * mi, 4) ? g32((uint32_t)g32(mt + 4 * mi) + 0x14) : 0;
        if ((g32(o + 4) & 0x8000) || parts < 4 || model_flat_quad(mi)) return;
        if (!have_tmpl[0]) return;   /* (the first opaque menu triangle gives it, see nr3_tri) */
        nr3_cur_car = 1; nc3_cur_tag = o; nc3_menu_obj = o;
        {   /* probe S2SCENEPROBE: the object list being drawn ([7d5ac], 839ec) while a menu car is drawn */
            static int pr = -1; static uint32_t last; if (pr < 0) pr = getenv("S2SCENEPROBE") != 0;
            extern uint32_t host_ticks_ms(void); uint32_t t = host_ticks_ms();
            if (pr && t - last > 1500) { last = t; uint32_t ol = (uint32_t)g32(va_to_lin_pub(0x7d5ac)); char w2[700]; int l2 = 0; w2[0] = 0;
                if (okl(ol, 4)) for (int i = 0; i < 40; i++) { uint32_t w = (uint32_t)g32(ol + 4 * (uint32_t)i); if (!w) break; uint32_t ob = w & ~0x40000000u;
                    l2 += snprintf(w2 + l2, sizeof w2 - l2, " %08x", w); if (okl(ob, 0x14) && !(w & 0x40000000u)) l2 += snprintf(w2 + l2, sizeof w2 - l2, ":m%u", (unsigned)g32(ob)); }
                LOG("scene probe: drawing car %08x model %u, list [7d5ac] %08x (13dacc = %08x):%s", o, (unsigned)g32(o), ol, va_to_lin_pub(0x13dacc), w2); } }
        {   /* debug S2CARTIME=1: time of each menu car draw over 2 ms, and the first draw of each car object */
            static int tm = -1; if (tm < 0) tm = getenv("S2CARTIME") != 0;
            uint64_t host_time_us(void); uint64_t t0 = tm ? host_time_us() : 0;
            nc3_drop = nc3_draw_car(o);
            if (mi < 8192 && !pl_model[mi]) car_preload_queue(mi);
            if (tm) { uint64_t dt = host_time_us() - t0; static uint32_t seen[64]; int k, fresh = 1;
                for (k = 0; k < 64; k++) if (seen[k] == o) { fresh = 0; break; }
                if (fresh) { static int nx; seen[nx++ & 63] = o; }
                if (fresh || dt > 2000) { extern unsigned world_tex_gen; extern long world_sig_calls, world_decodes; LOG("car time: object %08x model %u %s %.2f ms (mesh %.2f, textures %.2f in %ld calls, hd loads %.2f in %ld; texture generation %u, signatures %ld, decodes %ld)", o, mi, fresh ? "first draw" : "draw", dt / 1000.0, nc3_mesh_us / 1000.0, nc3_tex_us / 1000.0, nc3_tex_calls, nc3_hd_us / 1000.0, nc3_hd_looks, world_tex_gen, world_sig_calls, world_decodes); world_sig_calls = world_decodes = 0; }
                nc3_hd_us = nc3_tex_us = nc3_mesh_us = 0; nc3_tex_calls = nc3_hd_looks = 0; } }
        return;
    }
    uint32_t o = (uint32_t)g32(c->edx + 0xd8) & ~0x40000000u;
    nr3_cur_world = rng_has(o) && !excl_has(o); nr3_cur_car = !rng_has(o);
    if (nr3_cur_world) mw_seen_cur = 1;
    { static int t = -1; if (t < 0) { const char *e = getenv("S2MENUSPECDROP"); t = e && atoi(e); }   /* test: menu world special objects (glows) hidden */
      if (t && nr3_menu_world && rng_has(o) && excl_has(o)) nr3_cur_world = 1; }
    if (nc1_env > 0 && nr3_cur_car) nc1_seen(o);
    if (nr3_cur_car) nc2_snap((uint32_t)g32(c->edx + 0xd8));
    nc3_cur_tag = nr3_cur_car && ((uint32_t)g32(c->edx + 0xd8) & 0x40000000u) ? o : 0;
    nc3_drop = 0;
    { static int pr = -1; if (pr < 0) pr = getenv("S2MENUOTHERLOG") != 0;   /* debug: what else the game draws in a menu room */
      if (pr && nr3_menu_world && nr3_cur_car) { static uint32_t seen[64]; static int ns; int k = 0; while (k < ns && seen[k] != o) k++;
        if (k == ns && ns < 64) { seen[ns++] = o; uint32_t mt = (uint32_t)g32(va_to_lin_pub(0x154760)), mi = (uint32_t)g32(o);
            LOG("menu other: object %08x model %u flags %08x parts %d flat %d tag %d pos %d %d %d", o, mi, (unsigned)g32(o + 4), mi < 8192 ? (int)g32((uint32_t)g32(mt + 4 * mi) + 0x14) : -1, model_flat_quad(mi),
                ((uint32_t)g32(c->edx + 0xd8) & 0x40000000u) != 0, (int)g32(o + 8), (int)g32(o + 12), (int)g32(o + 16)); } } }
    if (nr_shadow_live > 0 && nc3_on && model_flat_quad((uint32_t)g32(o))) { nc3_cur_tag = o; nc3_drop = 1; nc3_ngv = 0; st_nc3_shadow++; return; }   /* ray-traced car shadows on: the game's flat shadow quad (model 711) is dropped */
    if (nc3_cur_tag) {   /* cars only: camera-facing objects (flag 8000h: smoke puffs) and models of < 4 parts stay the game's */
        uint32_t mt = (uint32_t)g32(va_to_lin_pub(0x154760)), mi = (uint32_t)g32(o);
        int parts = mi < 8192 ? g32((uint32_t)g32(mt + 4 * mi) + 0x14) : 0;
        if ((g32(o + 4) & 0x8000) || parts < 4) nc3_cur_tag = 0;
    }
    if (nc3_cur_tag) cam_note_car(o);   /* look around: orbit centre */
    if (nc3_cur_tag && nr3_menu_world) menu_cars_capture();
    if (nc3_on && nr3_on && nc3_cur_tag && have_tmpl[0]) {
        if (!nr3_drawn && NR3_WORLD_SHOWN) { nr3_drawn = 1; nr3_draw_world(); nr3_native = 1; if (nr3_menu_world) menu_scene_cars_draw(); }   /* the world first: blended car parts must lie over it */
        static int own = -1; if (own < 0) { const char *e = getenv("S2MENUCARS"); own = e ? atoi(e) : 1; }
        int k = 0; while (k < mcar_n && mcar_obj[k] != o) k++;
        if (own && nr3_menu_world && NR3_WORLD_SHOWN && k < mcar_n) { menu_scene_cars_draw(); nc3_cur_tag = o; nc3_drop = mcar_ok[k]; }   /* drawn with the room already */
        else nc3_drop = nc3_draw_car(o);
    }
}

static void nr3_unload(void)
{
    for (int i = 0; i < 0xc00; i++) if (tex_handle[i] >= 0) { render->texture_destroy(tex_handle[i]); tex_handle[i] = -1; }
    { void flat_free_pub(void); flat_free_pub(); }
    for (int i = 0; i < 0xc00; i++) { if (nc3_hd_tried[i] && nc3_hd_handle[i] >= 0) render->texture_destroy(nc3_hd_handle[i]); nc3_hd_tried[i] = 0; nc3_hd_handle[i] = -1; }   /* HD car textures: texture numbers change per track */
    { extern int nr3_static_built; if (nr3_static_built) { int dxr_static_world(const float *, const void *, int, int); dxr_static_world(0, 0, 0, 0); nr3_static_built = 0; } }   /* SK4b: the static world goes with the track */
    nr3_ready = 0; nr3_garage = 0; scene_n = 0; scene_dirty = 0;
}
static void nr3_static_frame(const float M[16]);   /* G1: a small world in the menus (championship / time attack garage) */
static void nr3_static_build(void);
/* the world's materials: texture of each (nr3 texture handles, made once per game texture id) */
/* menu worlds: the game loads a screen's texture pages after the world exists (user 2026-12-20: a pink rectangle and a
 * dark smear on the garage wall = the previous screen's picture at that texture number). Every 10 frames the textures
 * of the world are compared with the game's records; a changed one is decoded again. */
/* flat (type 80h) world materials: a 1x1 texture of the polygon's RGB565 colour (worlddump.c mat_find), one per colour */
int world_mat_flat(int mi);
static int flat_h[256]; static uint16_t flat_c[256]; static int nflat;
static uint32_t flat_argb(int c) { return 0xff000000u | (uint32_t)((c >> 11 & 31) << 3) << 16 | (uint32_t)((c >> 5 & 63) << 2) << 8 | (uint32_t)((c & 31) << 3); }
static int flat_tex(int c)
{
    for (int i = 0; i < nflat; i++) if (flat_c[i] == c) return flat_h[i];
    if (nflat >= 256) return -1;
    uint32_t px = flat_argb(c); int h = render->texture_create(1, 1, &px);
    flat_c[nflat] = (uint16_t)c; flat_h[nflat] = h; nflat++; return h;
}
static void flat_free(void) { for (int i = 0; i < nflat; i++) if (flat_h[i] >= 0) render->texture_destroy(flat_h[i]); nflat = 0; }
void flat_free_pub(void) { flat_free(); }
/* animated world materials (frame lists on the race time, worlddump.c world_mat_anim_id): the frame the game shows now.
 * Water, signs, screens; before, the native world kept the first frame. env S2NR3ANIM=0: off. */
int world_mat_anim_id(int mi);
static int *anim_cur; static int anim_n_for = -1;
static void nr3_mats_animate(void)
{
    static int on = -1; if (on < 0) { const char *e = getenv("S2NR3ANIM"); on = e ? atoi(e) : 1; } if (!on || !mat_tex) return;
    if (anim_n_for != nmat3) { free(anim_cur); anim_cur = malloc(sizeof *anim_cur * (size_t)(nmat3 + 1)); for (int m = 0; m <= nmat3; m++) anim_cur[m] = -3; anim_n_for = nmat3;
        int na = 0; for (int m = 0; m < nmat3; m++) if (world_mat_anim_id(m) >= 0) na++; LOG("nr3: %d animated materials (S2NR3ANIM)", na); }
    for (int m = 0; m < nmat3; m++) {
        if (anim_cur[m] == -1) continue;
        int id = world_mat_anim_id(m); if (id < 0) { anim_cur[m] = -1; continue; }
        if (id == anim_cur[m] || id >= 0xc00) continue;
        int keyed = mat_type[m] == 0x40, w, h; uint32_t key; const uint8_t *px = world_tex_rgba(id, keyed, &w, &h, &key);
        if (!px) continue;
        if (tex_handle[id] < 0) {
            uint32_t *argb = malloc(sizeof *argb * (size_t)(w * h));
            for (int i = 0; i < w * h; i++) argb[i] = (uint32_t)px[4 * i + 3] << 24 | (uint32_t)px[4 * i] << 16 | (uint32_t)px[4 * i + 1] << 8 | px[4 * i + 2];
            tex_handle[id] = render->texture_create(w, h, argb); free(argb);
        }
        mat_tex[m] = tex_handle[id]; mat_key[m] = key; anim_cur[m] = id;
    }
}
static void nr3_mats_refresh(void)
{
    static unsigned fr; if (++fr % 10) return;
    int world_tex_stale(int); extern unsigned world_tex_gen; int n = 0;
    for (int m = 0; m < nmat3; m++) { int type = 0, id = -1; world_mat_info(m, &type, &id); if (world_tex_stale(id)) n++; }
    if (!n) return;
    world_tex_gen++;
    int nt = 0;
    for (int m = 0; m < nmat3; m++) {
        int type = 0, id = -1; world_mat_info(m, &type, &id);
        if (id < 0 || id >= 0xc00) continue;
        int keyed = type == 0x40, w, h; uint32_t key; const uint8_t *px = world_tex_rgba(id, keyed, &w, &h, &key);
        if (!px) { mat_tex[m] = -1; continue; }
        tex_cache_check(id, px, w, h);
        mat_key[m] = key;
        if (tex_handle[id] < 0) {
            uint32_t *argb = malloc(sizeof *argb * (size_t)(w * h));
            for (int i = 0; i < w * h; i++) argb[i] = (uint32_t)px[4 * i + 3] << 24 | (uint32_t)px[4 * i] << 16 | (uint32_t)px[4 * i + 1] << 8 | px[4 * i + 2];
            tex_handle[id] = render->texture_create(w, h, argb); free(argb); nt++;
        }
        mat_tex[m] = tex_handle[id];
    }
    { extern int nr3_static_built; if (nr3_static_built) { int dxr_static_world(const float *, const void *, int, int); dxr_static_world(0, 0, 0, 0); nr3_static_built = 0; } }   /* rays see the new pictures */
    LOG("nr3: menu world: %d textures changed in the game, %d pictures made again", n, nt);
}
static void nr3_mats_load(int *ntex, int *nbad)
{
    nmat3 = world_mat_count();
    anim_n_for = -1;
    free(mat_tex); free(mat_type); free(mat_key); free(mat_inside);
    mat_inside = malloc((size_t)nmat3 + 1); memset(mat_inside, 1, (size_t)nmat3 + 1);
    mat_tex = malloc(sizeof *mat_tex * (size_t)(nmat3 + 1)); mat_type = malloc(sizeof *mat_type * (size_t)(nmat3 + 1)); mat_key = malloc(sizeof *mat_key * (size_t)(nmat3 + 1));
    for (int m = 0; m < nmat3; m++) {
        int type = 0, id = -1; world_mat_info(m, &type, &id);
        mat_type[m] = type; mat_tex[m] = -1; mat_key[m] = 0;
        { int fc = world_mat_flat(m); if (fc >= 0) { mat_tex[m] = flat_tex(fc); continue; } }
        if (id < 0 || id >= 0xc00) { (*nbad)++; continue; }
        int keyed = type == 0x40, w, h; uint32_t key;
        const uint8_t *px = world_tex_rgba(id, keyed, &w, &h, &key);
        if (!px) { (*nbad)++; continue; }
        tex_cache_check(id, px, w, h);
        mat_key[m] = key;
        if (tex_handle[id] < 0) {
            uint32_t *argb = malloc(sizeof *argb * (size_t)(w * h));
            for (int i = 0; i < w * h; i++) argb[i] = (uint32_t)px[4 * i + 3] << 24 | (uint32_t)px[4 * i] << 16 | (uint32_t)px[4 * i + 1] << 8 | px[4 * i + 2];
            tex_handle[id] = render->texture_create(w, h, argb); free(argb); (*ntex)++;
        }
        mat_tex[m] = tex_handle[id];
        { static int dm = -1; if (dm < 0) { const char *e = getenv("S2MENUMATLOG"); dm = e ? atoi(e) : 0; }   /* debug: menu world materials + their pictures (2: race worlds too) */
          if (dm && (nrng < 64 || dm == 2)) { void world_tex_bmp(int, const char *, uint32_t *); char pth[300]; uint32_t inf[4] = { 0 };
            snprintf(pth, sizeof pth, "mm\\w%d_m%03d_t%04d.bmp", nrng, m, id); world_tex_bmp(id, pth, inf);
            LOG("menu world material %d: type %x texture %d %dx%d", m, type, id, w, h);
            snprintf(pth, sizeof pth, "mm\\w%d_r%03d_t%04d.bmp", nrng, m, id);
            FILE *f = fopen(pth, "wb"); if (f) { uint8_t hd[54] = { 'B', 'M' }; uint32_t sz = 54 + (uint32_t)(w * h * 4), v;
                memcpy(hd + 2, &sz, 4); v = 54; memcpy(hd + 10, &v, 4); v = 40; memcpy(hd + 14, &v, 4); memcpy(hd + 18, &w, 4); int nh = -h; memcpy(hd + 22, &nh, 4); hd[26] = 1; hd[28] = 32;
                fwrite(hd, 1, 54, f); for (int i = 0; i < w * h; i++) { uint8_t q[4] = { px[4 * i + 2], px[4 * i + 1], px[4 * i], px[4 * i + 3] }; if (!q[3]) { q[0] = 0; q[1] = 255; q[2] = 0; } fwrite(q, 1, 4, f); } fclose(f); } } }
    }
}
/* G1 (user 2026-12-20: "les fenêtres devraient refléter le garage en 3d"): the championship / time attack garage is
 * made of placed objects the game draws (untagged: walls, ceiling, barrels), not of the world grid. Every untagged
 * object drawn in the menus joins the scene (kept while out of view; a frame whose objects are mostly new starts a
 * new scene); on growth worlddump.c scene_decode rebuilds the triangles and they go into the ray-traced static
 * world. env S2GARAGE=0: off. */

static void nr3_scene_build(void)
{
    int scene_decode(const uint32_t *, int);
    long n = scene_decode(scene_obj, scene_n); if (n <= 0) return;
    { extern int nr3_static_built; if (nr3_static_built) { int dxr_static_world(const float *, const void *, int, int); dxr_static_world(0, 0, 0, 0); nr3_static_built = 0; } }
    /* the scene's own textures (not the per-id caches the cars share and refresh): made here, destroyed with the scene */
    static int scene_tex[1024], scene_ntex;
    for (int i = 0; i < scene_ntex; i++) render->texture_destroy(scene_tex[i]); scene_ntex = 0;
    nmat3 = world_mat_count();
    free(mat_tex); free(mat_type); free(mat_key); free(mat_inside);
    mat_inside = malloc((size_t)nmat3 + 1); memset(mat_inside, 1, (size_t)nmat3 + 1);
    mat_tex = malloc(sizeof *mat_tex * (size_t)(nmat3 + 1)); mat_type = malloc(sizeof *mat_type * (size_t)(nmat3 + 1)); mat_key = malloc(sizeof *mat_key * (size_t)(nmat3 + 1));
    int ntex = 0;
    for (int m = 0; m < nmat3; m++) {
        int type = 0, id = -1; world_mat_info(m, &type, &id);
        mat_type[m] = type; mat_tex[m] = -1; mat_key[m] = 0;
        { int fc = world_mat_flat(m); if (fc >= 0 && scene_ntex < 1024) { uint32_t px = flat_argb(fc); int hnd = render->texture_create(1, 1, &px); if (hnd >= 0) { scene_tex[scene_ntex++] = hnd; mat_tex[m] = hnd; } continue; } }
        if (id < 0 || id >= 0xc00 || scene_ntex >= 1024) continue;
        int keyed = type == 0x40, w, h; uint32_t key; const uint8_t *px = world_tex_rgba(id, keyed, &w, &h, &key);
        if (!px) continue;
        mat_key[m] = key;
        uint32_t *argb = malloc(sizeof *argb * (size_t)(w * h));
        for (int i = 0; i < w * h; i++) argb[i] = (uint32_t)px[4 * i + 3] << 24 | (uint32_t)px[4 * i] << 16 | (uint32_t)px[4 * i + 1] << 8 | px[4 * i + 2];
        int hnd = render->texture_create(w, h, argb); free(argb);
        if (hnd >= 0) { scene_tex[scene_ntex++] = hnd; mat_tex[m] = hnd; ntex++; }
        { static int dmp = -1; if (dmp < 0) dmp = getenv("S2SCENEDUMP") != 0;   /* debug: the scene's textures as shot_dir\scene_tex_<id>.bmp */
          if (dmp) { extern char shot_dir[]; void world_tex_bmp(int, const char *, uint32_t *); char pth[600]; uint32_t inf[4] = { 0 };
            snprintf(pth, sizeof pth, "%s\\scene_tex_%04d.bmp", shot_dir, id); world_tex_bmp(id, pth, inf);
            extern uint8_t *lin_ptr_pub(uint32_t); LOG("scene tex: material %d type %x texture %d %dx%d fmt %u lod %u asp %u data %08x (%p)", m, type, id, w, h, inf[0], inf[1], inf[2], inf[3], (void *)LIN(inf[3])); } }
    }
    ntri3 = n; nr3_garage = 1;
    nobj3 = world_obj_count(); free(ospec); ospec = calloc((size_t)nobj3 + 1, sizeof *ospec);   /* no special objects */
    nr3_static_build();
    LOG("nr3: menu scene for the ray tracing: %d objects, %ld triangles, %d materials (%d new textures) (S2GARAGE)", scene_n, n, nmat3, ntex);
}
/* car textures loaded ahead in the menus (model_tex_list): when a car is first drawn, the textures of the models around
 * it (a team's cars are consecutive models) are queued and loaded within a time budget per frame. env S2CARPRELOAD=0 off. */
static int pl_ids[4096]; static uint8_t pl_key[4096]; static int pl_n, pl_pos;
static int hq_id[1024]; static uint8_t hq_key[1024], hq_in[0xc00]; static int hq_n;
static void car_preload_queue(uint32_t mi) { (void)mi; }
/* every texture of the scene's cars (all parts, levels, frames) loaded at once when the set of cars changes (garage entry,
 * hidden by the screen change) instead of one by one as the camera passes them. env S2CARPRELOAD=0 off. */
static void menu_cars_preload(void)
{
    static int on = -1; if (on < 0) { const char *e = getenv("S2CARPRELOAD"); on = e ? atoi(e) : 1; } if (!on) return;
    int model_tex_list(uint32_t, int *, uint8_t *, int); uint64_t host_time_us(void); uint64_t t0 = host_time_us(); int tot = 0; nc3_hd_us = nc3_hd_alpha_us = nc3_hd_create_us = 0;
    for (int j = 0; j < mcar_n; j++) { int k = model_tex_list(mcar_obj[j], pl_ids, pl_key, 4096); tot += k;
        for (int i = 0; i < k; i++) { uint32_t key; nc3_tex(pl_ids[i], pl_key[i], &key); } }
    LOG("car preload: %d textures of %d cars loaded in %.1f ms (HD files read %.1f ms, alpha %.1f ms, GPU textures %.1f ms)", tot, mcar_n, (host_time_us() - t0) / 1000.0, nc3_hd_us / 1000.0, nc3_hd_alpha_us / 1000.0, nc3_hd_create_us / 1000.0);
}
static int hd_defer_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("S2CARHDLATE"); on = e ? atoi(e) : 1; } return on && nr3_menu_world && nr3_ready; }
static void hd_queue_add(int id, int keyed) { if (id < 0 || id >= 0xc00 || hq_in[id] || hq_n >= 1024) return; hq_in[id] = 1; hq_id[hq_n] = id; hq_key[hq_n] = (uint8_t)keyed; hq_n++; }
static void hd_queue_step(void)   /* once per frame: HD car pictures within 3 ms */
{
    if (!hq_n) return;
    uint64_t host_time_us(void); uint64_t t0 = host_time_us(); int done = 0;
    while (hq_n && host_time_us() - t0 < 3000) {
        int id = hq_id[--hq_n], keyed = hq_key[hq_n]; hq_in[id] = 0;
        if (nc3_hd_tried[id]) continue;
        int w, h; uint32_t key; const uint8_t *px = world_tex_rgba(id, keyed, &w, &h, &key); if (!px) continue;
        nc3_tex_hd(id, px, w, h, key); done++; }
    if (!hq_n) LOG("car HD pictures: queue done");
}
static void car_preload_step(void)
{
    if (pl_pos >= pl_n) return;
    uint64_t host_time_us(void); uint64_t t0 = host_time_us(); int done = 0;
    while (pl_pos < pl_n && host_time_us() - t0 < 3000) { uint32_t key; nc3_tex(pl_ids[pl_pos], pl_key[pl_pos], &key); pl_pos++; done++; }
    if (pl_pos >= pl_n) LOG("car preload: queue done");
}
static void scene_frame_end(void)   /* once per frame (nr_sky_dxr) */
{
    car_preload_step();
    {   /* probe S2SCENEPROBE=1 (menus): the game's scene tables, every 2 s: cell gather (7bf5c: [7bb80] [7bb84] [7c2e0]),
         * world table [133710], model table [154760], object list [7d5ac] (zero-ended, tagged words skipped: 839ec) */
        static int pr = -1; static uint32_t last; if (pr < 0) pr = getenv("S2SCENEPROBE") != 0;
        extern uint32_t host_ticks_ms(void); uint32_t t = host_ticks_ms();
        if (pr && t - last > 2000) { last = t;
            uint32_t ol = (uint32_t)g32(va_to_lin_pub(0x7d5ac)); int no = 0, nt = 0; char buf[400]; int bl = 0; buf[0] = 0;
            if (ol != 0xffffffffu && okl(ol, 4)) for (int i = 0; i < 400; i++) { uint32_t w = (uint32_t)g32(ol + 4 * (uint32_t)i); if (!w) break;
                if (w & 0x40000000u) { nt++; continue; } no++; if (bl < 360 && okl(w, 0x14)) bl += snprintf(buf + bl, sizeof buf - bl, " %x:m%u", w, (unsigned)g32(w)); }
            LOG("scene probe: cells [7bb80] %08x [7bb84] %08x [7c2e0] %08x [7c2dc] %08x | world [133710] %08x models [154760] %08x | objects [7d5ac] %08x: %d (+%d tagged words)%s",
                (unsigned)g32(va_to_lin_pub(0x7bb80)), (unsigned)g32(va_to_lin_pub(0x7bb84)), (unsigned)g32(va_to_lin_pub(0x7c2e0)), (unsigned)g32(va_to_lin_pub(0x7c2dc)),
                (unsigned)g32(va_to_lin_pub(0x133710)), (unsigned)g32(va_to_lin_pub(0x154760)), ol, no, nt, buf);
            char w1[300]; int l1 = 0; w1[0] = 0; if (okl(ol, 64)) for (int i = 0; i < 12; i++) l1 += snprintf(w1 + l1, sizeof w1 - l1, " %08x", (unsigned)g32(ol + 4 * (uint32_t)i));
            uint32_t gl = va_to_lin_pub(0x13dacc); char w2[600]; int l2 = 0; w2[0] = 0;
            for (int i = 0; i < 4096 && l2 < 540; i++) { uint32_t w = (uint32_t)g32(gl + 4 * (uint32_t)i); if (!w) { l2 += snprintf(w2 + l2, sizeof w2 - l2, " end@%d", i); break; } if (w == 0xffffffffu) continue; uint32_t ob = w & ~0x40000000u;
                l2 += snprintf(w2 + l2, sizeof w2 - l2, " [%d]", i);
                l2 += snprintf(w2 + l2, sizeof w2 - l2, " %08x%s", w, okl(ob, 0x14) ? "" : "?"); if (okl(ob, 0x14) && !(w & 0x40000000u)) l2 += snprintf(w2 + l2, sizeof w2 - l2, ":m%u", (unsigned)g32(ob)); }
            LOG("scene probe: [7d5ac] words%s | list 13dacc (lin %08x):%s", w1, gl, w2); } }
    if (gframe_n >= 4) {
        int known = 0; for (int i = 0; i < gframe_n; i++) for (int k = 0; k < scene_n; k++) if (scene_obj[k] == gframe_obj[i]) { known++; break; }
        if (known * 2 < gframe_n) { scene_n = 0; }   /* another scene */
        for (int i = 0; i < gframe_n; i++) { int k = 0; while (k < scene_n && scene_obj[k] != gframe_obj[i]) k++; if (k == scene_n && scene_n < 512) { scene_obj[scene_n++] = gframe_obj[i]; scene_dirty = 1; } }
    }
    garage_seen = gframe_n >= 4; gframe_n = 0;
    if (scene_wait > 0) scene_wait--;
    if (scene_dirty && !scene_wait && !nr3_ready) { scene_dirty = 0; scene_wait = 15; nr3_scene_build(); }
}
static void nr3_load(void)
{
    world_decode(0);
    const uint32_t (*r)[2]; nrng = world_obj_ranges(&r);
    /* menu worlds (user 2026-12-20 "garage entirely native"): each garage / the options room is a small world of its own
     * (10 cell lists, own world and model tables): decoded whole and drawn natively like a track, independent of the
     * game's per-frame culling (cars popping in, holes in the far walls). env S2MENUWORLD=0: menus as before (< 64 lists
     * = not drawn natively). */
    static int mw = -1; if (mw < 0) { const char *e = getenv("S2MENUWORLD"); mw = e ? atoi(e) : 1; }
    if (nrng < (mw && !sim_in_race() ? 1 : 64)) { static int last = -1; if (nrng != last) LOG("nr3: world with %d cell lists: not a track, not drawn", nrng); last = nrng; return; }
    nr3_menu_world = nrng < 64;
    nr3_unload();
    free(rng); rng = malloc(sizeof *rng * (size_t)nrng); memcpy(rng, r, sizeof *rng * (size_t)nrng);
    for (int i = 1; i < nrng; i++) { uint32_t a = rng[i][0], b = rng[i][1]; int j = i - 1; while (j >= 0 && rng[j][0] > a) { rng[j + 1][0] = rng[j][0]; rng[j + 1][1] = rng[j][1]; j--; } rng[j + 1][0] = a; rng[j + 1][1] = b; }
    int ntex = 0, nbad = 0; nr3_mats_load(&ntex, &nbad);
    ntri3 = world_tri_count();
    free(order); free(tnorm);
    order = malloc(sizeof *order * (size_t)(ntri3 + 1)); tnorm = malloc(sizeof *tnorm * (size_t)(ntri3 + 1));
    long *cnt = calloc((size_t)nmat3 + 1, sizeof *cnt), up = 0, down = 0;
    for (long t = 0; t < ntri3; t++) cnt[world_tri_mat(t)]++;
    for (int m = 0, s = 0; m < nmat3; m++) { long k = cnt[m]; cnt[m] = s; s += (int)k; }
    for (long t = 0; t < ntri3; t++) {
        order[cnt[world_tri_mat(t)]++] = t;
        for (int j = 0; j < 3; j++) { const float *q = world_tri_vert5(t, j); if (q[3] < -0.002f || q[3] > 1.002f || q[4] < -0.002f || q[4] > 1.002f) mat_inside[world_tri_mat(t)] = 0; }
        const float *a = world_tri_vert5(t, 0), *b = world_tri_vert5(t, 1), *c = world_tri_vert5(t, 2);
        float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
        tnorm[t][0] = n[0]; tnorm[t][1] = n[1]; tnorm[t][2] = n[2];
        float l2 = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
        if (n[1] * n[1] > 0.8f * l2) { if (n[1] > 0) up++; else down++; }
    }
    { const char *e = getenv("S2NR3UVLOG"); if (e && atoi(e)) {   /* debug: uv range per material + its picture size */
        float (*mm)[4] = malloc(sizeof *mm * (size_t)(nmat3 + 1)); for (int m = 0; m <= nmat3; m++) { mm[m][0] = mm[m][1] = 1e9f; mm[m][2] = mm[m][3] = -1e9f; }
        for (long t = 0; t < ntri3; t++) { int m = world_tri_mat(t); for (int j = 0; j < 3; j++) { const float *q = world_tri_vert5(t, j);
            if (q[3] < mm[m][0]) mm[m][0] = q[3]; if (q[4] < mm[m][1]) mm[m][1] = q[4]; if (q[3] > mm[m][2]) mm[m][2] = q[3]; if (q[4] > mm[m][3]) mm[m][3] = q[4]; } }
        for (int m = 0; m < nmat3; m++) { int type = 0, id = -1, w = 0, h = 0; uint32_t key; world_mat_info(m, &type, &id); if (id >= 0) world_tex_rgba(id, type == 0x40, &w, &h, &key);
            LOG("uvlog: mat %d type %x tex %d %dx%d u %.3f..%.3f v %.3f..%.3f", m, type, id, w, h, mm[m][0], mm[m][2], mm[m][1], mm[m][3]); }
        free(mm); } }
    free(cnt);
    { int ni = 0; for (int m = 0; m < nmat3; m++) ni += mat_inside[m]; if (nr3_clamp < 0) { const char *e = getenv("S2NR3CLAMP"); nr3_clamp = e ? atoi(e) : 1; }
      LOG("nr3: %d of %d materials stay inside their texture: %s", ni, nmat3, nr3_clamp ? "drawn with CLAMP (no edge lines)" : "WRAP as the game (S2NR3CLAMP=0)"); }
    front_sign = up >= down ? 1 : -1;
    objs_load();
    for (int k = 0; k < 2; k++) have_tmpl[k] = 0;
    nr3_ready = 1;
    LOG("nr3: world ready: %ld triangles, %d materials, %d textures made (%d without), %d object ranges, %d objects (left to the game: %d special models, %d special materials); horizontal triangles up %ld / down %ld -> front sign %d",
        ntri3, nmat3, ntex, nbad, nrng, nobj3, nspec[1], nspec[2], up, down, front_sign);
}

/* frame end (glide swap) */
static void nr3_frame(void)
{
    if (nr3_env < 0) {
        const char *e = getenv("S2NR3"); nr3_env = e && atoi(e) != 0; nr3_on = nr3_env;
        e = getenv("S2NR3FAR"); far_env = e ? (float)atof(e) : -1;
        e = getenv("S2NR3BIAS"); if (e) nr3_bias = atoi(e) < 0 ? 0 : atoi(e) > 30000 ? 30000 : atoi(e);
        e = getenv("S2NR4VIEW"); if (e && atof(e) > 0.1) nr4_k = (float)atof(e);
        e = getenv("S2NR4EXT"); if (e) { nr4_ext = atoi(e); if (nr4_ext < -1) nr4_ext = -1; if (nr4_ext > 32) nr4_ext = 32; }   /* -1 = whole track */
        for (int i = 0; i < 0xc00; i++) tex_handle[i] = -1;
        if (nr3_on) LOG("nr3: hybrid frame on (S2NR3), far %s, NR4 view x%.2f (S2NR4VIEW), lists of %d cells around (S2NR4EXT), depth buffer %s", far_env < 0 ? "as the game" : getenv("S2NR3FAR"), nr4_k, nr4_ext,
                        getenv("S2ZBUF") && atoi(getenv("S2ZBUF")) ? "S2ZBUF on (not needed any more: the game's 3D triangles then also write depth, car glitches)" : "native only, game triangles test it");
    }
    if (nr3_toggle) { nr3_toggle = 0; if (nr3_env) { nr3_on ^= 1; LOG("nr3: native world %s", nr3_on ? "on" : "off"); } }
    if (!nr3_env) return;
    uint32_t tab = (uint32_t)g32(va_to_lin_pub(0x133710)), m = (uint32_t)g32(va_to_lin_pub(0x154760));
    if (tab != nr3_tab || m != nr3_mtab) { nr3_tab = tab; nr3_mtab = m; nr3_wait = sim_in_race() ? 50 : 6; if (nr3_ready) { nr3_unload(); LOG("nr3: world changed"); } }   /* menus: a small world, taken over within a few frames (user: the swap from the game's picture showed) */
    if (nr3_wait > 0 && --nr3_wait == 0 && okl(tab, 1024) && okl(m, 4)) nr3_load();
    if (!nr3_ready && nr3_wait == 0) nr3_wait = sim_in_race() ? 100 : 20;      /* not loaded (no grid yet, or not a track): try again later */
    if (nr3_ready) objs_check();
    if (nc3_env < 0) { const char *e = getenv("S2NC3"); nc3_env = e && atoi(e) != 0; nc3_on = nc3_env;
        e = getenv("S2REFLTEX"); if (e) { unsigned v; if (sscanf(e, "%x", &v) == 1) nc3_glass = v; }
        e = getenv("S2NC3GLASS"); nc3_glassmode = e ? atoi(e) : 0; if (nc3_glassmode < 0 || nc3_glassmode > 3) nc3_glassmode = 0;
        nc3_glass_kept = nc3_glassmode == 0; nc3_glass_rt = nc3_glassmode >= 2; nc3_glass_dark = nc3_glassmode == 3;   /* game glass found by geometry (projected A0h polygons), or by texture hash where the backend gives one */
        if (nc3_env) LOG("nc3: car glass mode %d, %s (S2NC3GLASS, End cycles)", nc3_glassmode, nc3_glass_name[nc3_glassmode]);
        if (nc3_env) LOG("nc3: native cars on (S2NC3, Home toggles), game glass recognised by screen position or texture %08x", nc3_glass); }
    if (nr_shadow_live > 0) nr_shadow_live--;
    nc3_frame_no++;
    if (nc3_toggle) { nc3_toggle = 0; nc3_on ^= 1; LOG("nc3: native cars %s", nc3_on ? "on" : "off"); }
    if (nc3_glass_next) { nc3_glass_next = 0; nc3_glassmode = (nc3_glassmode + 1) % 4; nc3_glass_kept = nc3_glassmode == 0; nc3_glass_rt = nc3_glassmode >= 2; nc3_glass_dark = nc3_glassmode == 3; LOG("nc3: car glass mode %d, %s", nc3_glassmode, nc3_glass_name[nc3_glassmode]); }
    if (nc3_ab) {   /* remote "nc3ab": shot with native cars, then the same moment with the game's (3 frames apart) */
        extern volatile int shot_request; int k = nc3_ab++;
        if (k == 1) { nc3_on = 1; shot_request = 1; } else if (k == 4) nc3_on = 0; else if (k == 7) shot_request = 1; else if (k == 10) { nc3_on = 1; nc3_dbg = 1; } else if (k == 11) shot_request = 1;
        else if (k == 14) { nc3_dbg = 0; nc3_ab = 0; LOG("nc3: A/B shots taken (native, game, native coloured by material type)"); }
    }
    if (nc3_on && nr3_ready && ++st_nc3_frames % 500 == 0) {
        LOG("nc3: %ld frames: per frame %.1f cars drawn natively, %ld native triangles, %ld game car triangles dropped, %.1f game glass triangles kept, %.1f game shadows hidden", st_nc3_frames, st_nc3_cars / 500.0, st_nc3_tris / 500, st_nc3_drop / 500, st_nc3_glass / 500.0, st_nc3_shadow / 500.0);
        st_nc3_cars = st_nc3_tris = st_nc3_drop = st_nc3_glass = st_nc3_shadow = 0;
    }
    if (nc1_env < 0) { const char *e = getenv("S2NC1"); nc1_env = e && atoi(e) != 0; if (nc1_env) LOG("nc1: car probe on"); }
    if (nr3_ready && nc1_env > 0) nc1_frame();
    if (!nr3_on) { nr3_cur_world = 0; nr3_cur_car = 0; return; }
    for (int k = 0; k < 2; k++) if (cn[k]) { for (int j = 0; j < 3; j++) ccol[k][j] = (float)(csum[k][j] / cn[k]); csum[k][0] = csum[k][1] = csum[k][2] = 0; cn[k] = 0; }
    maxw_prev = maxw_cur; maxw_cur = 0; nr3_drawn = 0; nr3_native = 0; nr3_cur_world = 0; nr3_cur_car = 0; mw_seen_prev = mw_seen_cur; mw_seen_cur = 0;
    hd_queue_step();
    if (nr3_ready && ++st_frames % 500 == 0) {
        LOG("nr3: %ld frames: per frame %ld native triangles drawn, %ld culled, %ld outside the visible cells, %ld game world triangles dropped; visible cells %s%d (%d lists), far plane %d, game farthest w %.0f",
            st_frames, st_drawn / 500, st_culled / 500, st_hidden / 500, st_drop / 500, vis_all ? "all, " : "", vis_ncells, vis_lists, (int)far_now, maxw_prev);
        st_drawn = st_culled = st_drop = st_hidden = 0;
    }
}


/* ---- NR4, visibility (2026-12-05). The game draws the cells on the designers' list of the camera
 * cell (cell +10h list of keys z << 16 | x, count +24h; no list = every cell in its search box),
 * each object up to the far plane. The native world does the same by cell (each triangle keeps
 * its cell), with two knobs:
 *   env S2NR4EXT=N  (0..8, default 0): merge the lists of the cells within N cells around the
 *       camera cell (what the track shows from nearby places; as S2VISEXT, but native, so no
 *       engine limit). Drawing every cell instead makes scenery float over the void outside the
 *       corridor (Screamer Rally finding), so the designers' lists stay the base.
 *   env S2NR4VIEW=k (default 1): native distance = k x the far plane in force (patches.c
 *       far_now, which already includes the port's view distance); the game's fog curve is
 *       stretched by the same factor (and by the view distance when fog-follow is on, as glide.c
 *       does for the game's own triangles), so the world still fades out at the new far end.
 * S2NR3FAR=N still overrides the distance (N units, 0 = no limit). */
extern int32_t far_now; extern float view_scale_now; extern int fog_follow_on;
int world_tri_cell(long i);
static uint8_t visbits[65536 / 8]; static uint32_t vis_key = 0xffffffffu, vis_tab;
static void nr4_vis(const NrCam *c)
{
    if (nr4_ext < 0) { vis_all = 1; vis_ncells = 0; vis_lists = 0; vis_key = 0xffffffffu; return; }   /* whole track: every cell */
    uint32_t tab = (uint32_t)g32(va_to_lin_pub(0x133710));
    int cx = (c->fpos[0] + 0x100000) >> 13, cz = (c->fpos[2] + 0x100000) >> 13;
    if (cx < 0 || cx > 255 || cz < 0 || cz > 255) { vis_all = 1; return; }
    uint32_t key = (uint32_t)cz << 8 | (uint32_t)cx;
    if (key == vis_key && tab == vis_tab) return;
    vis_key = key; vis_tab = tab;
    memset(visbits, 0, sizeof visbits); vis_all = 0; vis_ncells = 0; vis_lists = 0;
    for (int dz = -nr4_ext; dz <= nr4_ext; dz++) for (int dx = -nr4_ext; dx <= nr4_ext; dx++) {
        int zz = cz + dz, xx = cx + dx;
        if (zz < 0 || zz > 255 || xx < 0 || xx > 255) continue;
        uint32_t row = (uint32_t)g32(tab + 4u * (uint32_t)zz); if (row == 0xffffffffu || !okl(row, 1024)) continue;
        uint32_t ent = (uint32_t)g32(row + 4u * (uint32_t)xx); if (ent == 0xffffffffu || !okl(ent, 0x28)) { if (!dz && !dx) vis_all = 1; continue; }
        int32_t cnt = g32(ent + 0x24); uint32_t lst = (uint32_t)g32(ent + 0x10);
        if (cnt <= 0 || cnt > 65536 || !okl(lst, 4u * (uint32_t)cnt)) { if (!dz && !dx) vis_all = 1; continue; }
        vis_lists++;
        for (int32_t i = 0; i < cnt; i++) { uint32_t k = (uint32_t)g32(lst + 4u * (uint32_t)i), kz = k >> 16, kx = k & 0xffff;
            if (kz < 256 && kx < 256) { uint32_t b = kz << 8 | kx; if (!(visbits[b >> 3] & (1u << (b & 7)))) { visbits[b >> 3] |= (uint8_t)(1u << (b & 7)); vis_ncells++; } } }
    }
}
static int nr4_cell_on(int cell) { return vis_all || (visbits[cell >> 3] >> (cell & 7) & 1); }

#ifndef NR_NEAR
#define NR_NEAR 64.0f
#endif
static RVertex vbuf[16384 + 16]; static int nvb;
int nr3_submitting;
/* world crack fill (user 2026-12-20: thin lines between triangles where the sky shows: T-junctions of the track
 * polygons): after each material, its triangles again grown by S2NR3GROW game pixels (default half the Insert menu's
 * polygon growth), no depth write, not in the ray structure: the cracks take the neighbour's colour, the rest is the
 * same texel again (depth test less-or-equal). */
static float nr3_world_grow_px(void)
{
    static int env = -2; static float ev; if (env == -2) { const char *e = getenv("S2NR3GROW"); env = e != NULL; ev = e ? (float)atof(e) : 0; }
    return env ? ev : 0.0f;   /* default off: the world is made watertight at decode (world_weld, 2026-12-20) */
}
static void nr3_flush(const RState *s)
{
    if (nvb) {
        nr3_submitting = 1; render->triangles(s, vbuf, nvb);
        float g = nr3_world_grow_px();
        if (g > 0 && s->blend_src == 4 && s->blend_dst == 0) { RState f = *s; f.depth_mask = 0; nr3_tri_grow = 1; nr3_grow_px = g; render->triangles(&f, vbuf, nvb); nr3_tri_grow = 0; }
        nr3_submitting = 0;
    }
    nvb = 0;
}   /* the D3D12 backend marks these pixels "native world" in the DXR mask */
/* SK4 world shadow casters out of view (2026-12-07): the ray structure holds only what the frame draws, so a tree behind
 * the camera or a wall seen from its back cast no shadow. World triangles within S2SHADOWRANGE units (default 9000) of
 * the camera that the frame does not draw (back faces, hidden cells, behind the camera, off screen) go into the ray
 * structure only (nr3_tri_rtonly; behind the camera with w < 0, render_d3d12.c dxr_capture accepts it for these). */
extern int nr_shadow_cars;
static RVertex rbuf[3 * 8192]; static int nrb; static long st_rtextra;
static float rt_range = -1;
static void nr3_rt_flush(const RState *s) { if (nrb) { nr3_submitting = 1; nr3_tri_rtonly = 1; render->triangles(s, rbuf, nrb); nr3_tri_rtonly = 0; nr3_submitting = 0; } nrb = 0; }
static void nr3_rt_extra(const RState *s, long t, const float M[16], const NrCam *c)
{
    if (nr_shadow_cars || nr_shadow_live <= 0) return;
    { int dxr_static_on(void); if (dxr_static_on()) return; }   /* SK4b: the static world already holds every caster */
    const float *p0 = world_tri_vert5(t, 0);
    float dx = p0[0] - c->fpos[0], dy = p0[1] - c->fpos[1], dz = p0[2] - c->fpos[2];
    if (dx * dx + dy * dy + dz * dz > rt_range * rt_range) return;
    RVertex rv[3];
    for (int j = 0; j < 3; j++) {
        const float *p = world_tri_vert5(t, j);
        float X = M[0] * p[0] + M[1] * p[1] + M[2] * p[2] + M[3], Y = M[4] * p[0] + M[5] * p[1] + M[6] * p[2] + M[7], W = M[12] * p[0] + M[13] * p[1] + M[14] * p[2] + M[15];
        if (W > -1 && W < 1) return;                                   /* through the camera plane: skipped (tiny) */
        float oow = 1.0f / W;
        rv[j].x = X * oow; rv[j].y = Y * oow; rv[j].oow = oow; rv[j].ooz = 0; rv[j].r = rv[j].g = rv[j].b = 255; rv[j].a = 255;
        rv[j].sow = p[3] * oow; rv[j].tow = p[4] * oow;
    }
    if (nrb + 3 > 3 * 8192) nr3_rt_flush(s);
    rbuf[nrb++] = rv[0]; rbuf[nrb++] = rv[1]; rbuf[nrb++] = rv[2]; st_rtextra++;
}
/* SK4b static world (2026-12-08): every world triangle of the track (except the game-drawn special objects), in world
 * space, into a BLAS of its own (render_d3d12.c dxr_static_world), once per track, at the first world draw. Each frame
 * nr_static_xform gives the world -> ray-camera transform (from the frame's nr_view: camera x = (X - cx W) / f,
 * y = (Y / ys - cy W) / f, z = W, the inverse of render_d3d12.c dxr_capture). env S2STATICWORLD=0 turns it off. */
typedef struct { int32_t tex; uint32_t flags, chroma; float tol, uv[6]; uint32_t color, atest, nrm; } S2RtMat;   /* = render_d3d12.c RtMat (nrm: NC5 car normals, 0 here) */
int nr3_static_built; static float st_A[12]; static int st_A_ok;
static void nr3_static_build(void)
{
    static int env = -1; if (env < 0) { const char *e = getenv("S2STATICWORLD"); env = e ? atoi(e) : 1; }
    nr3_static_built = 1; uint64_t t0 = host_time_us();
    if (!env) return;
    long n = 0; for (long t = 0; t < ntri3; t++) { int mi = world_tri_mat(t); if (mat_tex[mi] >= 0 && !ospec[world_tri_obj(t)]) n++; }
    if (!n) return;
    float *v = malloc(sizeof(float) * 9 * (size_t)n); S2RtMat *m = malloc(sizeof *m * (size_t)n);
    if (!v || !m) { free(v); free(m); return; }
    int n0 = 0, n1 = 0;
    for (int pass = 0; pass < 2; pass++)                                 /* opaque first, then the colour-keyed (geometry 1) */
        for (long t = 0; t < ntri3; t++) {
            int mi = world_tri_mat(t); if (mat_tex[mi] < 0 || ospec[world_tri_obj(t)]) continue;
            int keyed = mat_type[mi] == 0x40; if (keyed != pass) continue;
            long k = n0 + n1; S2RtMat *q = &m[k]; memset(q, 0, sizeof *q);
            for (int j = 0; j < 3; j++) { const float *p = world_tri_vert5(t, j); v[9 * k + 3 * j] = p[0]; v[9 * k + 3 * j + 1] = p[1]; v[9 * k + 3 * j + 2] = p[2]; q->uv[2 * j] = p[3]; q->uv[2 * j + 1] = p[4]; }
            q->tex = mat_tex[mi]; q->flags = keyed ? 1u : 0u; q->chroma = mat_key[mi]; q->tol = 12.5f / 255.0f; q->color = 0xffffff; q->atest = 7;
            if (pass) n1++; else n0++;
        }
    if (getenv("S2STATICDBG")) {   /* test: the largest static triangles (map 6: shadow everywhere) */
        long top[8] = { -1, -1, -1, -1, -1, -1, -1, -1 }; double ta[8] = { 0 };
        for (long k = 0; k < n0 + n1; k++) { const float *p = &v[9 * k];
            double e1[3] = { p[3] - p[0], p[4] - p[1], p[5] - p[2] }, e2[3] = { p[6] - p[0], p[7] - p[1], p[8] - p[2] };
            double cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0], a = cx * cx + cy * cy + cz * cz;
            for (int i = 0; i < 8; i++) if (a > ta[i]) { for (int j = 7; j > i; j--) { ta[j] = ta[j - 1]; top[j] = top[j - 1]; } ta[i] = a; top[i] = k; break; } }
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
        for (long k = 0; k < 3 * (n0 + n1); k++) for (int c = 0; c < 3; c++) { float x = v[3 * k + c]; if (x < lo[c]) lo[c] = x; if (x > hi[c]) hi[c] = x; }
        LOG("static dbg: extent %.0f..%.0f, %.0f..%.0f, %.0f..%.0f", lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
        for (int i = 0; i < 8 && top[i] >= 0; i++) { const float *p = &v[9 * top[i]];
            LOG("static dbg: #%d tri %ld area %.0f tex %d flags %u | %.0f %.0f %.0f | %.0f %.0f %.0f | %.0f %.0f %.0f", i, top[i], sqrt(ta[i]) / 2, m[top[i]].tex, m[top[i]].flags, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8]); }
    }
    int dxr_static_world(const float *, const void *, int, int);
    if (dxr_static_world(v, m, n0, n1)) LOG("nr3: static world for the ray tracing: %d triangles (%d colour-keyed), %.1f ms", n0 + n1, n1, (double)(host_time_us() - t0) / 1000.0);
    free(v); free(m);
}
int nr_static_xform(float A[12]) { if (!st_A_ok) return 0; memcpy(A, st_A, sizeof st_A); if (!nr3_ready) st_A_ok = 0; return 1; }   /* menus (G1 garage): only for a frame that drew the garage */
static void nr3_static_frame(const float M[16])
{
    static const float CX = 319.0f, CY = 260.0f, F = 256.0f, YS = 1.2f;
    for (int c = 0; c < 4; c++) {
        st_A[c] = (M[c] - CX * M[12 + c]) / F;
        st_A[4 + c] = (M[4 + c] / YS - CY * M[12 + c]) / F;
        st_A[8 + c] = M[12 + c];
    }
    st_A_ok = 1;
}
static int pick_on = -1, pick_n; static float pick_x, pick_y, pick_z = 1e30f, pick_allz[8]; static long pick_t = -1, pick_all[8];
static void pick_report(void)
{
    { static int done; const char *e = getenv("S2TEXDUMPID"); if (e && !done && nr3_menu_world) { done = 1; void world_tex_bmp(int, const char *, uint32_t *); char pth[300]; uint32_t inf[4];
        for (const char *q = e; *q; ) { int id = atoi(q); snprintf(pth, sizeof pth, "mm\\id%04d.bmp", id); world_tex_bmp(id, pth, inf);
            while (*q && *q != ',') q++; if (*q) q++; } } }
    if (pick_on < 0) { const char *e = getenv("S2PICK"); pick_on = e && sscanf(e, "%f,%f", &pick_x, &pick_y) == 2; }
    if (!pick_on) return;
    static uint32_t last; extern uint32_t host_ticks_ms(void); uint32_t tm = host_ticks_ms();
    if (pick_t >= 0 && tm - last > 100) { last = tm; int mi = world_tri_mat(pick_t), o = world_tri_obj(pick_t), ty = 0, id = -1; world_mat_info(mi, &ty, &id);
        const float *p0 = world_tri_vert5(pick_t, 0), *p1 = world_tri_vert5(pick_t, 1), *p2 = world_tri_vert5(pick_t, 2);
        LOG("pick %.0f,%.0f: triangle %ld object %d (%08x, model %u, flags %08x) material %d type %x texture %d z %.0f | %.0f %.0f %.0f uv %.2f %.2f / %.0f %.0f %.0f uv %.2f %.2f / %.0f %.0f %.0f uv %.2f %.2f",
            pick_x, pick_y, pick_t, o, oaddr[o], (unsigned)g32(oaddr[o]), (unsigned)g32(oaddr[o] + 4), mi, ty, id, pick_z, p0[0], p0[1], p0[2], p0[3], p0[4], p1[0], p1[1], p1[2], p1[3], p1[4], p2[0], p2[1], p2[2], p2[3], p2[4]); }
    if (pick_n && tm - last < 5) { char b[700]; int bl = 0; b[0] = 0;
        for (int i = 0; i < pick_n && bl < 640; i++) { int mi = world_tri_mat(pick_all[i]), ty = 0, id = -1; world_mat_info(mi, &ty, &id); int o = world_tri_obj(pick_all[i]);
            bl += snprintf(b + bl, sizeof b - bl, " [t%ld o%d m%u mat%d ty%x tex%d z%.0f]", pick_all[i], o, (unsigned)g32(oaddr[o]), mi, ty, id, pick_allz[i]); }
        LOG("pick all:%s", b); }
    pick_z = 1e30f; pick_t = -1; pick_n = 0;
}
static void menu_obj_probe(void)   /* debug S2MENUOBJPROBE: the screen's object list [7d5ac] against the menu world's objects */
{
    static int on = -1; if (on < 0) on = getenv("S2MENUOBJPROBE") != 0; if (!on) return;
    static uint32_t last; extern uint32_t host_ticks_ms(void); uint32_t tm = host_ticks_ms(); if (tm - last < 1500) return; last = tm;
    uint32_t ol = (uint32_t)g32(va_to_lin_pub(0x7d5ac)); int nl = 0, nm = 0; static uint32_t lw[512];
    if (ol != 0xffffffffu && okl(ol, 4)) for (int i = 0; i < 2000 && nl < 512; i++) { uint32_t w = (uint32_t)g32(ol + 4 * (uint32_t)i); if (!w) break; if (w & 0x40000000u) continue; lw[nl++] = w; }
    static uint8_t inl[8192]; memset(inl, 0, sizeof inl);
    for (int o = 0; o < nobj3 && o < 8192; o++) for (int k = 0; k < nl; k++) if (lw[k] == oaddr[o]) { inl[o] = 1; nm++; break; }
    char b[600]; int bl = 0; b[0] = 0; static uint8_t seen[8192];
    for (long t = 0; t < ntri3 && bl < 540; t++) { int mi = world_tri_mat(t), o = world_tri_obj(t); if (mi >= 30 && mi <= 53 && o < 8192 && !seen[o]) { seen[o] = 1; bl += snprintf(b + bl, sizeof b - bl, " o%d(%x,m%d,%s)", o, oaddr[o], mi, inl[o] ? "in" : "out"); } }
    memset(seen, 0, sizeof seen);
    {   /* union of every cell's visible-cell list */
        static uint8_t U[8192]; memset(U, 0, sizeof U); uint32_t tab = (uint32_t)g32(va_to_lin_pub(0x133710)); int ncell = 0, nlist = 0;
        char cb[400]; int cl = 0; cb[0] = 0;
        for (int zz = 0; zz < 256; zz++) { uint32_t row = (uint32_t)g32(tab + 4u * (uint32_t)zz); if (row == 0xffffffffu || !okl(row, 1024)) continue;
            for (int xx = 0; xx < 256; xx++) { uint32_t ent = (uint32_t)g32(row + 4u * (uint32_t)xx); if (ent == 0xffffffffu || !okl(ent, 0x28)) continue; ncell++;
                int32_t cnt = g32(ent + 0x24); uint32_t lst = (uint32_t)g32(ent + 0x10); if (cnt <= 0 || cnt > 65536 || !okl(lst, 4u * (uint32_t)cnt)) continue; nlist++;
                if (cl < 360) cl += snprintf(cb + cl, sizeof cb - cl, " %d,%d:%d", zz, xx, cnt);
                for (int32_t i = 0; i < cnt; i++) { uint32_t k = (uint32_t)g32(lst + 4u * (uint32_t)i), kz = k >> 16, kx = k & 0xffff; if (kz < 256 && kx < 256) { uint32_t bb = kz << 8 | kx; U[bb >> 3] |= (uint8_t)(1u << (bb & 7)); } } } }
        char ob[600]; int ol2 = 0; ob[0] = 0; static uint8_t sc[8192];
        for (long t = 0; t < ntri3 && ol2 < 560; t++) { int o = world_tri_obj(t), ce = world_tri_cell(t); if (o < 8192 && !sc[o]) { sc[o] = 1; ol2 += snprintf(ob + ol2, sizeof ob - ol2, " o%d:%d,%d%s", o, ce >> 8, ce & 255, (U[ce >> 3] >> (ce & 7) & 1) ? "" : "!"); } }
        memset(sc, 0, sizeof sc);
        LOG("menu obj probe: %d cells, %d with lists:%s | objects (cell, ! = in no list):%s", ncell, nlist, cb, ob); }
    for (int mm = 30; mm <= 31; mm++) { float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f, y0 = 1e9f, y1 = -1e9f; int nt = 0;
        for (long t = 0; t < ntri3; t++) if (world_tri_mat(t) == mm) { nt++; for (int j = 0; j < 3; j++) { const float *p = world_tri_vert5(t, j);
            if (p[3] < u0) u0 = p[3]; if (p[3] > u1) u1 = p[3]; if (p[4] < v0) v0 = p[4]; if (p[4] > v1) v1 = p[4]; if (p[1] < y0) y0 = p[1]; if (p[1] > y1) y1 = p[1]; } }
        LOG("menu obj probe: material %d: %d triangles, u %.3f..%.3f v %.3f..%.3f y %.0f..%.0f", mm, nt, u0, u1, v0, v1, y0, y1); }
    LOG("menu obj probe: list [7d5ac] %08x: %d objects, %d of %d world objects in it; pink/face objects:%s", ol, nl, nm, nobj3, b);
}
static void nr3_draw_world(void)
{
    float M[16]; NrCam c;
    if (!nr_view(M) || !nr_cam_read(&c)) return;
    if (!nr3_static_built) nr3_static_build();
    nr3_static_frame(M);   /* SK4b: this frame's world -> ray camera transform */
    if (rt_range < 0) { const char *e = getenv("S2SHADOWRANGE"); rt_range = e ? (float)atof(e) : 9000.0f; LOG("shadows: world casters out of view within %.0f units (S2SHADOWRANGE)", rt_range); }
    sky_frame_reset();   /* SK2: the dome was drawn at the game's first sky quad (sky_quad) */
    nr4_vis(&c);
    nr3_mats_animate();
    if (nr3_menu_world) { menu_obj_probe(); nr3_mats_refresh();
        /* the game never clears the screen in its rooms (4 clears in 10 s): through a window (keyed wall texels) the old
         * picture of an earlier screen stayed (user 2026-12-20: "fenêtres sur les murs au fond", a pink rectangle). The
         * native room starts on a dark exterior. env S2MENUCLEAR=0: as the game. */
        static int mc = -1; if (mc < 0) { const char *e = getenv("S2MENUCLEAR"); mc = e ? atoi(e) : 1; }
        if (mc && have_tmpl[0]) render->clear(0xff0c0e10u, 0xffff, 1, 0, &tmpl[0]); }
    pick_report();
    float farw = far_env == 0 ? 1e30f : far_env > 0 ? far_env : (float)-far_now * nr4_k;
    float fogs = (fog_follow_on && view_scale_now > 1.01f ? view_scale_now : 1.0f) * nr4_k;
    for (long i = 0; i < ntri3;) {
        int mi = world_tri_mat(order[i]);
        long e = i; while (e < ntri3 && world_tri_mat(order[e]) == mi) e++;
        int k = mat_type[mi] == 0x40 ? 1 : 0;
        if (mat_tex[mi] < 0) { i = e; continue; }
        RState s = tmpl[0];
        s.tex = mat_tex[mi]; s.tex_fmt = 10; s.cull = 0;
        { static int alt = -1; static unsigned fr; static long lastt; if (alt < 0) { const char *e = getenv("S2NR3CLAMPALT"); alt = e && atoi(e); }   /* test: CLAMP on odd frames only */
          if (i == 0 && alt) fr++;
          if (nr3_clamp > 0 && mat_inside[mi] && (!alt || (fr & 1))) { s.clamp_s = 1; s.clamp_t = 1; } (void)lastt; }
        s.depth_mode = 2; s.depth_func = 3; s.depth_mask = 1; s.depth_bias = 0;
        s.chroma_on = (uint8_t)k; if (k) s.chroma_rgb = mat_key[mi];
        int fog = (s.fog_mode & 3) == 1;
        int white = ccol[k][0] + ccol[k][1] + ccol[k][2] < 24;   /* the game's world combine ignores vertex colour (0 0 0): white, so ray-traced hits see the texture */
        for (; i < e; i++) {
            long t = order[i];
            if (ospec[world_tri_obj(t)]) continue;
            if (!nr4_cell_on(world_tri_cell(t))) { st_hidden++; nr3_rt_extra(&s, t, M, &c); continue; }
            const float *p0 = world_tri_vert5(t, 0);
            float dot = tnorm[t][0] * (c.fpos[0] - p0[0]) + tnorm[t][1] * (c.fpos[1] - p0[1]) + tnorm[t][2] * (c.fpos[2] - p0[2]);
            { static int nc = -1; if (nc < 0) nc = getenv("S2NR3NOCULL") != 0;   /* test: back faces drawn too */
              if (dot * front_sign <= 0 && !nc) { st_culled++; nr3_rt_extra(&s, t, M, &c); continue; } }
            float P[3][6]; int nin = 0, allfar = 1;
            for (int j = 0; j < 3; j++) {
                const float *p = world_tri_vert5(t, j);
                for (int r = 0; r < 3; r++) { int q = r == 2 ? 3 : r; P[j][r] = M[4 * q] * p[0] + M[4 * q + 1] * p[1] + M[4 * q + 2] * p[2] + M[4 * q + 3]; }
                P[j][3] = p[3]; P[j][4] = p[4];
                if (P[j][2] >= NR_NEAR) nin++;
                if (P[j][2] < farw) allfar = 0;
            }
            if (!nin || allfar) { if (!nin) nr3_rt_extra(&s, t, M, &c); continue; }
            if (nin == 3 && pick_on) {   /* debug S2PICK=x,y: the nearest drawn world triangle under a screen point */
                float ax = P[0][0] / P[0][2], ay = P[0][1] / P[0][2], bx = P[1][0] / P[1][2], by = P[1][1] / P[1][2], cx2 = P[2][0] / P[2][2], cy2 = P[2][1] / P[2][2];
                float d1 = (pick_x - bx) * (ay - by) - (ax - bx) * (pick_y - by), d2 = (pick_x - cx2) * (by - cy2) - (bx - cx2) * (pick_y - cy2), d3 = (pick_x - ax) * (cy2 - ay) - (cx2 - ax) * (pick_y - ay);
                int neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0; float zz = (P[0][2] + P[1][2] + P[2][2]) / 3;
                if (!(neg && pos) && pick_n < 8) { pick_all[pick_n] = t; pick_allz[pick_n++] = zz; }
                if (!(neg && pos) && zz < pick_z) { pick_z = zz; pick_t = t; } }
            if (nin == 3) {
                int ox = 0, oX = 0, oy = 0, oY = 0;
                for (int j = 0; j < 3; j++) { float x = P[j][0] / P[j][2], y = P[j][1] / P[j][2]; ox += x < 0; oX += x > 640; oy += y < 0; oY += y > 480; }
                if (ox == 3 || oX == 3 || oy == 3 || oY == 3) { nr3_rt_extra(&s, t, M, &c); continue; }
            }
            /* clip against w >= NR_NEAR (X, Y, W, u, v are linear in clip space) */
            float Q[4][5]; int nq = 0;
            for (int j = 0; j < 3; j++) {
                const float *a = P[j], *b = P[(j + 1) % 3];
                int ain = a[2] >= NR_NEAR, bin = b[2] >= NR_NEAR;
                if (ain) { memcpy(Q[nq], a, sizeof Q[0]); nq++; }
                if (ain != bin) { float f = (NR_NEAR - a[2]) / (b[2] - a[2]); for (int r = 0; r < 5; r++) Q[nq][r] = a[r] + f * (b[r] - a[r]); nq++; }
            }
            RVertex rv[4];
            for (int j = 0; j < nq; j++) {
                float w = Q[j][2], oow = 1.0f / w;
                rv[j].x = Q[j][0] * oow; rv[j].y = Q[j][1] * oow; rv[j].oow = oow; rv[j].ooz = 0;
                if (white) { rv[j].r = rv[j].g = rv[j].b = 255; } else { rv[j].r = ccol[k][0]; rv[j].g = ccol[k][1]; rv[j].b = ccol[k][2]; }
                float a = fog ? glide_fog_at(w / fogs) : 255.0f; rv[j].a = a < 0 ? 0 : a;
                rv[j].sow = Q[j][3] * oow; rv[j].tow = Q[j][4] * oow;
            }
            for (int j = 1; j + 1 < nq; j++) {
                if (nvb + 3 > 16384) nr3_flush(&s);
                vbuf[nvb++] = rv[0]; vbuf[nvb++] = rv[j]; vbuf[nvb++] = rv[j + 1]; st_drawn++;
            }
        }
        nr3_flush(&s); nr3_rt_flush(&s);
    }
}

/* every Glide triangle (glide.c draw_tri, after its fog statistics): 1 = drop it */
int nr3_tri(const RState *st, const RVertex *v)
{
    nr3_tri_car = 0;
    if (!nr3_ready) {   /* menus: the native car replaces the game's; the template from an opaque menu triangle if no race gave one yet */
        { static int pr = -1; if (pr < 0) { const char *e = getenv("S2MENUSKYPROBE"); pr = e ? atoi(e) : 0; }
          if (pr > 0) { static int seen[64], ns; int t = st->tex, k = 0; while (k < ns && seen[k] != t) k++;
            if (k == ns && ns < 64) { seen[ns++] = t; LOG("menusky probe: tex %d hash %08x oow %.4f %.4f %.4f xy %.0f,%.0f %.0f,%.0f %.0f,%.0f seen3d %d", t, t >= 0 && nr_tex_hash ? (unsigned)nr_tex_hash(t) : 0u, v[0].oow, v[1].oow, v[2].oow, v[0].x, v[0].y, v[1].x, v[1].y, v[2].x, v[2].y, menu_bg_seen3d); } } }
        if (st->tex >= 0 && !nc3_cur_tag && v[0].oow >= 0.999f && v[1].oow >= 0.999f && v[2].oow >= 0.999f) {   /* 2D only: a 3D room (championship garage) is no backdrop: its walls tinted everything (user 2026-12-20) */   /* (not a car) the background: 2D picture (Arcade) or a far full-screen 3D quad (car selection): the texture covering the most screen */
            double a = 0.5 * ((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y)); if (a < 0) a = -a;
            if (a < 15000) goto nobg;   /* only big triangles (background quads; the world before a race starts is small triangles) */
            int k = 0; while (k < menu_bg_n && menu_bg_cand[k] != st->tex) k++;
            if (k == menu_bg_n && k < 32) { menu_bg_cand[k] = st->tex; menu_bg_area[k] = 0; menu_bg_n++; }
            if (k < 32) menu_bg_area[k] += a; }
        nobg:
        if (!have_tmpl[0] && st->blend_src == 4 && st->blend_dst == 0 && !st->chroma_on && st->tex >= 0) { tmpl[0] = *st; have_tmpl[0] = 1; }
        static int keep = -1; if (keep < 0) keep = getenv("S2NC3MENUKEEP") != 0;   /* test: both cars (projection check) */
        if (nc3_menu_obj && nc3_drop && nc3_cur_tag && !keep) {
            if (nc3_glass_kept && (nc3_is_glass(v) || (nr_tex_hash && st->tex >= 0 && nr_tex_hash(st->tex) == nc3_glass))) return 3;
            return 1; }
        return 0;
    }
    { int sky_quad(const RState *, const RVertex *); if (sky_quad(st, v)) return 1; }   /* SK2: the game's sky quads, replaced by the dome */
    for (int j = 0; j < 3; j++) if (!(v[j].oow > 1e-7f) || v[j].oow >= 0.999f) return 0;
    for (int j = 0; j < 3; j++) { float w = 1.0f / v[j].oow; if (w > maxw_cur) maxw_cur = w; }
    if (!nr3_drawn && NR3_WORLD_SHOWN) { nr3_drawn = 1; if (have_tmpl[0]) { nr3_draw_world(); nr3_native = 1; if (nr3_menu_world) menu_scene_cars_draw(); } }
    int opaque = st->blend_src == 4 && st->blend_dst == 0;
    nr3_tri_car = nr3_native && nr3_cur_car && opaque;
    nc3p_tri(st, v);
    if (nc3_drop && nc3_cur_tag) {   /* drawn natively (NC3); the glass (A0h, env-mapped by the game) stays the game's, tight depth bias */
        if (nc3_glass_kept && (nc3_is_glass(v) || (nr_tex_hash && st->tex >= 0 && nr_tex_hash(st->tex) == nc3_glass))) { st_nc3_glass++; return 3; }
        st_nc3_drop++; return 1;
    }
    if (!nr3_cur_world || !opaque) return nr3_native ? 2 : 0;   /* 2: keep, depth test only */
    int k = st->chroma_on ? 1 : 0;
    if (!k || !have_tmpl[0]) { tmpl[0] = *st; have_tmpl[0] = 1; }
    for (int j = 0; j < 3; j++) { csum[k][0] += v[j].r; csum[k][1] += v[j].g; csum[k][2] += v[j].b; } cn[k] += 3;
    if (!nr3_native) return 0;
    st_drop++;
    return 1;
}
/* remote "nr4 <k> <ext>" (host_win32.c): change the NR4 view factor and list extension live */
void nr4_set(float k, int ext)
{
    if (k > 0.1f) nr4_k = k;
    nr4_ext = ext < -1 ? -1 : ext > 32 ? 32 : ext;
    vis_key = 0xffffffffu;
    LOG("nr4: view x%.2f, lists of %d cells around (-1 = whole track)", nr4_k, nr4_ext);
}
/* keys (host_win32.c): F5 = native world on / off (A/B with the game's own world),
 * F6 = next draw-distance preset; a 2 s message shows the choice (portmenu.c port_toast) */
void nr_key(int fkey)
{
    void port_toast(const char *s);
    if (nr3_env <= 0) { port_toast("New renderer off (env S2NR3=1 in the ini)"); return; }
    if (fkey == 4) { port_toast(nc3_on ? "Native cars OFF (game's own)" : "Native cars ON"); nc3_toggle = 1; return; }
    if (fkey == 7) { static char t[96]; int nm = (nc3_glassmode + 1) % 4; snprintf(t, sizeof t, "Car glass: %s", nc3_glass_name[nm]); port_toast(t); nc3_glass_next = 1; return; }
    if (fkey == 5) { port_toast(nr3_on ? "Native world OFF (game's own)" : "Native world ON"); nr3_toggle = 1; return; }
    if (fkey == 9 || fkey == 10) { void sky_tune_key(int); sky_tune_key(fkey == 9); return; }
    if (fkey == 8) { extern volatile int sky_toggle; extern int sky_is_on(void); port_toast(sky_is_on() ? "Sky dome OFF (game's own sky)" : "Sky dome ON"); sky_toggle = 1; return; }
    static const struct { float k; int ext; const char *name; } P[] = {
        { 1, 0, "x1, game lists (as the game)" }, { 2, 2, "x2, lists of 2 cells around" }, { 3, 6, "x3, lists of 6 cells around" },
        { 4, -1, "x4, whole track" }, { 8, -1, "x8, whole track" } };
    static int p = -1;
    if (p < 0) { p = 0; for (int i = 0; i < (int)(sizeof P / sizeof P[0]); i++) if (P[i].k == nr4_k && P[i].ext == nr4_ext) p = i; }   /* start from the ini setting */
    p = (p + 1) % (int)(sizeof P / sizeof P[0]);
    nr4_set(P[p].k, P[p].ext);
    char m[96]; snprintf(m, sizeof m, "Draw distance: %s", P[p].name); port_toast(m);
}
/* Ray-traced sun shadows (render_d3d12.c CSReflect, S2DXR=3; 2026-12-05). The game has no light data
 * (lighting is baked in its textures), so the sun is set by hand: env S2SUN=x,y,z (world, y up,
 * toward the sun; default 0.45,0.8,0.4) and env S2SHADOW=strength (darkening of shaded pixels,
 * default 0.45, 0 = off). Only with the native world (complete geometry). The DXR camera space is
 * the game camera space negated on every axis (X = -c_x, Y = -c_y, Z = 128 - c_z, step 8 / NR2). */
float nr_track_val(int i, float def); void nr_track_default(int i, float v);   /* per-track settings (track_tune_key) */
int nr_shadow_cars = 1;            /* env S2SHADOWALL=1: the world casts shadows too; default only the native cars cast (shader bit 3) */
int nr_sun_dxr(float o[4])
{
    static int init, shadow_all_env = -1; static float sw[3] = { 0.45f, 0.8f, 0.4f }, strength = 0.45f;
    if (!init) {
        init = 1;
        const char *e = getenv("S2SUN"); if (e) sscanf(e, "%f,%f,%f", &sw[0], &sw[1], &sw[2]);
        float l = sw[0] * sw[0] + sw[1] * sw[1] + sw[2] * sw[2];
        if (l > 1e-6f) { float r = 1.0f, x = l; for (int i = 0; i < 20; i++) r = 0.5f * (r + x / r); for (int i = 0; i < 3; i++) sw[i] /= r; }
        e = getenv("S2SHADOW"); if (e) strength = (float)atof(e);
        e = getenv("S2SHADOWALL"); shadow_all_env = e ? atoi(e) : -1;
        LOG("shadows: sun %.2f %.2f %.2f (S2SUN), strength %.2f (S2SHADOW), casters %s (S2SHADOWALL), with S2DXR=3 and the native world", sw[0], sw[1], sw[2], strength, nr_shadow_cars ? "native cars only" : "everything");
    }
    o[0] = o[1] = o[2] = o[3] = 0;
    { int dxr_static_on(void); nr_shadow_cars = shadow_all_env >= 0 ? !shadow_all_env : !dxr_static_on(); }   /* casters: everything with the SK4b static world (complete), else the native cars only; S2SHADOWALL forces it */
    if (!nr3_on || !nr3_ready || strength <= 0) return 0;
    NrCam c; if (!nr_cam_read(&c)) return 0;
    float sd[3] = { sw[0], sw[1], sw[2] }; { int sun_world_dir(float o[3]), sky_is_on(void); if (sky_is_on()) sun_world_dir(sd); }   /* SK4: the track's sun (picture or by hand) */
    const float *fmv = nr_fm_ok ? nr_fm_draw : c.fm;
    for (int i = 0; i < 3; i++) { float s = 0; for (int j = 0; j < 3; j++) s += fmv[3 * j + i] * sd[j]; o[i] = -s; }
    { float sun_shadow_fade(void); nr_track_default(0, strength); o[3] = nr_track_val(0, strength) * sun_shadow_fade(); } nr_shadow_live = 3;   /* SK4: none in tunnels / on tracks turned off */
    return 1;
}
static int nr3_is_ready(void) { return nr3_ready; }
int nr3_track_state(void) { return nr3_env ? nr3_ready : -1; }   /* pad (patches.c pad_in_race): a race track is loaded (1), not (0), unknown without S2NR3 (-1) */

/* ---- Look around (right stick, 2026-12-06): int FF at the entry of 83d68 (the view is built from the camera object in eax:
 * +00 / +04 / +08 angles, 2048 = one turn, +04 = yaw; +0C / +10 / +14 position). The host does the replaced pushad + push ds,
 * then turns the camera: the view direction goes where the stick points (up = ahead, down = behind), around the nearest car
 * drawn last frame (the chase camera's car; none = in place), smoothed, back ahead when the stick is let go. The camera object
 * is restored at the buffer swap (nr_cam_frame), so the game's own camera logic never sees the change.
 * env S2LOOK=deg forces an angle (tests), S2LOOKSIGN=0..3 the conventions (bit 0 yaw sign, bit 1 orbit sign). */
static int cam_ncar, cam_nprev; static int32_t cam_car[16][3], cam_prev[16][3];
static struct { uint32_t o; int32_t v[6]; } cam_saved[4]; static int cam_nsaved;
static float cam_ang;            /* current look angle, radians, + = right */
/* no libm in this build (msvcrt + -nostdinc): small series */
static double cam_sin(double x) { while (x > 3.14159265358979) x -= 6.28318530717959; while (x < -3.14159265358979) x += 6.28318530717959; double x2 = x * x, t = x, s = x; for (int k = 1; k < 9; k++) { t *= -x2 / ((2 * k) * (2 * k + 1)); s += t; } return s; }
static double cam_cos(double x) { return cam_sin(x + 1.5707963267949); }
static double cam_atan2(double y, double x) { double ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, a = (ax > ay ? ay / ax : ax / (ay > 0 ? ay : 1)), s = a * a, r = ((-0.0464964749 * s + 0.15931422) * s - 0.327622764) * s * a + a; if (ay > ax) r = 1.5707963267949 - r; if (x < 0) r = 3.14159265358979 - r; return y < 0 ? -r : r; }
static int32_t cam_round(double v) { return (int32_t)(v < 0 ? v - 0.5 : v + 0.5); }
static void cam_look_restore(void)
{
    for (int i = 0; i < cam_nsaved; i++) { int32_t *p = (int32_t *)LIN(cam_saved[i].o); for (int k = 0; k < 6; k++) p[k] = cam_saved[i].v[k]; }
    cam_nsaved = 0;
    memcpy(cam_prev, cam_car, sizeof cam_car); cam_nprev = cam_ncar; cam_ncar = 0;
}
static void cam_note_car(uint32_t o)
{
    if (cam_ncar < 16) { cam_car[cam_ncar][0] = g32(o + 8); cam_car[cam_ncar][1] = g32(o + 12); cam_car[cam_ncar][2] = g32(o + 16); cam_ncar++; }
}
void cam_view(CPU *c)
{
    uint32_t r[8] = { c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi };   /* pushad */
    for (int i = 0; i < 8; i++) { c->esp -= 4; *(uint32_t *)LIN(c->esp) = r[i]; }
    c->esp -= 4; *(uint16_t *)LIN(c->esp) = c->ds;                                        /* push ds */
    static int init, sign; static float force = -1e9f; static uint64_t last;
    if (!init) { init = 1; const char *e = getenv("S2LOOK"); if (e) force = (float)atof(e) * 3.14159265f / 180.0f; e = getenv("S2LOOKSIGN"); sign = e ? atoi(e) : 3;   /* 3 measured 2026-12-06: S2LOOK=90 then shows the car from its left, looking right */
        LOG("look around: right stick%s, conventions %d", force > -1e8f ? " (forced angle S2LOOK)" : "", sign); }
    uint64_t now = host_time_us(); float dt = last ? (float)(now - last) / 1e6f : 0.02f; last = now; if (dt > 0.1f) dt = 0.1f;
    float target = 0;
    if (force > -1e8f) target = force;
    else { PadState ps; host_pad_state(&ps); extern int pad_in_race(void);
        if (ps.ok && pad_in_race() && ps.rx * ps.rx + ps.ry * ps.ry > 0.35f * 0.35f) target = (float)cam_atan2(ps.rx, ps.ry); }
    {   /* ease toward the target along the shorter way round */
        float d = target - cam_ang; while (d > 3.14159265f) d -= 6.2831853f; while (d < -3.14159265f) d += 6.2831853f;
        float k = force > -1e8f ? 1.0f : (dt * 12.0f > 1.0f ? 1.0f : dt * 12.0f);
        cam_ang += d * k; while (cam_ang > 3.14159265f) cam_ang -= 6.2831853f; while (cam_ang < -3.14159265f) cam_ang += 6.2831853f;
    }
    if ((cam_ang < 0 ? -cam_ang : cam_ang) < 0.003f || cam_nsaved >= 4) return;
    uint32_t o = c->eax; int32_t *p = (int32_t *)LIN(o);
    for (int i = 0; i < cam_nsaved; i++) if (cam_saved[i].o == o) return;    /* already turned this frame */
    cam_saved[cam_nsaved].o = o; for (int k = 0; k < 6; k++) cam_saved[cam_nsaved].v[k] = p[k]; cam_nsaved++;
    int sg = sign; if (sign < 0) { static int lastm = -1; sg = (int)(now / 7000000) % 4; if (sg != lastm) { lastm = sg; LOG("look around: test conventions %d", sg); } }   /* S2LOOKSIGN=-1: cycle every 7 s */
    float a = cam_ang, ys = (sg & 1) ? -1.0f : 1.0f, os = (sg & 2) ? -1.0f : 1.0f;
    p[1] = (int32_t)(((p[1] + cam_round(ys * a * 2048.0 / 6.2831853)) % 2048 + 2048) % 2048);
    int best = -1; double bd = 2500.0 * 2500.0;   /* the chase camera's car: the nearest car drawn last frame */
    for (int i = 0; i < cam_nprev; i++) { double dx = cam_prev[i][0] - p[3], dy = cam_prev[i][1] - p[4], dz = cam_prev[i][2] - p[5], d = dx * dx + dy * dy + dz * dz; if (d < bd) { bd = d; best = i; } }
    if (best >= 0) {
        double px = p[3] - cam_prev[best][0], pz = p[5] - cam_prev[best][2], ca = cam_cos(os * a), sa = cam_sin(os * a);
        p[3] = cam_prev[best][0] + cam_round(px * ca - pz * sa);
        p[5] = cam_prev[best][2] + cam_round(px * sa + pz * ca);
    }
}

/* ---- SK1 probe (sky, 2026-12-06), env S2SKYPROBE=1: the game's sky is written through the LFB before any 3D. At a few
 * written LFB unlocks in a race, a run of 32 pixels from the middle of the written box is looked up in guest memory, as 16-bit
 * pixels (exact) and as 8-bit indices (same equality pattern, one-to-one), to find the source picture; with the camera angles. */
int sky_probe_on(void) { static int e = -1; if (e < 0) { const char *s = getenv("S2SKYPROBE"); e = s && atoi(s); } if (e && nr3_ready) { uint32_t cam = (uint32_t)g32(va_to_lin_pub(0x8383c)); LOG("sky: frame camera angles %d %d %d", g32(cam), g32(cam + 4), g32(cam + 8)); } return e && nr3_ready; }
void sky_probe(const uint16_t *b16, int sw, int x0, int y0, int x1, int y1)
{
    static int env = -1, nlock; static uint64_t last;
    if (env < 0) { const char *e = getenv("S2SKYPROBE"); env = e && atoi(e); }
    if (!env || !nr3_ready) return;
    nlock++;
    uint64_t now = host_time_us(); if (last && now - last < 4000000) return; last = now;
    uint32_t cam = (uint32_t)g32(va_to_lin_pub(0x8383c));
    LOG("sky: LFB box %d,%d .. %d,%d (%d written unlocks so far), camera angles %d %d %d", x0, y0, x1, y1, nlock, g32(cam), g32(cam + 4), g32(cam + 8));
    if (x1 - x0 < 64 || y1 < y0) return;
    for (int rr = 0; rr < 3; rr++) {
        int y = y0 + (y1 - y0) * (rr + 1) / 4, x = (x0 + x1) / 2 - 16;
        uint16_t px[32]; for (int i = 0; i < 32; i++) px[i] = b16[y * sw + x + i];
        int distinct = 0; for (int i = 1; i < 32; i++) if (px[i] != px[i - 1]) distinct++;
        if (distinct < 8) { LOG("sky: row %d too flat (%d changes)", y, distinct); continue; }
        uint32_t ranges[2][2] = { { rt.img.lo, rt.img.hi }, { rt_heap_base, rt_heap_base + HEAP_SIZE } };
        int n16 = 0, n8 = 0;
        for (int g = 0; g < 2; g++) {
            const uint8_t *m = LIN(ranges[g][0]); uint32_t len = ranges[g][1] - ranges[g][0];
            for (uint32_t i = 0; i + 64 <= len; i++) {
                if (m[i] == (uint8_t)px[0] && m[i + 1] == (uint8_t)(px[0] >> 8) && !memcmp(m + i, px, 64) && n16 < 4) {
                    n16++; LOG("sky: row %d x %d: 16-bit match at %08x", y, x, ranges[g][0] + i); }
                if (n8 < 4) {   /* 8-bit: m[i + k] == m[i + j] exactly when px[k] == px[j] (pattern from neighbours, then one-to-one) */
                    int ok = 1; for (int k = 1; k < 32 && ok; k++) if ((m[i + k] == m[i + k - 1]) != (px[k] == px[k - 1])) ok = 0;
                    if (ok) { uint16_t map[256]; uint8_t used[256] = { 0 };
                        for (int k = 0; k < 32 && ok; k++) { uint8_t b = m[i + k]; if (used[b] && map[b] != px[k]) ok = 0; used[b] = 1; map[b] = px[k]; }
                        for (int k = 0; k < 32 && ok; k++) for (int j = 0; j < k && ok; j++) if (px[k] == px[j] && m[i + k] != m[i + j]) ok = 0;
                        if (ok) { n8++; LOG("sky: row %d x %d: 8-bit pattern match at %08x (first bytes %02x %02x %02x %02x)", y, x, ranges[g][0] + i, m[i], m[i + 1], m[i + 2], m[i + 3]); } }
                }
            }
        }
        LOG("sky: row %d: %d 16-bit, %d 8-bit matches (%d changes in the run)", y, n16, n8, distinct);
    }
}

/* ---- SK2 sky dome (2026-12-06), env S2SKY=1 (remote "sky" toggles): the game's sky is one texture drawn first each frame as
 * two screen quads (oow = 1, opaque; top = sky down to the horizon, bottom = mirrored). They are recognised (sky_quad, from
 * nr3_tri, before any 3D of the frame), dropped, and replaced at the first 3D triangle by a dome around the camera drawn with
 * nr_view: same texture, u = the game's u at the screen centre + (azimuth from the view direction) / pi (the picture repeats
 * twice per turn, measured SK1), v = 0.996 (horizon row) - 0.497 * |elevation| (the game's vertical scale), mirrored below
 * the horizon. No depth write, DXR mask "background", not in the ray structure (render_d3d12.c nr3_tri_sky). */
int nr3_tri_sky;
volatile int sky_toggle;
static int sky_on = -1, sky_seen, sky_tex = -1; static RState sky_st; static float sky_u0, sky_du, sky_yh;   /* sky_yh: the game's horizon row on screen (v max of its sky quad) */
static void sky_frame_reset(void) { sky_seen = 0; }
static float sky_off;
int sky_is_on(void) { return sky_on > 0; }
int sky_quad(const RState *st, const RVertex *v)
{
    if (sky_on < 0) { const char *e = getenv("S2SKY"); sky_on = e && atoi(e); LOG("sky: native dome %s (S2SKY)", sky_on ? "on" : "off"); }
    if (sky_toggle) { sky_toggle = 0; sky_on ^= 1; LOG("sky: native dome %s", sky_on ? "on" : "off"); }
    if (!sky_on || nr3_drawn || !have_tmpl[0] || st->tex < 0 || !(st->blend_src == 4 && st->blend_dst == 0)) return 0;
    int lo = 0, hi = 0;
    for (int j = 0; j < 3; j++) { if (v[j].oow < 0.999f) return 0; if (v[j].x < v[lo].x) lo = j; if (v[j].x > v[hi].x) hi = j; }
    if (v[hi].x - v[lo].x < 400) return 0;
    { int glide_cur_tex_wh(int *, int *); int tw, th; if (!glide_cur_tex_wh(&tw, &th) || tw != 256 || th != 256) return 0; }   /* the sky is one 256x256 picture (SK1); map07 (all tunnel) has none: its wide screen quads are something else */
    if (!sky_seen) { sky_u0 = v[lo].sow - v[lo].x * (v[hi].sow - v[lo].sow) / (v[hi].x - v[lo].x); sky_du = (v[hi].sow - v[lo].sow) / (v[hi].x - v[lo].x) * 640.0f;
        int m = 0; for (int j = 1; j < 3; j++) if (v[j].tow > v[m].tow) m = j; sky_yh = v[m].y; }
    if (!sky_seen) { int glide_sky_texture(void); sky_seen = 1; sky_st = *st; sky_tex = glide_sky_texture(); if (sky_tex >= 0) sky_st.tex = sky_tex; float M[16]; NrCam c; if (nr_view(M) && nr_cam_read(&c)) sky_dome(M, &c); }   /* drawn right away: the game reuses texture memory later in the frame */
    return 1;
}
static void sky_dome(const float M[16], const NrCam *c)
{
    float F[9]; for (int i = 0; i < 9; i++) F[i] = gf(va_to_lin_pub(0x83e50) + 4 * (uint32_t)i);
    double fx = -F[2], fz = -F[8], rx = -F[0], rz = -F[6];             /* view direction and screen right, world x / z (y up) */
    double azf = cam_atan2(fx, fz), azr = cam_atan2(rx, rz), dr = azr - azf;
    while (dr > 3.14159265) dr -= 6.2831853; while (dr < -3.14159265) dr += 6.2831853;
    double sg = dr >= 0 ? 1 : -1, uc = sky_u0 + 0.5 * sky_du;
    double eg;   /* elevation of the game's horizon row (screen centre column): its sky horizon is not the true one (it keeps it near
                    the screen centre when the camera looks down), the dome puts the picture's horizon there to look the same */
    {   double t = (260.0 - sky_yh / 1.2) / 256.0, dx = F[1] * t - F[2], dy = F[4] * t - F[5], dz = F[7] * t - F[8], hz = dx * dx + dz * dz, r = hz > 1 ? hz : 1;
        for (int it = 0; it < 30; it++) r = 0.5 * (r + hz / r);   /* sqrt (no libm) */
        eg = cam_atan2(dy, r) + sky_off; }   /* + the hand setting of this track (Page Up / Page Down) */
    enum { NA = 128, NE = 48 };   /* fine grid: the picture mapping is not linear across a big quad (diagonal seams, user 2026-12-08: "des carrés dans la skybox") */
    static const double R = 6000;
    static const float white[3] = { 255, 255, 255 };
    static float P[NE + 1][NA + 1][5];
    int kh = (int)((eg + 0.5) / (1.5707963 + 0.5) * NE + 0.5);   /* the row nearest the picture horizon lies exactly on it (v folds there) */
    for (int k = 0; k <= NE; k++) {
        double e = k == kh && k > 0 && k < NE ? eg : -0.5 + (1.5707963 + 0.5) * k / NE, ce = cam_cos(e), se = cam_sin(e);   /* elevation -29 .. 90 degrees */
        double v = 0.996 - 0.497 * (e - eg < 0 ? eg - e : e - eg); if (v < 0.004) v = 0.004;
        for (int i = 0; i <= NA; i++) {
            double rel = -3.14159265 + 6.2831853 * i / NA, az = azf + sg * rel;            /* seam behind the camera */
            P[k][i][0] = (float)(c->fpos[0] + R * ce * cam_sin(az)); P[k][i][1] = (float)(c->fpos[1] + R * se); P[k][i][2] = (float)(c->fpos[2] + R * ce * cam_cos(az));
            P[k][i][3] = (float)(uc + rel / 3.14159265); P[k][i][4] = (float)v;
        }
    }
    RState s = sky_st; s.depth_mode = 0; s.depth_mask = 0; s.depth_bias = 0; s.fog_mode = 0; s.clamp_s = 0; s.clamp_t = 1; s.cull = 0;
    static int dbg = -1; if (dbg < 0) { const char *e = getenv("S2SKYDBG"); dbg = e ? atoi(e) : 0; }
    if (dbg == 1) { s.tex = -1; s.cc_oth = 0; s.ac_oth = 0; }   /* debug: flat vertex colour (magenta) */
    nc3_nvb = 0;
    for (int k = 0; k < NE; k++) for (int i = 0; i < NA; i++) {
        const float (*a)[5] = &P[k][i], (*b)[5] = &P[k][i + 1], (*cc)[5] = &P[k + 1][i + 1], (*d)[5] = &P[k + 1][i];
        float t1[3][5], t2[3][5];
        memcpy(t1[0], *a, 20); memcpy(t1[1], *b, 20); memcpy(t1[2], *cc, 20);
        memcpy(t2[0], *a, 20); memcpy(t2[1], *cc, 20); memcpy(t2[2], *d, 20);
        static const float mag[3] = { 255, 0, 255 }; const float *col = dbg == 1 ? mag : white;
        if (nc3_nvb + 12 > 3 * 4096) { nr3_tri_sky = 1; render->triangles(&s, nc3_vb, nc3_nvb); nr3_tri_sky = 0; nc3_nvb = 0; }   /* the vertex buffer holds 4096 triangles */
        nc3_emit(M, (const float (*)[5])t1, col); nc3_emit(M, (const float (*)[5])t2, col);
    }
    { static int n; if (n++ % 250 == 0 && nc3_nvb) LOG("sky: dome %d vertices, tex %d fmt %d cc %d,%d,%d,%d clamp %d,%d, v0 %.1f,%.1f oow %.6f uv %.3f,%.3f, u0 %.3f du %.3f, az %.2f sign %.0f, game horizon y %.1f = elevation %.3f", nc3_nvb, s.tex, s.tex_fmt, s.cc_func, s.cc_fac, s.cc_loc, s.cc_oth, s.clamp_s, s.clamp_t, nc3_vb[0].x, nc3_vb[0].y, nc3_vb[0].oow, nc3_vb[0].sow / nc3_vb[0].oow, nc3_vb[0].tow / nc3_vb[0].oow, sky_u0, sky_du, azf, sg, sky_yh, eg); }
    { void sun_from_dome_pub(double, double, double); sun_from_dome_pub(azf, sg, uc); }   /* SK4: the picture's sun into the world, once per track */
    { void sky_note_dxr(float, float); sky_note_dxr((float)uc, (float)eg); }   /* SK3: the same mapping for ray-traced misses */
    if (nc3_nvb) { nr3_tri_sky = 1; render->triangles(&s, nc3_vb, nc3_nvb); nr3_tri_sky = 0; nc3_nvb = 0; }
}
/* SK2 horizon tuning by hand (user request 2026-12-06): Page Up / Page Down move the dome's picture horizon up / down by
 * 0.01 rad (~0.6 degree), Delete switches dome / game sky; the offset is kept per sky picture (= per track) in
 * <game folder>\S2N_sky.txt, lines "<picture key hex> <offset rad>", read when the picture changes. */
static uint32_t sky_key;
/* SK4 sun (2026-12-07): per track (= per sky picture) a sun direction, world azimuth / elevation in degrees. First from the
 * picture's brightest spot (glide.c glide_sky_sun) mapped through the dome (sky_dome, once per track), else S2SUN; set by
 * hand with Shift+Home / Shift+End (azimuth -/+ 5 degrees) and Shift+Page Up / Shift+Page Down (elevation +/- 2 degrees),
 * saved in S2N_sky.txt: "<picture key> <horizon offset rad> [<sun azimuth> <sun elevation>]". */
static float tk_v[4] = { -1, -1, -1, -1 };   /* per-track settings (Ctrl keys, S2N_sky.txt after "|"): 0 shadow strength, 1 GI strength, 2 sky light, 3 road reflections; < 0 = the ini value */
static float sun_az, sun_el; static int sun_have, sun_hand, sun_auto_pending, sun_noshadow;   /* sun_noshadow: sun shadows off on this track (Shift+Delete) */
static void sky_tune_path(char *p, size_t n) { snprintf(p, n, "%s/S2N_sky.txt", shot_dir); }   /* "/" (Windows accepts it): a "\S" lost its backslash twice in edits */
void sky_track_changed(uint32_t key)
{
    sky_key = key; sky_off = 0; sun_have = sun_hand = sun_noshadow = 0; for (int i = 0; i < 4; i++) tk_v[i] = -1;
    char p[600]; sky_tune_path(p, sizeof p); FILE *f = fopen(p, "r");
    if (f) { char l[192]; while (fgets(l, sizeof l, f)) { unsigned k; float o, a, e; int ns = 0; int nf = sscanf(l, "%x %f %f %f %d", &k, &o, &a, &e, &ns); if (nf == 5 && k == key) sun_noshadow = ns;
            if (nf >= 2 && k == key) { sky_off = o; if (nf >= 4) { sun_az = a; sun_el = e; sun_have = sun_hand = 1; }
                const char *b = strchr(l, '|'); if (b) sscanf(b + 1, " S %f G %f L %f R %f", &tk_v[0], &tk_v[1], &tk_v[2], &tk_v[3]); } } fclose(f); }
    extern float glide_sky_sun[3];
    sun_auto_pending = !sun_hand && glide_sky_sun[2] > 0;   /* the dome maps the picture's sun to the world at its next draw */
    LOG("sky: picture %08x, horizon offset %+.3f rad, sun %s (S2N_sky.txt)", key, sky_off, sun_hand ? "set by hand" : sun_auto_pending ? "from the picture" : "default (S2SUN)");
    if (sun_hand) LOG("sky: sun azimuth %.1f, elevation %.1f (by hand)", sun_az, sun_el);
}
static void sky_tune_save(void)
{
    char p[600]; sky_tune_path(p, sizeof p);
    char keep[64][192]; int nk = 0; FILE *f = fopen(p, "r");
    if (f) { char l[192]; while (fgets(l, sizeof l, f) && nk < 63) { unsigned k; float o; if (sscanf(l, "%x %f", &k, &o) == 2 && k != sky_key) snprintf(keep[nk++], 192, "%s", l); } fclose(f); }
    f = fopen(p, "w"); if (!f) return;
    for (int i = 0; i < nk; i++) fprintf(f, "%s", keep[i]);
    char ln[160];
    if (sun_noshadow) { if (!sun_have) { sun_az = 45; sun_el = 50; } snprintf(ln, sizeof ln, "%08x %.3f %.1f %.1f 1", sky_key, sky_off, sun_az, sun_el); }
    else if (sun_hand) snprintf(ln, sizeof ln, "%08x %.3f %.1f %.1f", sky_key, sky_off, sun_az, sun_el); else snprintf(ln, sizeof ln, "%08x %.3f", sky_key, sky_off);
    if (tk_v[0] >= 0 || tk_v[1] >= 0 || tk_v[2] >= 0 || tk_v[3] >= 0) fprintf(f, "%s | S %.2f G %.2f L %.2f R %.2f\n", ln, tk_v[0], tk_v[1], tk_v[2], tk_v[3]);
    else fprintf(f, "%s\n", ln);
    fclose(f);
}
void sky_tune_key(int up)
{
    void port_toast(const char *s);
    sky_off += up ? 0.01f : -0.01f;
    if (sky_off > 0.6f) sky_off = 0.6f; if (sky_off < -0.6f) sky_off = -0.6f;
    sky_tune_save();
    static char t[64]; snprintf(t, sizeof t, "Sky horizon %+.2f (saved for this track)", sky_off); port_toast(t);
    LOG("sky: picture %08x horizon offset %+.3f rad", sky_key, sky_off);
}
void sun_tune_key(int k)   /* 0 azimuth -, 1 azimuth +, 2 elevation +, 3 elevation - */
{
    void port_toast(const char *s);
    if (!sun_have) { sun_az = 45; sun_el = 50; sun_have = 1; }
    sun_hand = 1;
    if (k == 0) sun_az -= 5; else if (k == 1) sun_az += 5; else if (k == 2) sun_el += 2; else sun_el -= 2;
    while (sun_az < 0) sun_az += 360; while (sun_az >= 360) sun_az -= 360;
    if (sun_el < 5) sun_el = 5; if (sun_el > 89) sun_el = 89;
    sky_tune_save();
    static char t[80]; snprintf(t, sizeof t, "Sun azimuth %.0f, elevation %.0f (saved for this track)", sun_az, sun_el); port_toast(t);
    LOG("sky: picture %08x sun azimuth %.1f elevation %.1f (by hand)", sky_key, sun_az, sun_el);
}
/* world unit vector toward the sun (y up), 0 = none known */
int sun_world_dir(float o[3])
{
    if (!sun_have) return 0;
    double a = sun_az * 3.14159265 / 180, e = sun_el * 3.14159265 / 180;
    o[0] = (float)(cam_cos(e) * cam_sin(a)); o[1] = (float)cam_sin(e); o[2] = (float)(cam_cos(e) * cam_cos(a));
    return 1;
}
/* sky_dome: the picture's sun spot (u, v) -> world azimuth / elevation through this frame's dome mapping (once per track) */
static void sun_from_dome(double azf, double sg, double uc)
{
    if (!sun_auto_pending) return;
    sun_auto_pending = 0;
    extern float glide_sky_sun[3];
    double us = glide_sky_sun[0], vs = glide_sky_sun[1];
    while (us - uc > 0.5) us -= 1; while (us - uc < -0.5) us += 1;     /* the spot in front of the camera (the picture repeats twice per turn) */
    double az = azf + sg * 3.14159265 * (us - uc), el = (0.996 - vs) / 0.497 + sky_off;
    double azd = az * 180 / 3.14159265, eld = el * 180 / 3.14159265;
    while (azd < 0) azd += 360; while (azd >= 360) azd -= 360;
    if (eld < 15) eld = 15; if (eld > 75) eld = 75;                      /* very low suns: shadows too long; the picture's scale is rough */
    sun_az = (float)azd; sun_el = (float)eld; sun_have = 1;
    LOG("sky: sun from the picture: azimuth %.1f, elevation %.1f (spot u %.3f v %.3f)", sun_az, sun_el, glide_sky_sun[0], vs);
}

/* ---- SK3 sky into ray tracing (2026-12-06): render_d3d12.c asks each frame for the dome's mapping in camera space, so
 * reflected rays that miss everything sample the same sky picture the dome shows (instead of the generic glass env texture),
 * and the sun shadows are lit by the sky's colour. o[0..2] = world up in camera space, o[3] = u at the view direction,
 * o[4] = elevation of the picture's horizon, o[5] = texture slot (bits), o[6] = sky-light strength (env S2SKYLIGHT, 0.5). */
static float sky_last_uc, sky_last_eg; static int sky_live;
void sky_note_dxr(float uc, float eg) { sky_last_uc = uc; sky_last_eg = eg; sky_live = 3; }
int nr_sky_dxr(float o[12])
{
    static float light = -1; if (light < 0) { const char *e = getenv("S2SKYLIGHT"); light = e ? (float)atof(e) : 0.5f; LOG("sky: ray-traced misses sample the dome, sky light %.2f (S2SKYLIGHT)", light); }
    for (int i = 0; i < 12; i++) o[i] = 0;
    if (nr_fm_ok) for (int i = 0; i < 3; i++) o[i] = -nr_fm_draw[3 + i];   /* world up in camera space, always (SK4 roof test of the sun shadows) */
    if (nr3_ready && nr3_menu_world) {   /* a menu room drawn natively: rays see the room (static world); a miss = neutral grey */
        uint32_t t = 0xfffffffdu; memcpy(&o[5], &t, 4); o[3] = 0; o[4] = 100; o[6] = 0; o[7] = 1; o[8] = o[9] = o[10] = 0.25f; return 1; }
    if (sky_on && nr3_on && nr3_ready && sky_live <= 0) { o[7] = 2; return 1; }   /* a race on a track without sky (map07, all tunnel): misses are dark */
    if (!nr3_ready && sky_live <= 0) {   /* menus (no sky dome drawn): the background picture (the texture covering the most screen); env S2MENUSKY=0: none */
        static int ms = -1; if (ms < 0) { const char *e = getenv("S2MENUSKY"); ms = e ? atoi(e) : 1; }
        int best = -1; double ba = 0; for (int k = 0; k < menu_bg_n; k++) if (menu_bg_area[k] > ba) { ba = menu_bg_area[k]; best = menu_bg_cand[k]; }
        static int empty; if (menu_bg_n) { empty = 0; menu_bg_tex = ba > 20000 ? best : -1; } else if (++empty > 8) menu_bg_tex = -1;   /* nothing counted since the last call (several calls a frame): keep; none: the LFB picture (render_d3d12.c, sentinel) */
        { static int lb = -2; if (best != lb && menu_bg_n) { lb = best; char ls[400]; int ln = 0;
            for (int k = 0; k < menu_bg_n && ln < 360; k++) ln += snprintf(ls + ln, sizeof ls - (size_t)ln, " tex %d hash %08x area %.0f;", menu_bg_cand[k], nr_tex_hash ? (unsigned)nr_tex_hash(menu_bg_cand[k]) : 0u, menu_bg_area[k]);
            LOG("sky: menu background candidates:%s", ls); } }
        menu_bg_n = 0; menu_bg_seen3d = 0;
        scene_frame_end();
        if (!ms || !nr_fm_ok) return 0;
        { static int lt = -2; if (lt != menu_bg_tex) { lt = menu_bg_tex; LOG("sky: menu reflections see the background picture (texture %d, S2MENUSKY)", menu_bg_tex); } }
        uint32_t t = garage_seen ? 0xfffffffdu : menu_bg_tex >= 0 ? (uint32_t)menu_bg_tex : 0xfffffffeu; memcpy(&o[5], &t, 4);   /* garage: the rays see the room; a miss = neutral grey */ o[3] = 0; o[4] = 100; o[6] = 0; o[7] = 1;   /* no sky-light tint; horizon 100 = the shader's menu mapping */
        o[8] = o[9] = o[10] = 0.25f;   /* (no background pixel found, e.g. the 3D garage: neutral grey) */
        return 1;
    }
    menu_bg_n = 0;   /* (race: menu background candidates not used) */
    if (sky_live <= 0 || !sky_on || sky_tex < 0) return 0;
    sky_live--;
    NrCam c; if (!nr_cam_read(&c)) return 0;
    for (int i = 0; i < 3; i++) o[i] = -(nr_fm_ok ? nr_fm_draw : c.fm)[3 + i];
    nr_track_default(2, light); o[3] = sky_last_uc; o[4] = sky_last_eg; uint32_t t = (uint32_t)sky_tex; memcpy(&o[5], &t, 4); o[6] = nr_track_val(2, light); o[7] = 1;
    extern float glide_sky_rgb[3]; for (int i = 0; i < 3; i++) o[8 + i] = glide_sky_rgb[i];   /* o[8..10]: the sky colour (upper part of the picture, 0..1) */
    return 1;
}
void sun_from_dome_pub(double azf, double sg, double uc) { sun_from_dome(azf, sg, uc); }
/* SK4 tunnels (user 2026-12-07: "ça glitch dans les tunnels, zones d'ombre déjà programmées au jeu"): the game bakes the
 * tunnel darkness, and the ray structure there is full of gaps (shadows moving / vanishing near the walls). Sun shadows
 * fade out (~0.3 s) while the car nearest the camera is in a tunnel (game state +20h >= 80000h), and Shift+Delete turns
 * them off for the whole track (saved). */
static int cam_tunnel_now, cam_tunnel_frame; static double cam_tunnel_best;
void sun_note_car(uint32_t o, const int32_t campos[3])
{
    double d = 0; for (int i = 0; i < 3; i++) { double q = (double)(int32_t)g32(o + 8 + 4 * (uint32_t)i) - campos[i]; d += q * q; }
    int fr = nc3_frame_no;
    if (fr != cam_tunnel_frame) { cam_tunnel_frame = fr; cam_tunnel_best = 1e300; }
    if (d < cam_tunnel_best) { cam_tunnel_best = d; cam_tunnel_now = (int32_t)g32(o + 0x20) >= 0x80000; }
}
float sun_shadow_fade(void)
{
    static float k = 1; static uint64_t last;
    uint64_t now = host_time_us(); float dt = last ? (float)(now - last) * 1e-6f : 0; last = now; if (dt > 0.1f) dt = 0.1f;
    static long nt, ntun; static uint32_t key_seen; static int auto_off;   /* a track mostly in tunnels (map07): sun shadows off by itself */
    if (key_seen != sky_key) { key_seen = sky_key; nt = ntun = 0; auto_off = 0; }
    if (!auto_off && nt < 100000) { nt++; ntun += cam_tunnel_now; if (nt == 750 && ntun > nt * 6 / 10) { auto_off = 1; LOG("sky: picture %08x: the car was in a tunnel %ld %% of the first 15 s: sun shadows off on this track", sky_key, 100 * ntun / nt); } }
    float target = (sun_noshadow || auto_off || cam_tunnel_now || nr3_menu_world) ? 0.0f : 1.0f;   /* menu worlds are rooms: no sun (user: shadows floating on the walls) */
    float step = dt / 0.3f; k += target > k ? (k + step > target ? target - k : step) : (k - step < target ? target - k : -step);
    return k;
}
/* per-track settings (user 2026-12-08: tune each track by hand, in game): Ctrl + Home / End = sun shadow strength - / +,
 * Ctrl + Page Up / Page Down = GI (SK5) strength + / -, Ctrl + Insert / Delete = sky light in the shade - / +,
 * Ctrl + F7 / F8 = road reflections - / +, Ctrl + Backspace = back to the ini values; saved per sky picture in S2N_sky.txt */
float nr_track_val(int i, float def) { return i >= 0 && i < 4 && tk_v[i] >= 0 ? tk_v[i] : def; }
static float tk_def[4] = { 0.45f, 0.6f, 0.5f, 0.0f };   /* the ini values (filled by their users): start of a first change */
void nr_track_default(int i, float v) { if (i >= 0 && i < 4) tk_def[i] = v; }
void track_tune_key(int k)   /* 0..7 = setting k/2, - (even) / + (odd); 8 = reset */
{
    void port_toast(const char *s);
    static const char *nm[4] = { "Sun shadows", "Sky occlusion / bounce (GI)", "Sky light in the shade", "Road reflections" };
    static char t[96];
    if (k == 8) { for (int i = 0; i < 4; i++) tk_v[i] = -1; sky_tune_save(); port_toast("Track settings back to the ini values (saved)"); LOG("sky: picture %08x track settings reset", sky_key); return; }
    int i = k >> 1; float v = tk_v[i] >= 0 ? tk_v[i] : tk_def[i];
    v += (k & 1) ? 0.05f : -0.05f; if (v < 0) v = 0; if (v > 1) v = 1;
    tk_v[i] = v; sky_tune_save();
    snprintf(t, sizeof t, "%s %.2f (saved for this track)", nm[i], v); port_toast(t);
    LOG("sky: picture %08x %s %.2f", sky_key, nm[i], v);
}
void sun_noshadow_key(void)
{
    void port_toast(const char *s);
    sun_noshadow ^= 1; sky_tune_save();
    port_toast(sun_noshadow ? "Sun shadows OFF on this track (saved)" : "Sun shadows ON on this track (saved)");
    LOG("sky: picture %08x sun shadows %s (by hand)", sky_key, sun_noshadow ? "off" : "on");
}
