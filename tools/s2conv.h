/* s2conv.h: Screamer 1 (1995) and Screamer Rally (1997) tracks and cars converted, on the player's PC and from the
 * player's own CDs, to the formats of Screamer 2's 3Dfx version. C version of the project's Python tools
 * (s1_convert, s1_data, sr_convert, s1_preview): same output, byte for byte. No game data in here.
 *
 * Archive (all three games): data, then an index (names xor 3Ah padded to 16, then offset, packed size, size, flags:
 * bit 1 packed, bit 0 text), the last dword = index size. */
#include <math.h>

typedef struct { uint8_t *p; size_t n, cap; } Buf;
static void b_need(Buf *b, size_t n) { if (b->cap < n) { b->cap = n * 3 / 2 + 256; b->p = realloc(b->p, b->cap); if (!b->p) die("out of memory"); } }
static void b_add(Buf *b, const void *d, size_t n) { b_need(b, b->n + n); if (d) memcpy(b->p + b->n, d, n); else memset(b->p + b->n, 0, n); b->n += n; }
static void b_u32(Buf *b, uint32_t v) { b_add(b, &v, 4); }
/* every read / write is checked: another edition of a game must give a message, not a crash */
static const uint8_t *at(const Buf *b, size_t o, size_t n) { if (o > b->n || n > b->n - o) die("unexpected data in the game files (offset %lu of %lu): is this another edition of the game?", (unsigned long)o, (unsigned long)b->n); return b->p + o; }
static uint32_t u32(const Buf *b, size_t o) { uint32_t v; memcpy(&v, at(b, o, 4), 4); return v; }
static int32_t i32(const Buf *b, size_t o) { return (int32_t)u32(b, o); }
static uint16_t u16(const Buf *b, size_t o) { uint16_t v; memcpy(&v, at(b, o, 2), 2); return v; }
static int16_t i16(const Buf *b, size_t o) { return (int16_t)u16(b, o); }
static void w32(Buf *b, size_t o, uint32_t v) { at(b, o, 4); memcpy(b->p + o, &v, 4); }
static void w16(Buf *b, size_t o, uint32_t v) { uint16_t s = (uint16_t)v; at(b, o, 2); memcpy(b->p + o, &s, 2); }

/* ---------------------------------------------------------------- archives */
typedef struct { char name[32]; uint32_t cs, us, fl; Buf raw; } Ent;   /* raw: a view into the archive, or an own buffer */
typedef struct { Ent e[256]; int n; } SArc;
static void upper(char *s) { for (; *s; s++) if (*s >= 'a' && *s <= 'z') *s -= 32; }
static void arc_read(const Buf *f, SArc *a)
{
    a->n = 0; uint32_t n = u32(f, f->n < 4 ? f->n : f->n - 4); if (n > f->n - 4) die("not a Screamer archive");
    size_t t = f->n - 4 - n, i = 0;
    for (;;) {
        size_t k = i; char nm[32]; int l = 0;
        while (k < n && (*at(f, t + k, 1) ^ 0x3a)) { if (l < 31) nm[l++] = (char)(*at(f, t + k, 1) ^ 0x3a); k++; }
        nm[l] = 0; if (!l) break;
        k = i + ((k - i + 16) & ~(size_t)15); if (a->n == 256) die("archive: too many entries");
        Ent *e = &a->e[a->n++]; memcpy(e->name, nm, 32); uint32_t off = u32(f, t + k); e->cs = u32(f, t + k + 4); e->us = u32(f, t + k + 8); e->fl = u32(f, t + k + 12);
        e->raw.p = (uint8_t *)at(f, off, e->cs); e->raw.n = e->cs; e->raw.cap = 0; i = k + 16;
    }
}
static void arc_write(const SArc *a, const char *path)
{
    Buf ix = { 0 }; uint32_t pos = 0; FILE *f = fopen(path, "wb"); if (!f) die("cannot write %s", path);
    for (int i = 0; i < a->n; i++) {
        const Ent *e = &a->e[i]; if (e->raw.n && fwrite(e->raw.p, 1, e->raw.n, f) != e->raw.n) die("cannot write %s (disk full?)", path);
        for (const char *s = e->name;; s++) { uint8_t c = (uint8_t)*s ^ 0x3a; b_add(&ix, &c, 1); if (!*s) break; }
        b_add(&ix, NULL, ((ix.n + 15) & ~(size_t)15) - ix.n);
        b_u32(&ix, pos); b_u32(&ix, e->cs); b_u32(&ix, e->us); b_u32(&ix, e->fl); pos += (uint32_t)e->raw.n;
    }
    b_u32(&ix, 0x3a); b_add(&ix, NULL, 28); uint32_t n = (uint32_t)ix.n; b_u32(&ix, n);
    if (fwrite(ix.p, 1, ix.n, f) != ix.n || fclose(f)) die("cannot write %s (disk full?)", path);
    free(ix.p);
}
/* LZW: codes LSB first, 9 bits growing to 12, 100h = reset, 101h = end, first new code 102h, none added after a reset */
static Buf unlzw(const Buf *s, uint32_t size)
{
    static uint16_t pre[4096]; static uint8_t ch[4096], st[4100]; Buf o = { 0 }; b_need(&o, size + 4200);
    size_t pos = 0, nbits = s->n * 8; int width = 9, limit = 0x200, nxt = 0x102, old = 0; uint8_t fin = 0;
#define CODE() (cb = pos >> 3, cv = 0, memcpy(&cv, s->p + cb, s->n - cb < 3 ? s->n - cb : 3), cv >>= pos & 7, pos += width, (int)(cv & ((1u << width) - 1)))
    size_t cb; uint32_t cv;
    while (o.n < size && pos < nbits) {
        int c = CODE(); if (c == 0x101) break;
        if (c == 0x100) { width = 9; limit = 0x200; nxt = 0x102; if (pos >= nbits) break; c = CODE(); old = c; fin = (uint8_t)c; b_add(&o, &fin, 1); continue; }
        int inc = c, k = 0; if (c >= nxt) { st[k++] = fin; c = old; }
        while (c > 0xff) { if (k > 4098 || c > 4095) die("damaged data in the game files"); st[k++] = ch[c]; c = pre[c]; }
        fin = (uint8_t)c; st[k++] = fin; while (k) b_add(&o, &st[--k], 1);
        if (nxt < 4096) { pre[nxt] = (uint16_t)old; ch[nxt] = fin; }
        nxt++; old = inc; if (nxt >= limit && width != 12) { width++; limit *= 2; }
    }
    if (o.n > size) o.n = size; return o;
}
static Buf lzw(const Buf *d)
{
    static uint16_t tab[4096][256]; memset(tab, 0, sizeof tab); Buf o = { 0 }; uint32_t bits = 0; int nb = 0, width = 9, limit = 0x200;
#define PUT(c) do { bits |= (uint32_t)(c) << nb; nb += width; while (nb >= 8) { uint8_t b_ = (uint8_t)bits; b_add(&o, &b_, 1); bits >>= 8; nb -= 8; } } while (0)
    PUT(0x100); int nxt = 0x102, cnt = 0, first = 1;
    if (d->n) {
        int w = d->p[0];
        for (size_t i = 1; i < d->n; i++) {
            int c = d->p[i]; if (tab[w][c]) { w = tab[w][c]; continue; }
            PUT(w); if (first) first = 0; else { nxt++; if (nxt >= limit && width != 12) { width++; limit *= 2; } }
            if (nxt < 4096 && cnt < 4096 - 0x102) tab[w][c] = (uint16_t)(0x102 + cnt++);
            w = c;
        }
        PUT(w); if (!first) { nxt++; if (nxt >= limit && width != 12) { width++; limit *= 2; } }
    }
    PUT(0x101); if (nb) { uint8_t b = (uint8_t)bits; b_add(&o, &b, 1); }
    return o;
}
static Buf unpack(const Ent *e) { if (e->fl & 2) return unlzw(&e->raw, e->us); Buf b = { 0 }; b_add(&b, e->raw.p, e->raw.n); return b; }
static const Ent *arc_find(const SArc *a, const char *name) { for (int i = 0; i < a->n; i++) if (!_stricmp(a->e[i].name, name)) return &a->e[i]; return NULL; }
static Buf arc_get(const SArc *a, const char *name) { const Ent *e = arc_find(a, name); if (!e) die("%s is missing in the game files", name); return unpack(e); }
static void ent_set(Ent *e, Buf d) { e->raw = d; e->cs = e->us = (uint32_t)d.n; e->fl = 0; }
static int ends(const char *s, const char *t) { size_t a = strlen(s), b = strlen(t); return a >= b && !_stricmp(s + a - b, t); }

