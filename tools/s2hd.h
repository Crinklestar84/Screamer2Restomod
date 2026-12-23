/* s2hd.h: HD car pictures (s2install --hd): the car pictures of the player's own game files (and of Screamer Rally's if it was added), enlarged four times on the
 * player's PC by Real-ESRGAN (files\hd\, optional), into car_hd\<fingerprint>.bmp where the game looks for them.
 * Pictures already there are kept, so it can run again after Screamer Rally was added.
 * The game works without them: any problem here only means the ordinary pictures. */
#include "s2hd_cars.h"
#define NS2 ((int)(sizeof hd_cars_s2 / sizeof *hd_cars_s2))
#define NHD (NS2 + (int)(sizeof hd_cars_sr / sizeof *hd_cars_sr))
static HdCar hd_cars[NHD];
/* GDI+ (flat C interface) reads and writes the PNG files the upscaler wants */
typedef struct { UINT32 ver; void *cb; BOOL a, b; } GpStart; typedef struct { UINT w, h; INT stride, fmt; void *px; UINT_PTR r; } GpData;
int __stdcall GdiplusStartup(ULONG_PTR *, const GpStart *, void *); int __stdcall GdipCreateBitmapFromFile(const WCHAR *, void **); int __stdcall GdipCreateBitmapFromScan0(int, int, int, int, void *, void **);
int __stdcall GdipSaveImageToFile(void *, const WCHAR *, const CLSID *, const void *); int __stdcall GdipDisposeImage(void *); int __stdcall GdipGetImageWidth(void *, UINT *); int __stdcall GdipGetImageHeight(void *, UINT *);
int __stdcall GdipBitmapLockBits(void *, const RECT *, UINT, int, GpData *); int __stdcall GdipBitmapUnlockBits(void *, GpData *);
#define GP_RGB24 0x21808
static const CLSID png_enc = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0, 0, 0xf8, 0x1e, 0xf3, 0x2e } };
static void widen(const char *a, WCHAR *w) { MultiByteToWideChar(CP_ACP, 0, a, -1, w, MAX_PATH); }
static int mirror(int i, int n) { i %= 2 * n; if (i < 0) i += 2 * n; return i < n ? i : 2 * n - 1 - i; }
static int hd_pad(int n) { return n < 64 ? (64 - n + 1) / 2 : 0; }   /* the upscaler makes noise of very small sides: mirrored edges around them */

/* entry q of a car's .MLB as BGR; the see-through parts (colour 0 of keyed kinds; 240..255 = glass of kind 100h) are
 * filled from their neighbours, so that they do not bleed into the painted edge. NULL = not as expected */
