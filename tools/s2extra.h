/* s2extra.h: the bonus content of s2install (--add): Screamer 1 (6 tracks, music) and Screamer Rally (7 tracks,
 * its cars, music), made from the player's own CDs. Everything is written into extra.tmp first and moved into place at
 * the end: a problem on the way leaves the installed game as it was. */
#include "s2extra_cd.h"
typedef struct { const char *id, *name, *cd, *tracks, *pre; int n; const ExtraFile *files; double at[8]; } Extra;   /* at: where the card's view is taken, 28ths of a lap */
static const Extra extras[2] = {
    { "S1", "Screamer", "SCREAM1", "s1_tracks", "S1C", 6, extra_s1, { 0, 15, 4, 3, 19, 18, 6 } },
    { "SR", "Screamer Rally", "SRALLY", "sr_tracks", "SRC", 7, extra_sr, { 0, 26, 19, 25, 1, 4, 20, 17 } } };
static const Extra *extra_of(const char *id) { for (int i = 0; i < 2; i++) if (!_stricmp(id, extras[i].id)) return &extras[i]; die("unknown bonus content %s", id); return NULL; }

static int iso_find(const uint8_t *pvd, const char *path, uint32_t *lba, uint32_t *size)
{
    uint32_t dl = *(uint32_t *)(pvd + 158), ds = *(uint32_t *)(pvd + 166);
    while (*path) {
        char part[64]; int k = 0; while (*path && *path != '\\') { if (k < 63) part[k++] = *path; path++; } part[k] = 0; if (*path) path++;
        if (ds > 1 << 20) return 0;
        uint8_t *d = malloc(ds + 2048); int hit = 0; for (uint32_t o = 0; o < ds; o += 2048) if (!read_sec_try((long)(dl + o / 2048), d + o)) { free(d); return 0; }
        for (uint32_t i = 0; i < ds && !hit;) { uint8_t l = d[i]; if (!l) { i = (i / 2048 + 1) * 2048; continue; }
            if (l < 34 || i + l > ds || 33 + d[i + 32] > l) break;
            char nm[64] = { 0 }; int nl = d[i + 32]; if (nl < 64) memcpy(nm, d + i + 33, nl); char *s = strchr(nm, ';'); if (s) *s = 0;
            if (!_stricmp(nm, part) && !(d[i + 25] & 2) == !*path) { dl = *(uint32_t *)(d + i + 2); ds = *(uint32_t *)(d + i + 10); hit = 1; } i += l; }
        free(d); if (!hit) return 0;
    }
    *lba = dl; *size = ds; return 1;
}
static Buf iso_read(const uint8_t *pvd, const char *path)
{
    uint32_t lba, size; if (!iso_find(pvd, path, &lba, &size)) die("the CD image is incomplete: %s is missing", path);
    Buf b = { 0 }; b_need(&b, size + 2048); for (uint32_t o = 0; o < size; o += 2048) read_sec((long)(lba + o / 2048), b.p + o); b.n = size; return b;
}
static Buf extra_read(const uint8_t *pvd, const Extra *x, const char *path)
{
    Buf b = iso_read(pvd, path); for (const ExtraFile *f = x->files; f->path; f++) if (!_stricmp(f->path, path)) {
        if (b.n != f->size) { printf("NOTE: %s is from another edition of the game\n", path); break; }
        Sha1 s; char h[41]; sha1_init(&s); sha1_update(&s, b.p, b.n); sha1_final(&s, h); if (strcmp(h, f->sha1)) die("the CD image is damaged: %s differs from the %s CD", path, x->name); }
    return b;
}
static Buf disk_read(const char *path)
{
    FILE *f = fopen(path, "rb"); if (!f) die("cannot read %s", path); Buf b = { 0 }; fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f); b_need(&b, (size_t)n + 1); b.n = fread(b.p, 1, (size_t)n, f); fclose(f); return b;
}
/* opens the bonus CD and checks it is the right game; returns the number of music tracks */
static int extra_open(const Extra *x, const char *img, uint8_t *pvd)
{
    char vol[33]; int music = open_image(img, pvd, vol); uint32_t l, s;
    for (const ExtraFile *f = x->files; f->path; f++) if (!iso_find(pvd, f->path, &l, &s)) {
        if (f == x->files) die("this CD is \"%s\", not %s", vol, x->name);
        die("the CD image is incomplete: %s is missing", f->path); }
    /* Screamer 1's archives are all at the root's GFX like Screamer 2's: a look inside tells them apart */
    if (x == &extras[0]) { static SArc a; Buf b = iso_read(pvd, "GFX\\MAP1H.DAT"); arc_read(&b, &a); if (!arc_find(&a, "AUTO00.3DX") || !arc_find(&a, "MAP1.COL")) die("this CD is \"%s\", not %s", vol, x->name); free(b.p); }
    return music;
}
/* the end of audio track i in its file, in sectors */
static long track_end(int i)
{
    if (i + 1 < ntrk && trk[i + 1].fileidx == trk[i].fileidx) return trk[i + 1].index1;
    if (drive_h != INVALID_HANDLE_VALUE) return drive_leadout;
    FILE *f = fopen(files[trk[i].fileidx], "rb"); if (!f) die("cannot open %s", files[trk[i].fileidx]); _fseeki64(f, 0, SEEK_END); long n = (long)(_ftelli64(f) / RAW); fclose(f); return n;
}
static long long music_bytes(void) { long long t = 0; for (int i = 0; i < ntrk; i++) if (trk[i].audio) t += (long long)(track_end(i) - trk[i].index1) * RAW; return t; }
static int raw_audio(long lba, int n, uint8_t *out)
{
    RAW_READ_INFO ri; ri.DiskOffset.QuadPart = (long long)lba * 2048; ri.SectorCount = n; ri.TrackMode = CDDA; DWORD got = 0;
    if (!DeviceIoControl(drive_h, IOCTL_CDROM_RAW_READ, &ri, sizeof ri, drive_buf, RAW * n, &got, NULL) || got != (DWORD)(RAW * n)) return 0;
    memcpy(out, drive_buf, (size_t)RAW * n); return 1;
}
/* the music tracks alone, in one file (the game reads nothing else from these discs) */
static void write_music(const char *dir, const char *name)
{
    char p[MAX_PATH], text[8192]; int tl = snprintf(text, sizeof text, "FILE \"%s.bin\" BINARY\n", name); snprintf(p, sizeof p, "%s\\%s.bin", dir, name); FILE *out = fopen(p, "wb"); if (!out) die("cannot write %s", p);
    long long total = music_bytes(), done = 0; long pos = 0; static uint8_t r[RAW * 20];
    for (int i = 0; i < ntrk; i++) { if (!trk[i].audio) continue; long a = trk[i].index1, e = track_end(i); if (e < a) die("cue sheet: track %d is outside its file", trk[i].number);
        tl += snprintf(text + tl, sizeof text - tl, "  TRACK %02d AUDIO\n    INDEX 01 %02ld:%02ld:%02ld\n", trk[i].number, pos / 4500, pos / 75 % 60, pos % 75);
        if (drive_h == INVALID_HANDLE_VALUE) { FILE *f = fopen(files[trk[i].fileidx], "rb"); if (!f) die("cannot open %s", files[trk[i].fileidx]); copy_range(f, (long long)a * RAW, (long long)(e - a) * RAW, out, &done, total); fclose(f); }
        else for (long l = a; l < e;) { int n = e - l < 20 ? (int)(e - l) : 20;
            if (!raw_audio(l, n, r)) { n = 1; if (!raw_audio(l, 1, r)) memset(r, 0, RAW); }
            if (fwrite(r, RAW, (size_t)n, out) != (size_t)n) die("cannot write the music (disk full?)"); l += n; done += (long long)n * RAW;
            static int last = -1; int pc = (int)(done * 100 / total); if (pc != last) { last = pc; printf("PROGRESS %d\n", pc); fflush(stdout); } }
        pos += e - a; }
    if (fclose(out)) die("cannot write the music (disk full?)"); snprintf(p, sizeof p, "%s\\%s.cue", dir, name); write_file(p, text, (size_t)tl);
}
static void rm_tree(const char *d)   /* extra.tmp and the folders this program made itself */
{
    char p[MAX_PATH]; WIN32_FIND_DATAA f; snprintf(p, sizeof p, "%s\\*", d); HANDLE h = FindFirstFileA(p, &f); if (h == INVALID_HANDLE_VALUE) return;
    do { if (!strcmp(f.cFileName, ".") || !strcmp(f.cFileName, "..")) continue; snprintf(p, sizeof p, "%s\\%s", d, f.cFileName);
         if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) rm_tree(p); else DeleteFileA(p); } while (FindNextFileA(h, &f));
    FindClose(h); RemoveDirectoryA(d);
}
static void copy_art(const char *kit, const char *sub, const char *name, const char *tmp)
{
    char a[MAX_PATH], b[MAX_PATH]; snprintf(a, sizeof a, "%s\\art\\%s\\%s", kit, sub, name); snprintf(b, sizeof b, "%s\\%s\\%s", tmp, sub, name); if (!CopyFileA(a, b, FALSE)) die("the installer files are missing: art\\%s\\%s", sub, name);
}
static void move_in(const char *tmp, const char *dest, const char *what, int dir)
{
    char a[MAX_PATH], b[MAX_PATH]; snprintf(a, sizeof a, "%s\\%s", tmp, what); snprintf(b, sizeof b, "%s\\%s", dest, what); if (dir) rm_tree(b);
    if (!MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING)) die("cannot write %s (is the game running?)", b);
}
static long long extra_need(void) { return music_bytes() + (260LL << 20); }
static void check_space(const char *dest, long long need)
{
    ULARGE_INTEGER fr; char root[MAX_PATH]; snprintf(root, sizeof root, "%.3s", dest);
    if (GetDiskFreeSpaceExA(root, &fr, NULL, NULL) && (long long)fr.QuadPart < need) die("not enough disk space on %.2s (%lld MB needed, %lld MB free)", dest, need >> 20, (long long)(fr.QuadPart >> 20));
}
static void add_extra(const Extra *x, const char *img, const char *dest, const char *kit)
{
    char tmp[MAX_PATH], p[MAX_PATH], nm[64]; int sr = x == &extras[1]; uint8_t pvd[2048];
    printf("STEP 1/3 Checking the %s CD\n", x->name); fflush(stdout);
    snprintf(p, sizeof p, "%s\\S2\\GFX\\MAP1H02.DAT", dest); Buf g2 = disk_read(p); snprintf(p, sizeof p, "%s\\S2\\DATA\\MAP1.DAT", dest); Buf d2 = disk_read(p);
    int music = extra_open(x, img, pvd); check_space(dest, extra_need());
    snprintf(tmp, sizeof tmp, "%s\\extra.tmp", dest); rm_tree(tmp); snprintf(p, sizeof p, "%s\\%s", tmp, x->tracks); mkdirs(p); snprintf(p, sizeof p, "%s\\cd", tmp); mkdirs(p); snprintf(p, sizeof p, "%s\\cd", dest); mkdirs(p);
    printf("STEP 2/3 Making the %s tracks%s\n", x->name, sr ? " and cars" : ""); fflush(stdout);
    for (int k = 1; k <= x->n; k++) {
        char out[MAX_PATH], out2[MAX_PATH]; snprintf(out, sizeof out, "%s\\%s\\%s_MAP%dH02.DAT", tmp, x->tracks, x->pre, k); snprintf(out2, sizeof out2, "%s\\%s\\%s_MAP%d.DAT", tmp, x->tracks, x->pre, k);
        snprintf(nm, sizeof nm, sr ? "GFX\\MAP%d2.DAT" : "GFX\\MAP%dH.DAT", k); Buf g = extra_read(pvd, x, nm); snprintf(nm, sizeof nm, "DATA\\MAP%d.DAT", k); Buf d = extra_read(pvd, x, nm);
        if (sr) { sr_convert(&g2, &g, k, out); sr_convert(&d2, &d, k, out2); } else { s1_graphics(&g2, &g, k, out); s1_logic(&d2, &d, k, out2); }
        free(g.p); free(d.p);
        static SArc ga, da; Buf gc = disk_read(out), dc = disk_read(out2); arc_read(&gc, &ga); arc_read(&dc, &da); World w = world_full(&ga); Buf mlb; int nt; Tex *t = textures(&ga, &mlb, &nt);
        snprintf(p, sizeof p, "%s\\%s\\preview_%d.bin", tmp, x->tracks, k); write_preview(&w, t, nt, p);
        Buf opp = arc_get(&da, "MAP1OPP.SPL"); uint8_t *pic = card_view(&ga, &w, t, nt, &mlb, &opp, x->at[k] / 28, 1300, 9000);
        snprintf(p, sizeof p, "%s\\art\\%s\\card_frame_%d.bmp", kit, x->tracks, k); Buf fr = disk_read(p); snprintf(p, sizeof p, "%s\\%s\\card_%d.bmp", tmp, x->tracks, k); write_card(pic, &fr, p);
        snprintf(nm, sizeof nm, "plate_%d.bmp", k); copy_art(kit, x->tracks, nm, tmp);
        free(pic); free(fr.p); free(opp.p); free(mlb.p); free(t); free(w.p); free(gc.p); free(dc.p); printf("PROGRESS %d\n", k * 100 / x->n); fflush(stdout);
    }
    if (sr) { copy_art(kit, "sr_tracks", "team_logo.bmp", tmp); copy_art(kit, "sr_tracks", "team_label.bmp", tmp);
        static const char *car[4] = { "CARS101", "CARS102", "CARS111", "CARS112" }; snprintf(p, sizeof p, "%s\\sr_cars\\GFX", tmp); mkdirs(p);
        for (int k = 0; k < 4; k++) { snprintf(nm, sizeof nm, "GFX\\%s.DAT", car[k]); Buf b = extra_read(pvd, x, nm); snprintf(p, sizeof p, "%s\\sr_cars\\%s", tmp, nm); write_file(p, b.p, b.n); free(b.p); }
        for (int k = 0; k < 5; k++) { snprintf(nm, sizeof nm, "car_name_%d.bmp", k); copy_art(kit, "sr_tracks", nm, tmp); } }
    printf("STEP 3/3 Copying the %s music\n", x->name); fflush(stdout);
    snprintf(p, sizeof p, "%s\\cd", tmp); if (music) write_music(p, x->cd);
    move_in(tmp, dest, x->tracks, 1); if (sr) move_in(tmp, dest, "sr_cars", 1);
    if (music) { snprintf(nm, sizeof nm, "cd\\%s.bin", x->cd); move_in(tmp, dest, nm, 0); snprintf(nm, sizeof nm, "cd\\%s.cue", x->cd); move_in(tmp, dest, nm, 0); }
    rm_tree(tmp); printf("DONE %s: %d tracks, %d music tracks\n", x->name, x->n, music);
}