/* ---------------------------------------------------------------- Screamer 1 graphics (GFX\MAPnH.DAT) */
static uint32_t rgb565(const Buf *col, int i) { const uint8_t *c = at(col, 3 * (size_t)i, 3); return (uint32_t)((c[0] * 4 >> 3) << 11 | (c[1] * 4 >> 2) << 5 | (c[2] * 4 >> 3)); }
static int in_list(const uint32_t *l, int n, uint32_t v) { for (int i = 0; i < n; i++) if (l[i] == v) return 1; return 0; }
static int s1_parts(const Buf *m, uint32_t *out, int levels)   /* offsets of the parts of a Screamer 1 model */
{
    int n = 0; for (int L = 0; L < levels; L++) for (int k = 0; k < 13; k++) { uint32_t v = u32(m, 0x18 + 0x104 * L + 4 * k); if (v && !in_list(out, n, v)) out[n++] = v; }
    return n;
}
static int part_polys(const Buf *m, uint32_t p, uint32_t *out)   /* its polygons, first-seen order over the 16 lists */
{
    static uint8_t seen[32768]; int n = 0;
    for (int k = 0; k < 16; k++) { uint32_t o = p + u32(m, p + 0x28 + 4 * k);
        for (int j = 0; j < 4096; j++) { int x = i16(m, o + 2 * j); if (x <= 0) break; if (!seen[x]) { seen[x] = 1; out[n++] = (uint32_t)x; } } }
    for (int i = 0; i < n; i++) seen[out[i]] = 0;
    return n;
}
static uint32_t polys_[32768];
/* model header: 3 levels of 65 part slots (330h bytes) -> 3 of 13 (C8h); offsets - 268h */
static void s1_header(const Buf *m, Buf *out)
{
    size_t h = out->n; b_add(out, at(m, 0, 0x18), 0x18); b_add(out, NULL, 0xc8 - 0x18);
    for (int L = 0; L < 3; L++) {
        for (int k = 0; k < 13; k++) { uint32_t v = u32(m, 0x18 + 0x104 * L + 4 * k); w32(out, h + 0x18 + 0x34 * L + 4 * k, v ? v - 0x268 : 0); }
        for (int k = 13; k < 65; k++) if (u32(m, 0x18 + 0x104 * L + 4 * k)) die("a model with more than 13 parts");
    }
    w32(out, h + 0xbc, u32(m, 0x324)); w32(out, h + 0xc0, u32(m, 0x328));
}
static Buf conv_unr(const Buf *d, const Buf *mlb, const Buf *col)
{
    uint32_t size = u32(d, 0), n = u32(d, 4), base = 8 + 4 * n; Buf body = { 0 }, offs = { 0 };
    for (uint32_t i = 0; i < n; i++) {
        uint32_t a = u32(d, 8 + 4 * i), z = i + 1 < n ? u32(d, 12 + 4 * i) : size; if (z < a) die("unexpected model table");
        Buf m = { (uint8_t *)at(d, base + a, z - a), z - a, 0 }; uint32_t parts[39]; int np = s1_parts(&m, parts, 3);
        b_u32(&offs, (uint32_t)body.n); size_t start = body.n; s1_header(&m, &body); b_add(&body, at(&m, 0x330, m.n - 0x330), m.n - 0x330);
        size_t r = start + 0xc8 - 0x330;   /* a model offset x (>= 330h) is at r + x in body */
        for (int q = 0; q < np; q++) { uint32_t p = parts[q]; static const int f[3] = { 0x0c, 0x1c, 0x24 };
            for (int k = 0; k < 3; k++) { uint32_t v = u32(&m, p + f[k]); if (v && v != 0xffffffff) w32(&body, r + p + f[k], v - 0x268); }
            int c = part_polys(&m, p, polys_);
            for (int k = 0; k < c; k++) { uint32_t x = polys_[k], w = u16(&m, p + x + 4);
                w16(&body, r + p + x + 4, (w & ~15u) << 1 | (w & 15));   /* the 3Dfx texture table has its records in pairs */
                if (u32(mlb, 16 * (w >> 4)) == 0x80) w16(&body, r + p + x + 2, rgb565(col, *at(&m, p + x + 2, 1))); }   /* flat colour */
        }
    }
    Buf o = { 0 }; b_u32(&o, (uint32_t)body.n); b_u32(&o, n); b_add(&o, offs.p, offs.n); b_add(&o, body.p, body.n); free(body.p); free(offs.p); return o;
}
static uint8_t *grass_models(const Buf *u, const Buf *mlb, const Buf *col)   /* models whose polygons are mostly green pictures */
{
    uint32_t n = u32(u, 4), base = 8 + 4 * n; uint8_t *out = calloc(n + 1, 1);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t a = u32(u, 8 + 4 * i), z = i + 1 < n ? u32(u, 12 + 4 * i) : u32(u, 0); Buf m = { (uint8_t *)at(u, base + a, z - a), z - a, 0 };
        uint32_t parts[39]; int np = s1_parts(&m, parts, 1), g = 0, t = 0;
        for (int q = 0; q < np; q++) { int c = part_polys(&m, parts[q], polys_);
            for (int k = 0; k < c; k++) { uint32_t fo = u32(mlb, 16 * (u16(&m, parts[q] + polys_[k] + 4) >> 4) + 4); t++;
                if (fo) { const uint8_t *cc = at(col, 3 * (u32(mlb, fo + 4) & 255), 3); if (cc[1] > cc[0] * 1.12 && cc[1] > cc[2] * 1.12) g++; } } }
        if (t && g > t / 2.0) out[i] = 1;
    }
    return out;
}
static void conv_mmp(Buf *d, const uint8_t *grass, uint32_t ngrass)   /* world grid: S1's list 4 cleared, surfaces 36 road / 27 grass / 39 scenery */
{
    for (int r = 0; r < 256; r++) { uint32_t ro = u32(d, 4 * r); if (ro == 0xffffffff) continue;
        for (int c = 0; c < 256; c++) { uint32_t co = u32(d, ro + 4 * c); if (co == 0xffffffff) continue;
            w32(d, co + 0x24, 0);
            for (int L = 0; L < 2; L++) { uint32_t l = u32(d, co + 4 * L), n = u32(d, co + 0x14 + 4 * L);
                for (uint32_t i = 0; i < n; i++) { uint32_t o = l + 0x40 * i, mi = u32(d, o); w32(d, o + 0x3c, L ? 39 : mi < ngrass && grass[mi] ? 27 : 36); } } } }
}
typedef struct { uint32_t o, w, h, to; } Wide;
static Buf conv_mlb(const Buf *d)   /* textures: records in pairs, offsets moved; pictures beyond Glide's 8:1 widened */
{
    uint32_t n = u32(d, 4) / 16, delta = 16 * n; Buf rec = { 0 }, b = { 0 }; b_add(&rec, at(d, 0, 16 * n), 16 * n); b_add(&b, at(d, 16 * n, d->n - 16 * n), d->n - 16 * n);
#define R(i, k) u32(&rec, 16 * (i) + 4 * (k))
    for (uint32_t i = 0; i < n; i++) { uint32_t q = R(i, 1); if (!q) continue; uint32_t j = 0; while (j < i && R(j, 1) != q) j++; if (j < i) continue;
        q -= 16 * n; uint32_t c = u32(&b, q); for (uint32_t k = 0; k < c; k++) w32(&b, q + 8 + 4 * k, u32(&b, q + 8 + 4 * k) + delta); }
    static Wide wd[8192]; int nwd = 0; static uint32_t done[4096]; int nd = 0; static struct { uint32_t at, h, x; } sh[1024]; int ns = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = R(i, 2), h = R(i, 3), mx = w > h ? w : h, mn = w > h ? h : w; if (!R(i, 1) || !w || !h || w > 256 || h > 256 || mx <= 8 * mn) continue;
        uint32_t w2 = w < h ? (h + 7) / 8 : w, h2 = w < h ? h : (w + 7) / 8, q = R(i, 1) + delta - 32 * n;
        w32(&rec, 16 * i + 8, w2); w32(&rec, 16 * i + 12, h2);
        if (in_list(done, nd, q)) continue; if (nd == 4096) die("too many textures"); done[nd++] = q;
        uint32_t c = u32(&b, q);
        for (uint32_t k = 0; k < c; k++) { uint32_t o = u32(&b, q + 8 + 4 * k); int j = 0; while (j < nwd && !(wd[j].o == o && wd[j].w == w && wd[j].h == h)) j++;
            if (j == nwd) { int s = 0; while (s < ns && !(sh[s].h >= h2 && sh[s].x + w2 <= 256)) s++;
                if (s == ns) { if (ns == 1024) die("too many textures"); sh[ns].at = (uint32_t)b.n; sh[ns].h = h2; sh[ns++].x = 0; b_add(&b, NULL, 256 * h2); }
                uint32_t to = sh[s].at + sh[s].x, src = o - 32 * n; sh[s].x += w2;
                for (uint32_t y = 0; y < h2; y++) for (uint32_t x = 0; x < w2; x++) b.p[to + 256 * y + x] = *at(&b, src + y * h / h2 * 256 + x * w / w2, 1);
                if (nwd == 8192) die("too many textures"); wd[nwd].o = o; wd[nwd].w = w; wd[nwd].h = h; wd[nwd++].to = 32 * n + to; }
            w32(&b, q + 8 + 4 * k, wd[j].to); }
    }
    Buf o = { 0 }; for (uint32_t i = 0; i < n; i++) { if (R(i, 1)) w32(&rec, 16 * i + 4, R(i, 1) + delta); b_add(&o, rec.p + 16 * i, 16); b_add(&o, NULL, 16); }