static uint8_t *hd_picture(const Buf *d, const Buf *hic, int q, int *W, int *H)
{
    if (16u * q + 32 > d->n) return NULL;
    uint32_t ty = u32(d, 16 * q), dp = u32(d, 16 * q + 4), w = u32(d, 16 * q + 8), h = u32(d, 16 * q + 12), pr = u32(d, 16 * q + 16); if (!dp || dp + 12 > d->n || !w || !h || w > 256 || h > 256) return NULL;
    uint32_t o = u32(d, dp + 8); if ((size_t)o + (h - 1) * 256 + w > d->n || (size_t)pr + 520 > hic->n) return NULL;
    uint8_t *p = malloc(w * h * 3), *ok = malloc(w * h); int keyed = ty == 0x40 || ty == 0x100 || ty == 0x120;
    for (uint32_t i = 0; i < w * h; i++) { int c = d->p[o + 256 * (i / w) + i % w]; uint32_t v = u16(hic, 8 + pr + 2 * c); p[3 * i] = (uint8_t)((v & 31) << 3); p[3 * i + 1] = (uint8_t)((v >> 5 & 63) << 2); p[3 * i + 2] = (uint8_t)((v >> 11 & 31) << 3); ok[i] = !(keyed && (!c || (ty == 0x100 && c >= 240))); }
    for (int ch = 1; ch;) { ch = 0;
        for (int y = 0; y < (int)h; y++) for (int x = 0; x < (int)w; x++) { int i = y * w + x, s[3] = { 0 }, n = 0; if (ok[i]) continue;
            for (int k = 0; k < 9; k++) { int xx = x + k % 3 - 1, yy = y + k / 3 - 1; if (xx < 0 || yy < 0 || xx >= (int)w || yy >= (int)h || ok[yy * w + xx] != 1) continue; for (int c = 0; c < 3; c++) s[c] += p[3 * (yy * w + xx) + c]; n++; }
            if (n) { for (int c = 0; c < 3; c++) p[3 * i + c] = (uint8_t)(s[c] / n); ok[i] = 2; ch = 1; } }
        for (uint32_t i = 0; i < w * h; i++) if (ok[i] == 2) ok[i] = 1; }
    free(ok); *W = (int)w; *H = (int)h; return p;
}
static int hd_done(const char *dir) { char p[MAX_PATH]; WIN32_FIND_DATAA f; int n = 0; snprintf(p, sizeof p, "%s\\*.png", dir); HANDLE h = FindFirstFileA(p, &f); if (h == INVALID_HANDLE_VALUE) return 0; do n++; while (FindNextFileA(h, &f)); FindClose(h); return n; }
static void make_hd(const char *dest, const char *kit)
{
    char tmp[MAX_PATH], in[MAX_PATH], out[MAX_PATH], hd[MAX_PATH], p[MAX_PATH], cmd[4096]; WCHAR wp[MAX_PATH]; static int sw[NHD], sh[NHD]; int n = 0;
    printf("STEP 1/3 Reading the car pictures\n"); fflush(stdout);
    memcpy(hd_cars, hd_cars_s2, sizeof hd_cars_s2); memcpy(hd_cars + NS2, hd_cars_sr, sizeof hd_cars_sr); int rally = 0, group = -1;
    snprintf(p, sizeof p, "%s\\sr_cars\\GFX\\CARS102.DAT", dest); rally = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
    snprintf(p, sizeof p, "%s\\hd\\realesrgan-ncnn-vulkan.exe", kit); if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) die("the installer files are missing: hd");
    check_space(dest, 200LL << 20); ULONG_PTR tok; GpStart st = { 1 }; if (GdiplusStartup(&tok, &st, NULL)) die("GDI+ is not available");
    snprintf(tmp, sizeof tmp, "%s\\hd.tmp", dest); rm_tree(tmp); snprintf(in, sizeof in, "%s\\in", tmp); snprintf(out, sizeof out, "%s\\out", tmp); snprintf(hd, sizeof hd, "%s\\car_hd", tmp); mkdirs(in); mkdirs(out); mkdirs(hd);
    static SArc a; Buf f = { 0 }, d = { 0 }, hic = { 0 }; int file = 0, car = 0;
    for (int i = 0; i < (rally ? NHD : NS2); i++) {
        snprintf(p, sizeof p, "%s\\car_hd\\%08x.bmp", dest, hd_cars[i].id); if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) continue;
        if (hd_cars[i].file != file || group != (i >= NS2)) { free(f.p); file = hd_cars[i].file; group = i >= NS2; car = 0; snprintf(p, sizeof p, "%s\\%s\\GFX\\CARS%d.DAT", dest, group ? "sr_cars" : "S2", file); f = disk_read(p); memset(&a, 0, sizeof a); arc_read(&f, &a); }
        if (hd_cars[i].car != car) { free(d.p); free(hic.p); car = hd_cars[i].car; char nm[16]; snprintf(nm, sizeof nm, "AUTO%d.MLB", car); d = arc_get(&a, nm); snprintf(nm, sizeof nm, "AUTO%d.HIC", car); hic = arc_get(&a, nm); }
        int w, h; uint8_t *s = hd_picture(&d, &hic, hd_cars[i].entry, &w, &h); if (!s) continue;
        int px = hd_pad(w), py = hd_pad(h), W = w + 2 * px, H = h + 2 * py, row = (3 * W + 3) & ~3; uint8_t *b = calloc((size_t)row * H, 1);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) memcpy(b + row * y + 3 * x, s + 3 * (mirror(y - py, h) * w + mirror(x - px, w)), 3);
        void *g; snprintf(p, sizeof p, "%s\\%08x.png", in, hd_cars[i].id); widen(p, wp); if (GdipCreateBitmapFromScan0(W, H, row, GP_RGB24, b, &g) || GdipSaveImageToFile(g, wp, &png_enc, NULL)) die("cannot write %s", p);
        GdipDisposeImage(g); free(b); free(s); sw[i] = w; sh[i] = h; n++;
    }
    if (!n) { rm_tree(tmp); printf("DONE the HD car pictures are already there\n"); return; }
    printf("STEP 2/3 Making the HD car pictures\n"); fflush(stdout);
    snprintf(cmd, sizeof cmd, "\"%s\\hd\\realesrgan-ncnn-vulkan.exe\" -i \"%s\" -o \"%s\" -m \"%s\\hd\\models\" -n realesrgan-x4plus -s 4 -f png", kit, in, out, kit);
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi; if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) die("the picture enlarger cannot start (%lu)", GetLastError());
    ULONGLONG t0 = GetTickCount64(); int slow = 0, last = -1;
    while (WaitForSingleObject(pi.hProcess, 500) == WAIT_TIMEOUT) {
        int k = hd_done(out), pc = k * 100 / n; double t = (GetTickCount64() - t0) / 1000.0; if (pc != last) { last = pc; printf("PROGRESS %d\n", pc); fflush(stdout); }
        if (t > 60 && t / (k ? k : 0.5) * n > 900) { slow = 1; TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, 5000); break; } }   /* more than a quarter of an hour: not worth it */
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    if (slow) { rm_tree(tmp); die("this graphics card is too slow for the HD cars"); }
    if (hd_done(out) < n) { rm_tree(tmp); die("the HD cars need a graphics card with Vulkan"); }
    printf("STEP 3/3 Saving the HD car pictures\n"); fflush(stdout);
    for (int i = 0; i < NHD; i++) { if (!sw[i]) continue;   /* the middle of the enlarged picture, fitted to four times the game's size (average of the covered pixels) */
        void *g; UINT gw = 0, gh = 0; GpData ld; snprintf(p, sizeof p, "%s\\%08x.png", out, hd_cars[i].id); widen(p, wp); if (GdipCreateBitmapFromFile(wp, &g)) { rm_tree(tmp); die("a HD picture is unreadable"); }
        GdipGetImageWidth(g, &gw); GdipGetImageHeight(g, &gh); int px = 4 * hd_pad(sw[i]), py = 4 * hd_pad(sh[i]), w = 4 * sw[i], h = 4 * sh[i], W = 4 * hd_cars[i].w, H = 4 * hd_cars[i].h, row = (3 * W + 3) & ~3; RECT rc = { 0, 0, (LONG)gw, (LONG)gh };
        if ((int)gw != w + 2 * px || (int)gh != h + 2 * py || GdipBitmapLockBits(g, &rc, 1, GP_RGB24, &ld)) { rm_tree(tmp); die("a HD picture has the wrong size"); }
        uint8_t *b = calloc((size_t)row * H + 54, 1); b[0] = 'B'; b[1] = 'M'; *(uint32_t *)(b + 2) = 54 + row * H; b[10] = 54; b[14] = 40; *(int *)(b + 18) = W; *(int *)(b + 22) = H; b[26] = 1; b[28] = 24;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { double x0 = (double)x * w / W, x1 = (double)(x + 1) * w / W, y0 = (double)y * h / H, y1 = (double)(y + 1) * h / H, s[3] = { 0 }, t = 0;
            for (int j = (int)y0; j < h && j < y1; j++) for (int k = (int)x0; k < w && k < x1; k++) { double c = ((k + 1 < x1 ? k + 1 : x1) - (k > x0 ? k : x0)) * ((j + 1 < y1 ? j + 1 : y1) - (j > y0 ? j : y0)); const uint8_t *z = (uint8_t *)ld.px + (ptrdiff_t)ld.stride * (j + py) + 3 * (k + px); if (c <= 0) continue; t += c; for (int q = 0; q < 3; q++) s[q] += c * z[q]; }
            for (int q = 0; q < 3; q++) b[54 + (size_t)row * (H - 1 - y) + 3 * x + q] = (uint8_t)(s[q] / (t > 0 ? t : 1) + 0.5); }
        GdipBitmapUnlockBits(g, &ld); GdipDisposeImage(g); snprintf(p, sizeof p, "%s\\%08x.bmp", hd, hd_cars[i].id); write_file(p, b, 54 + (size_t)row * H); free(b); }
    snprintf(p, sizeof p, "%s\\car_hd", dest); mkdirs(p);
    for (int i = 0; i < NHD; i++) if (sw[i]) { char nm[40]; snprintf(nm, sizeof nm, "car_hd\\%08x.bmp", hd_cars[i].id); move_in(tmp, dest, nm, 0); }
    char lt[4096]; int tl = 0; for (int i = 0; i < (int)(sizeof hd_lit / sizeof *hd_lit); i++) tl += snprintf(lt + tl, sizeof lt - tl, "%08x %08x\n", hd_lit[i].id, hd_lit[i].off);
    snprintf(p, sizeof p, "%s\\car_hd\\lit.txt", dest); write_file(p, lt, (size_t)tl); rm_tree(tmp); printf("DONE %d HD car pictures\n", n);
}