#undef R
    b_add(&o, b.p, b.n); free(b.p); free(rec.p); return o;
}
static Buf hic_from_col(const Buf *col, uint32_t head1, int rows)
{
    Buf o = { 0 }; b_u32(&o, 512u * rows); b_u32(&o, head1); for (int r = 0; r < rows; r++) for (int i = 0; i < 256; i++) { uint16_t v = (uint16_t)rgb565(col, i); b_add(&o, &v, 2); } return o;
}
static Buf sky_rgb565(const Buf *d)   /* PCX 512 x 256, 8 bits, palette at the end -> RGB565 */
{
    int w = u16(d, 8) - u16(d, 4) + 1, h = u16(d, 10) - u16(d, 6) + 1, bpl = u16(d, 66); if (w != 512 || h != 256 || bpl < w || d->n < 900 || d->p[d->n - 769] != 0x0c) die("unexpected sky picture");
    const uint8_t *pal = d->p + d->n - 768; Buf x = { 0 }, o = { 0 }; size_t i = 128;
    while (x.n < (size_t)bpl * h) { uint8_t b = *at(d, i++, 1); int c = 1; if (b >= 0xc0) { c = b & 0x3f; b = *at(d, i++, 1); } while (c--) b_add(&x, &b, 1); }
    for (int y = 0; y < h; y++) for (int k = 0; k < w; k++) { const uint8_t *p = pal + 3 * x.p[y * bpl + k]; uint16_t v = (uint16_t)(p[0] >> 3 << 11 | p[1] >> 2 << 5 | p[2] >> 3); b_add(&o, &v, 2); }
    free(x.p); return o;
}
static void map_name(const char *nm, int k, char *out)   /* MAP1.xxx -> MAPk.xxx, CAMERAS1 -> CAMERASk */
{
    snprintf(out, 40, "%s", nm); upper(out); char *q = strstr(out, "MAP1"); if (q) q[3] = (char)('0' + k); q = strstr(out, "CAMERAS1"); if (q) q[7] = (char)('0' + k);
}
static void s1_graphics(const Buf *s2f, const Buf *s1f, int k, const char *out)
{
    static SArc a, s; arc_read(s2f, &a); arc_read(s1f, &s); char nm[40]; snprintf(nm, 40, "MAP%d.COL", k); Buf col = arc_get(&s, nm);
    snprintf(nm, 40, "MAP%d.MLB", k); Buf mlb = arc_get(&s, nm); snprintf(nm, 40, "MAP%d.UNR", k); Buf unr = arc_get(&s, nm); uint8_t *grass = grass_models(&unr, &mlb, &col);
    for (int i = 0; i < a.n; i++) { Ent *e = &a.e[i]; map_name(e->name, k, nm); const Ent *q = arc_find(&s, nm);
        if (q && ends(nm, ".UNR")) ent_set(e, conv_unr(&unr, &mlb, &col));
        else if (q && ends(nm, ".MLB")) ent_set(e, conv_mlb(&mlb));
        else if (q && ends(nm, ".MMP")) { Buf m = unpack(q); conv_mmp(&m, grass, u32(&unr, 4)); ent_set(e, m); }
        else if (q && ends(nm, ".BCK")) { Buf p = unpack(q); ent_set(e, sky_rgb565(&p)); free(p.p); }
        else if (ends(nm, ".HIC") && strncmp(nm, "MISC", 4)) { Buf h = unpack(e); ent_set(e, hic_from_col(&col, u32(&h, 4), 74)); free(h.p); } }
    arc_write(&a, out); for (int i = 0; i < a.n; i++) if (a.e[i].raw.cap) free(a.e[i].raw.p); free(col.p); free(mlb.p); free(unr.p); free(grass);
}

/* ---------------------------------------------------------------- Screamer 1 track logic (DATA\MAPn.DAT) */
#define M_PI_ 3.14159265358979323846
typedef struct { int32_t v[14]; } SPt;   /* 1, x, z, kind, next, in-handle x z, 0, out-handle x z, 0 0 0 0 */
typedef struct { double x, z; } V2;
typedef struct { double s, c; } Sum;   /* compensated sum, as Python's sum() */
static void sum_add(Sum *t, double x) { double r = t->s + x; if (fabs(t->s) >= fabs(x)) t->c += (t->s - r) + x; else t->c += (x - r) + t->s; t->s = r; }
static double sum_get(const Sum *t) { return t->c && isfinite(t->c) ? t->s + t->c : t->s; }
static double pymod(double a, double m) { double r = fmod(a, m); if (r && (m < 0) != (r < 0)) r += m; return r; }
static Buf spl(const SPt *p, int n) { Buf o = { 0 }; b_u32(&o, (uint32_t)n); b_u32(&o, 0);
    for (int i = 0; i < n; i++) { int32_t q[14] = { 1, p[i].v[1], p[i].v[2], p[i].v[3], (i + 1) % n, p[i].v[5], p[i].v[6], 0, p[i].v[8], p[i].v[9], 0, 0, 0, 0 }; b_add(&o, q, 56); } return o; }
static SPt *spl_read(const Buf *d, int *n) { *n = i32(d, 0); if (*n < 1 || *n > 100000) die("unexpected track line"); SPt *p = malloc(sizeof *p * *n); memcpy(p, at(d, 8, 56 * (size_t)*n), 56 * (size_t)*n); return p; }
static SPt *opp_line(const Buf *d, int *n)   /* line 0 in route order (a chain by "next"), kinds cleared */
{
    int m, k = 0; SPt *p = spl_read(d, &m), *o = malloc(sizeof *o * m); uint8_t *s = calloc(m, 1);
    for (int j = 0; j >= 0 && j < m && !s[j]; j = p[j].v[4]) { s[j] = 1; o[k] = p[j]; o[k++].v[3] = 0; }
    free(p); free(s); *n = k; return o;
}
static V2 *bez_line(const SPt *p, int n, int *cnt)
{
    V2 *o = malloc(sizeof *o * 16 * n); int c = 0;
    for (int i = 0; i < n; i++) { const int32_t *a = p[i].v, *b = p[(i + 1) % n].v; double P[4][2] = { { a[1], a[2] }, { a[8], a[9] }, { b[5], b[6] }, { b[1], b[2] } };
        for (int k = 0; k < 16; k++) { double t = k / 16.0, m = 1 - t, r[2]; for (int j = 0; j < 2; j++) r[j] = pow(m, 3) * P[0][j] + 3 * m * m * t * P[1][j] + 3 * m * t * t * P[2][j] + pow(t, 3) * P[3][j]; o[c].x = r[0]; o[c++].z = r[1]; } }
    *cnt = c; return o;
}
static double heading(const V2 *l, int N, int j) { return atan2(l[(j + 1) % N].x - l[j % N].x, l[(j + 1) % N].z - l[j % N].z); }
typedef struct { int i, kind, x, z; } Sign;
static void sign_kind(const V2 *l, int N, Sign *s)   /* its place on the line and the turn after it: 0 right, 1 left, + 2 hard */
{
    double best = 0; int i = 0; for (int j = 0; j < N; j++) { double a = pow(l[j].x - s->x, 2) + pow(l[j].z - s->z, 2); if (!j || a < best) { best = a; i = j; } }
    double *D = malloc(sizeof *D * 2 * N), *T = D + N, dist = 0, tot = 0, prev = heading(l, N, i), mx = 0; int n = 0, b = 0;
    for (int j = i; dist < 24000 && j < i + N; j++) { double h = heading(l, N, j); tot += pymod(h - prev + M_PI_, 2 * M_PI_) - M_PI_; prev = h; D[n] = dist; T[n++] = tot; dist += hypot(l[(j + 1) % N].x - l[j % N].x, l[(j + 1) % N].z - l[j % N].z); }
    for (int a = 0; a < n && D[a] <= 16000; a++) { if (b < a) b = a; while (b + 1 < n && D[b + 1] - D[a] <= 8000) b++; double t = T[b] - T[a]; if (fabs(t) > fabs(mx)) mx = t; }
    free(D); s->i = i; s->kind = (mx < 0 ? 0 : 1) + (fabs(mx * (180.0 / M_PI_)) >= 40 ? 2 : 0);
}
static int auto_signs(const V2 *l, int N0, Sign *out, int max)   /* a sign before each corner of the race line */
{
    const int step = 500, W = 14000 / 500; V2 *p = malloc(sizeof *p * 400000); int N = 0, n = 0; p[N++] = l[0]; double acc = 0;
    for (int i = 1; i <= N0; i++) { V2 a = l[i - 1], b = l[i % N0]; double L = hypot(b.x - a.x, b.z - a.z);
        while (acc + L >= step && L > 0) { double t = (step - acc) / L; a.x = a.x + (b.x - a.x) * t; a.z = a.z + (b.z - a.z) * t; if (N < 400000) p[N++] = a; L -= step - acc; acc = 0; }
        acc += L; }
    double *hd = malloc(sizeof *hd * 3 * N), *dh = hd + N, *tn = dh + N;
    for (int j = 0; j < N; j++) hd[j] = heading(p, N, j);
    for (int j = 0; j < N; j++) dh[j] = pymod(hd[(j + 1) % N] - hd[j] + M_PI_, 2 * M_PI_) - M_PI_;
    for (int j = 0; j < N; j++) { Sum s = { 0 }; for (int k = 0; k < W; k++) sum_add(&s, dh[(j + k) % N]); tn[j] = fabs(sum_get(&s) * (180.0 / M_PI_)); }
    double last = -1e9;
    for (int j = 0; j < N; j++) if ((double)j * step - last >= 9000 && tn[j] >= 30) {
        int k = ((j - 5) % N + N) % N; if (n < max) { out[n].x = (int)rint(p[k].x); out[n++].z = (int)rint(p[k].z); } last = (double)j * step; while (j < N && tn[j] >= 10) j++; }
    free(p); free(hd); return n;
}
static Buf conv_dir(const Buf *opp)
{
    int m, N; SPt *o = opp_line(opp, &m); V2 *l = bez_line(o, m, &N); Sign s[256]; int n = auto_signs(l, N, s, 256); if (!n) die("no corner found on a track");
    for (int i = 0; i < n; i++) sign_kind(l, N, &s[i]);
    for (int i = 1; i < n; i++) { Sign t = s[i]; int j = i; while (j && s[j - 1].i > t.i) { s[j] = s[j - 1]; j--; } s[j] = t; }
    SPt q[256]; for (int i = 0; i < n; i++) { int32_t v[14] = { 1, s[i].x, s[i].z, s[i].kind, 0, s[i].x, s[i].z, 0, s[i].x, s[i].z }; memcpy(q[i].v, v, 56); }
    free(o); free(l); return spl(q, n);
}
static Buf pth_birds(const Buf *d)   /* the 12 bird curves of England kept, the ground animations left out */
{
    int n = i32(d, 0), c = 0; size_t o = 4; Buf r = { 0 }; b_u32(&r, 12);
    for (int i = 0; i < n; i++) { size_t s = o; o += 0x64; for (int k = 0; k < 3; k++) o += 0x30 + 0x2c * (size_t)u32(d, o + 0x1c);
        char ch = (char)*at(d, s + 0xb, 1); if (ch && strchr("123456789abc", ch)) { b_add(&r, at(d, s, o - s), o - s); c++; } }
    if (o != d->n || c != 12) die("unexpected animation curves in the Screamer 2 files"); return r;
}
static Buf replace(Buf t, const char *a, const char *b)
{
    Buf o = { 0 }; size_t la = strlen(a), lb = strlen(b); for (size_t i = 0; i < t.n;) if (i + la <= t.n && !memcmp(t.p + i, a, la)) { b_add(&o, b, lb); i += la; } else b_add(&o, t.p + i++, 1); free(t.p); return o;
}
static Buf dtr_no_anims(const Buf *t)
{
    Buf o = { 0 }; int in = 0, first = 1;
    for (size_t i = 0; i <= t->n;) { size_t e = i; while (e < t->n && t->p[e] != '\n') e++; size_t a = i, z = e; while (a < z && isspace(t->p[a])) a++; while (z > a && isspace(t->p[z - 1])) z--;
        size_t l = z - a; const uint8_t *s = t->p + a; int skip = 0;
        if (l == 10 && !memcmp(s, "ANIMATIONS", 10)) in = 1; else if (in && l == 8 && !memcmp(s, "END_LIST", 8)) in = 0; else if (in && l >= 2 && s[0] == 's' && s[1] == '@') skip = 1;
        if (!skip) { if (!first) b_add(&o, "\n", 1); first = 0; b_add(&o, t->p + i, e - i); } i = e + 1; }
    return replace(replace(o, "d39     d103    d51", "d88     d124    d52"), "\n    d75", "\n    d24");
}
static void s1_logic(const Buf *s2f, const Buf *s1f, int k, const char *out)
{
    static SArc a, s; arc_read(s2f, &a); arc_read(s1f, &s); char nm[40], on[40]; snprintf(on, 40, "MAP%dOPP.SPL", k); Buf opp = arc_get(&s, on);
    for (int i = 0; i < a.n; i++) { Ent *e = &a.e[i]; map_name(e->name, k, nm); const Ent *q = arc_find(&s, nm); int n;
        if (ends(nm, "OPP.SPL")) { SPt *p = opp_line(&opp, &n); ent_set(e, spl(p, n)); free(p); }
        else if (q && ends(nm, "OST.SPL")) { Buf d = unpack(q); SPt *p = spl_read(&d, &n); for (int j = 0; j < n; j++) p[j].v[3] = 0; ent_set(e, spl(p, n)); free(p); free(d.p); }
        else if (ends(nm, "DIR.SPL")) ent_set(e, conv_dir(&opp));
        else if (ends(nm, "DAT.DTR")) { Buf d = unpack(e), t = dtr_no_anims(&d); uint32_t us = (uint32_t)t.n; ent_set(e, lzw(&t)); e->us = us; e->fl = 3; free(d.p); free(t.p); }
        else if (ends(nm, ".PTH")) { Buf d = unpack(e); ent_set(e, pth_birds(&d)); free(d.p); } }
    arc_write(&a, out); for (int i = 0; i < a.n; i++) if (a.e[i].raw.cap) free(a.e[i].raw.p); free(opp.p);
}

/* ---------------------------------------------------------------- Screamer 1 cars: a team's archive (CARStVD.DAT) */
static int tex_empty(const Buf *mlb, uint32_t r)   /* colour-key texture without a visible pixel */
{
    uint32_t t = u32(mlb, 16 * r), dp = u32(mlb, 16 * r + 4), w = u32(mlb, 16 * r + 8), h = u32(mlb, 16 * r + 12); if (t != 0x40 || !dp) return 0;
    for (uint32_t k = 0, c = u32(mlb, dp); k < c; k++) { uint32_t o = u32(mlb, dp + 8 + 4 * k); for (uint32_t y = 0; y < h; y++) { const uint8_t *p = at(mlb, o + 256 * y, w); for (uint32_t x = 0; x < w; x++) if (p[x]) return 0; } }
    return 1;
}
static int cmp_u32(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
static void conv_car(const Buf *m, const Buf *mlb, const Buf *col, Buf *mo, Buf *ml)
{
    uint32_t parts[39], used[256]; int np = s1_parts(m, parts, 3), nu = 0; qsort(parts, np, 4, cmp_u32);
    for (int q = 0; q < np; q++) { int c = part_polys(m, parts[q], polys_); for (int k = 0; k < c; k++) { uint32_t r = u16(m, parts[q] + polys_[k] + 4) >> 4; if (!in_list(used, nu, r) && !tex_empty(mlb, r)) { if (nu == 256) die("a car with too many textures"); used[nu++] = r; } } }
#define NEW(r) ({ int j_ = 0; while (j_ < nu && used[j_] != (r)) j_++; j_ < nu ? j_ + 1 : 0; })
    memset(mo, 0, sizeof *mo); s1_header(m, mo); b_add(mo, at(m, 0x330, m->n - 0x330), m->n - 0x330); size_t R = 0xc8 - 0x330;
    for (int q = 0; q < np; q++) { uint32_t p = parts[q]; static const int f[4] = { 0x0c, 0x1c, 0x20, 0x24 };
        for (int k = 0; k < 4; k++) { uint32_t v = u32(m, p + f[k]); if (v && v != 0xffffffff) w32(mo, R + p + f[k], v - 0x268); }
        int c = part_polys(m, p, polys_); for (int k = 0; k < c; k++) { uint32_t w = u16(m, p + polys_[k] + 4); int nw = NEW(w >> 4); if (nw) w16(mo, R + p + polys_[k] + 4, (uint32_t)(nw * 2) << 4 | (w & 15)); }
        for (int k = 0; k < 16; k++) { uint32_t o = p + u32(m, p + 0x28 + 4 * k), kn = 0, j = 0; int x; static int16_t keep[65536];
            while ((x = i16(m, o + 2 * j)) > 0) { if (NEW((uint32_t)u16(m, p + x + 4) >> 4)) keep[kn++] = (int16_t)x; if (++j == 65536) die("unexpected polygon list"); }
            for (uint32_t z = 0; z <= j; z++) w16(mo, R + o + 2 * z, (uint32_t)(z < kn ? keep[z] : x)); } }
#undef NEW
    int z0 = 1; long bd = -1; for (int i = 1; i < 256; i++) { long s = 0; for (int j = 0; j < 3; j++) { long t = *at(col, 3 * i + j, 1) - col->p[j]; s += t * t; } if (bd < 0 || s < bd) { bd = s; z0 = i; } }
    Buf tab = { 0 }, ds = { 0 }, px = { 0 }; b_add(&tab, NULL, 32 * (size_t)(nu + 2)); w32(&tab, 0, 0x80); uint32_t base = (uint32_t)tab.n, dsz = 0;
    for (int i = 0; i < nu; i++) if (u32(mlb, 16 * used[i] + 4)) dsz += 8 + 4 * 128;
    static struct { uint32_t o, opaque, to; } pl[4096]; int npl = 0;
    for (int i = 0; i < nu; i++) { uint32_t r = used[i], t = u32(mlb, 16 * r), dp = u32(mlb, 16 * r + 4), w = u32(mlb, 16 * r + 8), h = u32(mlb, 16 * r + 12), ri = 32 * (i + 1);
        w32(&tab, ri, t); w32(&tab, ri + 8, w); w32(&tab, ri + 12, h); if (!dp) continue;
        w32(&tab, ri + 4, base + (uint32_t)ds.n); uint32_t c = u32(mlb, dp); if (!c) die("a car texture without pictures"); b_u32(&ds, 128); b_u32(&ds, u32(mlb, dp + 4));
        for (uint32_t k = 0; k < 128; k++) { uint32_t o = u32(mlb, dp + 8 + 4 * (c == 1 || c == 2 || c == 4 || c == 8 ? k % c : 0)), op = t != 0x40; int j = 0; while (j < npl && !(pl[j].o == o && pl[j].opaque == op)) j++;
            if (j == npl) { if (npl == 4096) die("too many car textures"); size_t n = h ? (h - 1) * 256 + w : 0, s = px.n; b_add(&px, at(mlb, o < mlb->n ? o : mlb->n, 0), 0);
                size_t av = o < mlb->n ? mlb->n - o : 0; if (n > av) n = av; b_add(&px, mlb->p + o, n); if (op) for (size_t y = s; y < px.n; y++) if (!px.p[y]) px.p[y] = (uint8_t)z0;
                b_add(&px, NULL, (4 - px.n % 4) % 4); pl[npl].o = o; pl[npl].opaque = op; pl[npl++].to = base + dsz + (uint32_t)s; }
            b_u32(&ds, pl[j].to); } }
    memset(ml, 0, sizeof *ml); b_add(ml, tab.p, tab.n); b_add(ml, ds.p, ds.n); b_add(ml, px.p, px.n); free(tab.p); free(ds.p); free(px.p);
}

/* ---------------------------------------------------------------- Screamer Rally: same engine, other entry names */
static void sr_convert(const Buf *s2f, const Buf *srf, int k, const char *out)
{
    static SArc a, s; arc_read(s2f, &a); arc_read(srf, &s); uint8_t used[256] = { 0 };
    for (int i = 0; i < a.n; i++) { char u[40], c[3][48]; map_name(a.e[i].name, k, u); char *dot = strchr(u, '.'); int l = dot ? (int)(dot - u) : (int)strlen(u);
        snprintf(c[0], 48, "%s", u); snprintf(c[1], 48, "%.*sH%s", l, u, u + l); snprintf(c[2], 48, "%.*s0%s", l, u, u + l);
        for (int j = 0; j < (ends(u, ".BCK") ? 3 : 2); j++) { const Ent *q = arc_find(&s, c[j]); if (q) { char nm[32]; memcpy(nm, a.e[i].name, 32); a.e[i] = *q; memcpy(a.e[i].name, nm, 32); used[q - s.e] = 1; break; } } }
    for (int i = 0; i < s.n; i++) if (!used[i]) { if (a.n == 256) die("archive: too many entries"); a.e[a.n] = s.e[i]; upper(a.e[a.n++].name); }
    arc_write(&a, out);
}

/* ---------------------------------------------------------------- the converted world, for the pictures of the menus */
typedef struct { double v[6][3]; int uv[6][2], n, L; uint32_t mat, flat; } Poly;
typedef struct { Poly *p; int n, cap; } World;
typedef struct { int ok, w, h, key; uint32_t type, o; uint8_t avg[3]; const uint8_t *pal; } Tex;
static double SIN[2048];
static void rot(int a0, int a1, int a2, double r[9])
{
    double A = SIN[a0 & 2047], B = SIN[(a0 + 512) & 2047], C = SIN[a1 & 2047], D = SIN[(a1 + 512) & 2047], E = SIN[a2 & 2047], F = SIN[(a2 + 512) & 2047];
    r[0] = F * D - A * C * E; r[1] = B * E; r[2] = A * D * E + C * F; r[3] = -(A * C * F + D * E); r[4] = B * F; r[5] = A * D * F - C * E; r[6] = -B * C; r[7] = -A; r[8] = B * D;
}
static void xf(const double r[9], const int t[3], const double v[3], double o[3]) { for (int i = 0; i < 3; i++) o[i] = r[i] * v[0] + r[3 + i] * v[1] + r[6 + i] * v[2] + t[i]; }
static Poly *w_new(World *w) { if (w->n == w->cap) { w->cap = w->cap * 2 + 4096; w->p = realloc(w->p, sizeof *w->p * w->cap); if (!w->p) die("out of memory"); } return &w->p[w->n++]; }
static int cmp_int(const void *a, const void *b) { return cmp_u32(a, b); }
static void model_polys(const Buf *u, uint32_t m, World *out)
{
    static double vv[4096][3]; int parts = i32(u, m + 0x14); if (parts < 0) parts = 0; if (parts > 13) parts = 13;
    for (int s = 0; s < parts; s++) {
        uint32_t p0 = m + u32(u, m + 0x18 + 4 * s), plc = m + u32(u, p0 + 0x0c), off = 0; double r[9]; int t[3] = { i32(u, plc + 0x10), i32(u, plc + 0x14), i32(u, plc + 0x18) };
        rot(i32(u, plc + 4), i32(u, plc + 8), i32(u, plc + 12), r); for (int L = 0; L < 3 && !off; L++) off = u32(u, m + 0x18 + 0x34 * L + 4 * s); if (!off) continue;
        uint32_t part = m + off, vl = m + u32(u, part + 0x1c), uvl = m + u32(u, part + 0x24); int nv = 0;
        while (nv < 4096 && (size_t)vl + 6 * nv + 6 <= u->n) { int x = i16(u, vl + 6 * nv); if (x == 0x7fff) break; double v[3] = { x, i16(u, vl + 6 * nv + 2), i16(u, vl + 6 * nv + 4) }; xf(r, t, v, vv[nv++]); }
        int c = part_polys(u, part, polys_); qsort(polys_, c, 4, cmp_int);
        for (int k = 0; k < c; k++) { uint32_t q = part + polys_[k]; int n = i16(u, q + 6), bad = 0; if (n < 3 || n > 6) continue;
            int ix[6]; for (int j = 0; j < n; j++) { ix[j] = i16(u, q + 8 + 2 * j); if (ix[j] < 0 || ix[j] % 6 || ix[j] / 6 >= nv) bad = 1; } if (bad) continue;
            Poly *p = w_new(out); p->n = n; p->mat = u16(u, q + 4); p->flat = u16(u, q + 2); for (int j = 0; j < n; j++) { memcpy(p->v[j], vv[ix[j] / 6], 24); p->uv[j][0] = i16(u, uvl + ix[j]); p->uv[j][1] = i16(u, uvl + ix[j] + 2); } }
    }
}
static const char *first_name(const SArc *a, const char *ext, int no_misc) { for (int i = 0; i < a->n; i++) if (ends(a->e[i].name, ext) && !(no_misc && !_strnicmp(a->e[i].name, "MISC", 4))) return a->e[i].name; die("no %s in a track archive", ext); return NULL; }
static void ext_of(const char *nm, const char *ext, char *out) { snprintf(out, 40, "%s", nm); char *d = strrchr(out, '.'); snprintf(d, 6, "%s", ext); }
static World world_full(const SArc *a)
{
    if (!SIN[512]) for (int i = 0; i < 2048; i++) SIN[i] = sin(2 * M_PI_ * i / 2048);
    char un[40]; const char *mn = first_name(a, ".MMP", 0); ext_of(mn, ".UNR", un); Buf mmp = arc_get(a, mn), u = arc_get(a, un); World w = { 0 }; uint32_t nm = u32(&u, 4); World *cache = calloc(nm + 1, sizeof *cache); uint8_t *have = calloc(nm + 1, 1);
    for (int r = 0; r < 256; r++) { uint32_t ro = u32(&mmp, 4 * r); if (ro == 0xffffffff) continue;
        for (int c = 0; c < 256; c++) { uint32_t co = u32(&mmp, ro + 4 * c); if (co == 0xffffffff) continue;
            for (int L = 0; L < 2; L++) { uint32_t l = u32(&mmp, co + 4 * L), n = u32(&mmp, co + 0x14 + 4 * L); if (n > 4096) n = 4096;
                for (uint32_t i = 0; i < n; i++) { uint32_t o = l + 0x40 * i, mi = u32(&mmp, o); if (mi >= nm || (u32(&mmp, o + 4) & 0x8000)) continue;
                    if (!have[mi]) { have[mi] = 1; model_polys(&u, 8 + 4 * nm + u32(&u, 8 + 4 * mi), &cache[mi]); }
                    int t[3] = { i32(&mmp, o + 8), i32(&mmp, o + 12), i32(&mmp, o + 16) }; double R[9]; rot(i32(&mmp, o + 0x14), i32(&mmp, o + 0x18), i32(&mmp, o + 0x1c), R);
                    for (int k = 0; k < cache[mi].n; k++) { Poly *p = w_new(&w); *p = cache[mi].p[k]; p->L = L; for (int j = 0; j < p->n; j++) xf(R, t, cache[mi].p[k].v[j], p->v[j]); } } } } }
    for (uint32_t i = 0; i < nm; i++) free(cache[i].p); free(cache); free(have); free(mmp.p); free(u.p); return w;
}
static Tex *textures(const SArc *a, Buf *d, int *cnt)   /* d: the texture entry, kept for the pixels */
{
    static uint8_t (*pals)[768]; static int npal; char hn[40]; const char *mn = first_name(a, ".MLB", 1); ext_of(mn, ".HIC", hn); *d = arc_get(a, mn); Buf hic = arc_get(a, hn);
    npal = (int)((hic.n - 8) / 512); pals = malloc(768 * (size_t)npal); for (int r = 0; r < npal; r++) for (int i = 0; i < 256; i++) { uint32_t p = u16(&hic, 8 + 512 * r + 2 * i); pals[r][3 * i] = (uint8_t)((p >> 11 & 31) << 3); pals[r][3 * i + 1] = (uint8_t)((p >> 5 & 63) << 2); pals[r][3 * i + 2] = (uint8_t)((p & 31) << 3); }
    int n = (int)(u32(d, 4) / 16); Tex *t = calloc(n + 2, sizeof *t);
    for (int i = 0; i < n; i += 2) { uint32_t ty = u32(d, 16 * i), dp = u32(d, 16 * i + 4), w = u32(d, 16 * i + 8), h = u32(d, 16 * i + 12); if (!dp || dp + 12 > d->n || !w || !h || w > 256 || h > 256) continue;
        int row = i + 1 < n ? (int)(u32(d, 16 * i + 16) / 512) : 0; if (row >= npal) row = 0; uint32_t o = u32(d, dp + 8); if ((size_t)o + (h - 1) * 256 + w > d->n) continue;
        t[i].ok = 1; t[i].w = (int)w; t[i].h = (int)h; t[i].type = ty; t[i].key = ty == 0x40 || ty == 0x100 || ty == 0x120; t[i].o = o; t[i].pal = pals[row]; memcpy(t[i].avg, pals[row] + 3 * (u32(d, dp + 4) & 255), 3); }
    free(hic.p); *cnt = n; return t;
}
static const Tex *tex_of(const Tex *t, int n, uint32_t mat) { int i = (int)((mat >> 4) & ~1u); return i < n && t[i].ok ? &t[i] : NULL; }
static double sum3(double a, double b, double c) { Sum s = { 0 }; sum_add(&s, a); sum_add(&s, b); sum_add(&s, c); return sum_get(&s); }
static void write_preview(const World *w, const Tex *t, int nt, const char *out)   /* the small 3D model of the Time Attack list */
{
    double mn[3] = { 1e30, 1e30, 1e30 }, mx[3] = { -1e30, -1e30, -1e30 };
    for (int i = 0; i < w->n; i++) for (int j = 0; j < w->p[i].n; j++) { double q[3] = { -w->p[i].v[j][0], -w->p[i].v[j][1], w->p[i].v[j][2] }; for (int k = 0; k < 3; k++) { if (q[k] < mn[k]) mn[k] = q[k]; if (q[k] > mx[k]) mx[k] = q[k]; } }
    double c[3] = { (mn[0] + mx[0]) / 2, mn[1], (mn[2] + mx[2]) / 2 }, sp = mx[0] - mn[0] > mx[2] - mn[2] ? mx[0] - mn[0] : mx[2] - mn[2], sc = 2.0 / (sp > 1 ? sp : 1), sun[3] = { 0.45, 0.8, 0.35 }, sn = sqrt(sum3(0.45 * 0.45, 0.8 * 0.8, 0.35 * 0.35)); for (int i = 0; i < 3; i++) sun[i] /= sn;
    Buf o = { 0 }; b_add(&o, "S1PV", 4); b_u32(&o, 0); uint32_t cnt = 0;
    for (int i = 0; i < w->n; i++) { const Poly *p = &w->p[i]; const Tex *x = tex_of(t, nt, p->mat); static const uint8_t grey[3] = { 120, 120, 120 }; const uint8_t *col = x && x->type != 0x80 ? x->avg : grey;
        for (int k = 1; k < p->n - 1; k++) { int ix[3] = { 0, k, k + 1 }; double A[3][3]; for (int j = 0; j < 3; j++) { const double *v = p->v[ix[j]]; A[j][0] = (-v[0] - c[0]) * sc; A[j][1] = (-v[1] - c[1]) * sc; A[j][2] = (v[2] - c[2]) * sc; }
            double u[3], v[3]; for (int j = 0; j < 3; j++) { u[j] = A[1][j] - A[0][j]; v[j] = A[2][j] - A[0][j]; } double n[3] = { u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0] }, ln = sqrt(sum3(n[0] * n[0], n[1] * n[1], n[2] * n[2])); if (ln < 1e-12) continue;
            double f = 0.45 + 0.6 * (fabs(sum3(n[0] * sun[0], n[1] * sun[1], n[2] * sun[2])) / ln); for (int j = 0; j < 3; j++) for (int q = 0; q < 3; q++) { float g = (float)A[j][q]; b_add(&o, &g, 4); }
            uint8_t rgb[4] = { 0 }; for (int j = 0; j < 3; j++) { int z = (int)(col[j] * f); rgb[j] = (uint8_t)(z > 255 ? 255 : z); } b_add(&o, rgb, 4); cnt++; } }
    w32(&o, 4, cnt); write_file(out, o.p, o.n); free(o.p);
}

/* ---------------------------------------------------------------- the picture of a track's card: a view from the race
 * line, drawn here from the converted track (no game picture is distributed), put behind the card's frame */
#define PW 546   /* the card, and its picture area: from line PT to the bottom */
#define PH 834
#define PT 258
#define SS 2     /* drawn 2 x 2 times bigger, then averaged */
typedef struct { float x, y, z, u, v; } Vtx;
typedef struct { uint8_t *rgb; float *z; int w, h; float f; } View;
static void tri(View *w, const Vtx *a, const Vtx *b, const Vtx *c, const Tex *t, const Buf *d, const uint8_t *flat, float shade)
{
    const Vtx *q[3] = { a, b, c }; float sx[3], sy[3], iz[3], uz[3], vz[3];
    for (int i = 0; i < 3; i++) { iz[i] = 1 / q[i]->z; sx[i] = w->w * 0.5f + q[i]->x * w->f * iz[i]; sy[i] = w->h * 0.46f - q[i]->y * w->f * iz[i]; uz[i] = q[i]->u * iz[i]; vz[i] = q[i]->v * iz[i]; }
    float den = (sy[1] - sy[2]) * (sx[0] - sx[2]) + (sx[2] - sx[1]) * (sy[0] - sy[2]); if (fabsf(den) < 1e-6f) return;
    float mnx = fminf(sx[0], fminf(sx[1], sx[2])), mxx = fmaxf(sx[0], fmaxf(sx[1], sx[2])), mny = fminf(sy[0], fminf(sy[1], sy[2])), mxy = fmaxf(sy[0], fmaxf(sy[1], sy[2]));
    int x0 = mnx < 0 ? 0 : mnx > w->w ? w->w : (int)mnx, x1 = mxx < 0 ? -1 : mxx >= w->w - 1 ? w->w - 1 : (int)mxx + 1, y0 = mny < 0 ? 0 : mny > w->h ? w->h : (int)mny, y1 = mxy < 0 ? -1 : mxy >= w->h - 1 ? w->h - 1 : (int)mxy + 1;
    for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
        float px = x + 0.5f, py = y + 0.5f, l0 = ((sy[1] - sy[2]) * (px - sx[2]) + (sx[2] - sx[1]) * (py - sy[2])) / den, l1 = ((sy[2] - sy[0]) * (px - sx[2]) + (sx[0] - sx[2]) * (py - sy[2])) / den, l2 = 1 - l0 - l1;
        if (l0 < 0 || l1 < 0 || l2 < 0) continue;
        float z = l0 * iz[0] + l1 * iz[1] + l2 * iz[2]; int o = y * w->w + x; if (z <= w->z[o]) continue; uint8_t c[3];
        if (t) {
            float u = (l0 * uz[0] + l1 * uz[1] + l2 * uz[2]) / z / 256 * t->w - 0.5f, v = (l0 * vz[0] + l1 * vz[1] + l2 * vz[2]) / z / 256 * t->h - 0.5f;
            u = u < 0 ? 0 : u > t->w - 1 ? t->w - 1 : u; v = v < 0 ? 0 : v > t->h - 1 ? t->h - 1 : v; int ui = (int)u, vi = (int)v, u2 = ui + 1 < t->w ? ui + 1 : ui, v2 = vi + 1 < t->h ? vi + 1 : vi; float fu = u - ui, fv = v - vi;
            const uint8_t *p = d->p + t->o; int near_ = p[(int)(v + 0.5f) * 256 + (int)(u + 0.5f)]; if (t->key && !near_) continue;
            int ix[4] = { p[vi * 256 + ui], p[vi * 256 + u2], p[v2 * 256 + ui], p[v2 * 256 + u2] }; float k[4] = { (1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv };
            for (int j = 0; j < 3; j++) { float s = 0; for (int i = 0; i < 4; i++) s += k[i] * t->pal[3 * (t->key && !ix[i] ? near_ : ix[i]) + j]; c[j] = (uint8_t)(s * shade); }
        } else memcpy(c, flat, 3);
        w->z[o] = z; memcpy(w->rgb + 3 * o, c, 3); }
}
static int ground(const World *w, double x, double z, double *y)   /* the lowest road surface at (x, z) (y up) */
{
    int hit = 0;
    for (int i = 0; i < w->n; i++) { const Poly *p = &w->p[i]; if (p->L) continue;
        for (int k = 1; k < p->n - 1; k++) { const double *a = p->v[0], *b = p->v[k], *c = p->v[k + 1]; double den = (b[2] - c[2]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[2] - c[2]); if (fabs(den) < 1) continue;
            double l0 = ((b[2] - c[2]) * (x - c[0]) + (c[0] - b[0]) * (z - c[2])) / den, l1 = ((c[2] - a[2]) * (x - c[0]) + (a[0] - c[0]) * (z - c[2])) / den, l2 = 1 - l0 - l1; if (l0 < 0 || l1 < 0 || l2 < 0) continue;
            double q = l0 * a[1] + l1 * b[1] + l2 * c[1]; if (!hit || q < *y) *y = q; hit = 1; } }
    return hit;
}
/* at: place on the race line (0..1), up: height over the road, look: distance of the point looked at along the line */
static uint8_t *card_view(const SArc *a, const World *w, const Tex *t, int nt, const Buf *mlb, const Buf *opp, double at_, double up, double look)
{
    int m, N; SPt *o = opp_line(opp, &m); V2 *l = bez_line(o, m, &N); int i = (int)(at_ * N) % N, j = i; double dist = 0;
    while (dist < look) { dist += hypot(l[(j + 1) % N].x - l[j].x, l[(j + 1) % N].z - l[j].z); j = (j + 1) % N; if (j == i) break; }
    double y0 = 0, y1 = 0; if (!ground(w, l[i].x, l[i].z, &y0)) y0 = 0; if (!ground(w, l[j].x, l[j].z, &y1)) y1 = y0;
    double C[3] = { l[i].x, y0 + up, l[i].z }, F[3] = { l[j].x - C[0], y1 + up * 0.75 - C[1], l[j].z - C[2] }, n = sqrt(F[0] * F[0] + F[1] * F[1] + F[2] * F[2]); for (int k = 0; k < 3; k++) F[k] /= n;
    double R[3] = { F[2], 0, -F[0] }; n = hypot(R[0], R[2]); R[0] /= n; R[2] /= n; double U[3] = { F[1] * R[2], F[2] * R[0] - F[0] * R[2], -F[1] * R[0] };
    View v = { 0 }; v.w = PW * SS; v.h = (PH - PT) * SS; v.f = v.w * 0.85f; v.rgb = malloc(3 * (size_t)v.w * v.h); v.z = calloc((size_t)v.w * v.h, 4);
    Buf sky = arc_get(a, first_name(a, ".BCK", 0)); double yaw = atan2(F[0], F[2]), pitch = asin(F[1]);
    uint8_t low[3]; { long k[3] = { 0 }; for (int x = 0; x < 512; x++) { uint32_t c = u16(&sky, 2 * (255 * 512 + x)); k[0] += (c >> 11 & 31) << 3; k[1] += (c >> 5 & 63) << 2; k[2] += (c & 31) << 3; } for (int j = 0; j < 3; j++) low[j] = (uint8_t)(k[j] / 512); }   /* under the horizon: its last line's mean colour */
    for (int y = 0; y < v.h; y++) for (int x = 0; x < v.w; x++) {   /* the sky: its picture over 90 degrees, its bottom on the horizon */
        double ax = yaw + atan((x - v.w * 0.5) / v.f), ay = pitch + atan((v.h * 0.46 - y) / v.f); int sx = (int)floor(pymod(ax / (M_PI_ / 2), 1) * 512) & 511, sy = 255 - (int)(ay / (M_PI_ / 4) * 256); uint8_t *p = v.rgb + 3 * (y * v.w + x); if (sy > 255) { memcpy(p, low, 3); continue; } if (sy < 0) sy = 0;
        uint32_t c = u16(&sky, 2 * (size_t)(sy * 512 + sx)); p[0] = (uint8_t)((c >> 11 & 31) << 3); p[1] = (uint8_t)((c >> 5 & 63) << 2); p[2] = (uint8_t)((c & 31) << 3); }
    for (int q = 0; q < w->n; q++) { const Poly *p = &w->p[q]; const Tex *x = tex_of(t, nt, p->mat); if (x && x->type == 0x80) x = NULL; Vtx in[8], out[16]; int no = 0; const float nearz = 60;
        for (int k = 0; k < p->n; k++) { double d[3] = { p->v[k][0] - C[0], p->v[k][1] - C[1], p->v[k][2] - C[2] }; in[k].x = (float)(d[0] * R[0] + d[2] * R[2]); in[k].y = (float)(d[0] * U[0] + d[1] * U[1] + d[2] * U[2]); in[k].z = (float)(d[0] * F[0] + d[1] * F[1] + d[2] * F[2]); in[k].u = (float)p->uv[k][0]; in[k].v = (float)p->uv[k][1]; }
        for (int k = 0; k < p->n; k++) { const Vtx *A = &in[k], *B = &in[(k + 1) % p->n]; if (A->z >= nearz) out[no++] = *A;
            if ((A->z >= nearz) != (B->z >= nearz)) { float s = (nearz - A->z) / (B->z - A->z); Vtx r = { A->x + (B->x - A->x) * s, A->y + (B->y - A->y) * s, nearz, A->u + (B->u - A->u) * s, A->v + (B->v - A->v) * s }; out[no++] = r; } }
        if (no < 3) continue; uint8_t flat[3] = { (uint8_t)((p->flat >> 11 & 31) << 3), (uint8_t)((p->flat >> 5 & 63) << 2), (uint8_t)((p->flat & 31) << 3) };
        for (int k = 1; k < no - 1; k++) tri(&v, &out[0], &out[k], &out[k + 1], x, mlb, flat, 1.0f); }
    uint8_t *r = malloc(3 * PW * (PH - PT)); for (int y = 0; y < PH - PT; y++) for (int x = 0; x < PW; x++) for (int c = 0; c < 3; c++) { int s = 0; for (int k = 0; k < SS * SS; k++) s += v.rgb[3 * ((y * SS + k / SS) * v.w + x * SS + k % SS) + c]; r[3 * (y * PW + x) + c] = (uint8_t)(s / (SS * SS)); }
    free(v.rgb); free(v.z); free(sky.p); free(o); free(l); return r;
}
static void write_card(const uint8_t *pic, const Buf *frame, const char *out)   /* frame: 32-bit BMP with alpha, bottom line first */
{
    if (frame->n < 54 + 4 * PW * PH || i32(frame, 18) != PW || i32(frame, 22) != PH) die("installer files damaged (card frame)");
    Buf o = { 0 }; b_add(&o, frame->p, 54 + 4 * PW * PH);
    for (int y = PT; y < PH; y++) for (int x = 3; x < PW - 3; x++) { uint8_t *p = o.p + 54 + 4 * ((PH - 1 - y) * PW + x); const uint8_t *q = pic + 3 * ((y - PT) * PW + x); int al = p[3];
        for (int c = 0; c < 3; c++) p[c] = (uint8_t)((p[c] * al + q[2 - c] * (255 - al)) / 255); p[3] = 255; }
    write_file(out, o.p, o.n); free(o.p);
}
