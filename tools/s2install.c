/* s2install: installs Screamer 2 Restomod from the user's own Screamer 2 CD image and S2_3DFX.EXE (3Dfx update).
 *   s2install <image.cue | image.iso> <install folder> <S2_3DFX.EXE> <kit folder>
 * The kit folder holds what the release ships: s2rc.exe, the compiler (bin\clang.exe, bin\lld-link.exe), clang's own
 * headers (clang-include\), include\ (runtime headers; include\win = win\include), lib\ (s2r_runtime.lib = the runtime
 * objects, Windows import libraries). tools\mkkit.cmd makes it.
 * Steps (each printed as "STEP n/7 text", for the launcher):
 *   1 inputs checked before anything is written: S2_3DFX.EXE (SHA-1), the CD image: cue sheet read (one file or one file per track), the data track's ISO 9660 volume must be SCREAM2
 *   2 game files: the CD folders the original installer copies (ANIMS CONFIG DATA GFX REPLAYS TABS) into S2\
 *   3 settings the original installer wrote: S2\SCREAMER.CFG (DOS paths), S2\CONFIG\SETUP.CFG (sound card defaults),
 *     S2\CONFIG\CONTROLS.CFG (= DEFCTRL.CFG from the CD)
 *   4 S2_3DFX.EXE copied into S2\
 *   5 the CD image as one file, cd\SCREAM2.bin + cd\SCREAM2.cue (an ISO becomes raw 2352-byte sectors, no music)
 *   6 tools\s2rc translates S2_3DFX.EXE into build\rc_gen.c
 *   7 compile + link -> S2Restomod.exe, default S2Restomod.ini
 * Nothing is downloaded or sent anywhere. Exit code 0 = installed; on an error the last line says why. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <stdarg.h>
#include <winioctl.h>
#include <ntddcdrm.h>

static const char EXE_SHA1[] = "18fb6c1fade050ddb815e16e5862ebc888cb75ce";   /* S2_3DFX.EXE, 1,055,262 bytes */
#define RAW 2352
#define GAME_BYTES (190LL << 20)   /* S2\\ after install */
#define BUILD_BYTES (120LL << 20)  /* build\\ + the game exe */

static void die(const char *fmt, ...)
{
    va_list a; va_start(a, fmt); printf("ERROR: "); vprintf(fmt, a); printf("\n"); va_end(a); fflush(stdout); exit(1);
}
static void step(int n, const char *what) { printf("STEP %d/7 %s\n", n, what); fflush(stdout); }

/* ---------------------------------------------------------------- SHA-1 (FIPS 180-1) */
typedef struct { uint32_t h[5]; uint64_t n; uint8_t b[64]; } Sha1;
static uint32_t rol(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }
static void sha1_block(Sha1 *s, const uint8_t *p)
{
    uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; } else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; } else { f = b ^ c ^ d; k = 0xca62c1d6; }
        uint32_t t = rol(a, 5) + f + e + k + w[i]; e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}
static void sha1_init(Sha1 *s) { static const uint32_t h0[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 }; memcpy(s->h, h0, sizeof h0); s->n = 0; }
static void sha1_update(Sha1 *s, const uint8_t *p, size_t n)
{
    size_t fill = (size_t)(s->n / 8 % 64); s->n += (uint64_t)n * 8;
    for (size_t i = 0; i < n; i++) { s->b[fill++] = p[i]; if (fill == 64) { sha1_block(s, s->b); fill = 0; } }
}
static void sha1_final(Sha1 *s, char out[41])
{
    uint64_t bits = s->n; size_t fill = (size_t)(bits / 8 % 64); s->b[fill++] = 0x80;
    if (fill > 56) { while (fill < 64) s->b[fill++] = 0; sha1_block(s, s->b); fill = 0; }
    while (fill < 56) s->b[fill++] = 0;
    for (int i = 7; i >= 0; i--) s->b[fill++] = (uint8_t)(bits >> (8 * i));
    sha1_block(s, s->b);
    for (int i = 0; i < 5; i++) sprintf(out + 8 * i, "%08x", s->h[i]);
}
static void sha1_file(const char *path, char out[41])
{
    FILE *f = fopen(path, "rb"); if (!f) die("cannot read %s", path);
    Sha1 s; sha1_init(&s); uint8_t buf[65536]; size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) sha1_update(&s, buf, r);
    fclose(f); sha1_final(&s, out);
}

/* ---------------------------------------------------------------- files */
static void mkdirs(const char *path)
{
    char p[MAX_PATH]; snprintf(p, sizeof p, "%s", path);
    for (char *q = p + 3; *q; q++) if (*q == '\\' || *q == '/') { char c = *q; *q = 0; CreateDirectoryA(p, NULL); *q = c; }
    CreateDirectoryA(p, NULL);
}
static void write_file(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb"); if (!f || fwrite(data, 1, n, f) != n) die("cannot write %s", path); fclose(f);
}
static void dir_of(const char *path, char *out)
{
    snprintf(out, MAX_PATH, "%s", path); char *s = strrchr(out, '\\'), *t = strrchr(out, '/'); if (t > s) s = t;
    if (s) s[1] = 0; else out[0] = 0;
}

/* ---------------------------------------------------------------- cue sheet */
typedef struct { char file[MAX_PATH]; int fileidx, number, audio, mode2048; long index1, pregap; } Track;   /* index1: sectors from its file's start */
static Track trk[99]; static int ntrk;
static char files[99][MAX_PATH]; static int nfiles;

static long msf(const char *s) { int m = 0, sec = 0, fr = 0; sscanf(s, "%d:%d:%d", &m, &sec, &fr); return (m * 60L + sec) * 75 + fr; }
static void read_cue(const char *cue)
{
    FILE *f = fopen(cue, "r"); if (!f) die("cannot open the cue sheet %s", cue);
    char dir[MAX_PATH], line[1024]; dir_of(cue, dir);
    while (fgets(line, sizeof line, f)) {
        char *p = line; while (isspace((unsigned char)*p)) p++;
        if (!_strnicmp(p, "FILE", 4)) {
            char *a = strchr(p, '"'), *b = a ? strchr(a + 1, '"') : NULL; char name[MAX_PATH];
            if (a && b) { *b = 0; snprintf(name, sizeof name, "%s", a + 1); } else sscanf(p + 4, "%259s", name);
            if (nfiles == 99) die("cue sheet: too many files");
            if (strchr(name, ':') || name[0] == '\\') snprintf(files[nfiles], MAX_PATH, "%s", name); else snprintf(files[nfiles], MAX_PATH, "%s%s", dir, name);
            nfiles++;
        } else if (!_strnicmp(p, "TRACK", 5)) {
            if (ntrk == 99 || !nfiles) die("cue sheet: unexpected TRACK");
            Track *t = &trk[ntrk++]; memset(t, 0, sizeof *t); t->fileidx = nfiles - 1; t->index1 = -1;
            sscanf(p + 5, "%d", &t->number);
            t->audio = strstr(p, "AUDIO") != NULL; t->mode2048 = strstr(p, "/2048") != NULL;
            if (!t->audio && !strstr(p, "MODE1")) die("cue sheet: track %d is not MODE1 or AUDIO", t->number);
        } else if (!_strnicmp(p, "INDEX 01", 8) && ntrk) trk[ntrk - 1].index1 = msf(p + 8);
        else if (!_strnicmp(p, "PREGAP", 6) && ntrk) trk[ntrk - 1].pregap = msf(p + 6);
    }
    fclose(f);
    if (!ntrk || trk[0].audio) die("cue sheet: the first track must be the data track");
    for (int i = 0; i < ntrk; i++) if (trk[i].index1 < 0) die("cue sheet: track %d has no INDEX 01", trk[i].number);
    if (trk[0].mode2048 && ntrk > 1) die("cue sheet: 2048-byte data track with audio tracks is not supported");
}

/* ---------------------------------------------------------------- ISO 9660 on the data track */
static FILE *data_f; static int data_2048;
static HANDLE drive_h = INVALID_HANDLE_VALUE; static uint8_t *drive_buf; static long drive_leadout;   /* a real CD in a drive: 2048-byte reads, aligned buffer */
static int read_sec_try(long n, uint8_t *out)
{
    if (drive_h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER o; o.QuadPart = (long long)n * 2048; DWORD got = 0;
        if (!SetFilePointerEx(drive_h, o, NULL, FILE_BEGIN) || !ReadFile(drive_h, drive_buf, 2048, &got, NULL) || got != 2048) return 0;
        memcpy(out, drive_buf, 2048); return 1;
    }
    return !_fseeki64(data_f, (long long)n * (data_2048 ? 2048 : RAW) + (data_2048 ? 0 : 16), SEEK_SET) && fread(out, 1, 2048, data_f) == 2048;
}
static void read_sec(long n, uint8_t *out) { if (!read_sec_try(n, out)) die("the CD image is too short or damaged (sector %ld)", n); }

#include "s2install_cd.h"
static const char *skip_top[] = { "FILES", "START0", "START1", "DRV" };   /* the original installer's own files */
static int ncopied, nfound, verify_only; static long long bytes_copied; static char cd_seen[NCDFILES];
static const CdFile *cd_lookup(const char *path)
{
    for (int k = 0; k < NCDFILES; k++) if (!_stricmp(cd_files[k].path, path)) { cd_seen[k] = 1; return &cd_files[k]; }
    return NULL;
}
static void copy_extent(long lba, uint32_t size, const char *out, const CdFile *ref)
{
    FILE *o = fopen(out, "wb"); if (!o) die("cannot write %s", out);
    uint8_t s[2048]; Sha1 h; sha1_init(&h);
    for (uint32_t done = 0; done < size; done += 2048) {
        read_sec(lba++, s); uint32_t k = size - done < 2048 ? size - done : 2048; sha1_update(&h, s, k);
        if (fwrite(s, 1, k, o) != k) die("cannot write %s (disk full?)", out);
    }
    fclose(o); ncopied++; bytes_copied += size;
    if (ref) { char d[41]; sha1_final(&h, d); if (strcmp(d, ref->sha1)) die("the CD image is damaged: %s differs from the Screamer 2 CD", ref->path); }
}
/* the tree, with the files the original installer copies: copied into dest\S2 (checked against cd_files), or with
 * verify_only only compared by name and size */
static void walk(long lba, uint32_t size, const char *path, const char *dest, int top)
{
    uint8_t *d = malloc(size + 2048); if (!d) die("out of memory");
    for (uint32_t k = 0; k < size; k += 2048) read_sec(lba + k / 2048, d + k);
    for (uint32_t i = 0; i < size;) {
        uint8_t l = d[i];
        if (!l) { i = (i / 2048 + 1) * 2048; continue; }
        uint8_t *r = d + i; int nl = r[32]; char name[64] = { 0 };
        if (nl < 64) memcpy(name, r + 33, nl);
        char *semi = strchr(name, ';'); if (semi) *semi = 0;
        if (!(nl == 1 && (r[33] == 0 || r[33] == 1))) {
            uint32_t elba = *(uint32_t *)(r + 2), esz = *(uint32_t *)(r + 10);
            char sub[MAX_PATH]; snprintf(sub, sizeof sub, "%s%s%s", path, *path ? "\\" : "", name);
            if (r[25] & 2) {
                int skip = 0; if (top) for (int k = 0; k < 4; k++) if (!_stricmp(name, skip_top[k])) skip = 1;
                if (!skip) { char o[MAX_PATH]; snprintf(o, sizeof o, "%s\\S2\\%s", dest, sub); if (!verify_only) mkdirs(o); walk(elba, esz, sub, dest, 0); }
            } else if (!top) {
                const CdFile *ref = cd_lookup(sub);
                if (ref && ref->size != esz) die("the CD image is damaged: %s has the wrong size", sub);
                if (ref) nfound++;
                if (!verify_only) { char o[MAX_PATH]; snprintf(o, sizeof o, "%s\\S2\\%s", dest, sub); copy_extent(elba, esz, o, ref); }
            }
        }
        i += l;
    }
    free(d);
}
static void check_all_found(void)
{
    if (nfound == NCDFILES) return;
    for (int k = 0; k < NCDFILES; k++) if (!cd_seen[k]) die("the CD image is incomplete: %d game files missing (%s, ...)", NCDFILES - nfound, cd_files[k].path);
}

/* ---------------------------------------------------------------- one-file image */
static void copy_range(FILE *in, long long from, long long n, FILE *out, long long *done, long long total)
{
    static uint8_t buf[RAW * 256]; _fseeki64(in, from, SEEK_SET);
    while (n > 0) {
        size_t k = (size_t)(n < (long long)sizeof buf ? n : (long long)sizeof buf);
        if (fread(buf, 1, k, in) != k) die("the CD image is too short");
        if (fwrite(buf, 1, k, out) != k) die("cannot write the CD image copy (disk full?)");
        n -= k; *done += k; static int last = -1; int pc = (int)(*done * 100 / total); if (pc != last) { last = pc; printf("PROGRESS %d\n", pc); fflush(stdout); }
    }
}
/* size of the one-file image written in step 5 */
static long long image_bytes(void)
{
    if (drive_h != INVALID_HANDLE_VALUE) return (long long)drive_leadout * RAW;
    long long total = 0;
    for (int i = 0; i < nfiles; i++) { FILE *f = fopen(files[i], "rb"); if (!f) die("cannot open %s", files[i]); _fseeki64(f, 0, SEEK_END); total += _ftelli64(f); fclose(f); }
    return trk[0].mode2048 ? total / 2048 * RAW : total;
}
/* a real CD: data sectors read cooked and stored as raw sectors (user data at +16, as cdrom.c reads them), music read raw
 * (CDDA, 2352 bytes); a sector that cannot be read (the gap after the data track) is stored as zeros */
static void write_image_drive(const char *dest, FILE *out)
{
    static uint8_t r[RAW * 20]; uint8_t s[2048];
    for (long lba = 0; lba < drive_leadout;) {
        int t = 0; for (int k = 0; k < ntrk; k++) if (trk[k].index1 <= lba) t = k;
        int n = 1;
        if (trk[t].audio) {
            long end = t + 1 < ntrk ? trk[t + 1].index1 : drive_leadout; n = (int)(end - lba < 20 ? end - lba : 20);
            RAW_READ_INFO ri; ri.DiskOffset.QuadPart = (long long)lba * 2048; ri.SectorCount = n; ri.TrackMode = CDDA; DWORD got = 0;
            if (!DeviceIoControl(drive_h, IOCTL_CDROM_RAW_READ, &ri, sizeof ri, drive_buf, RAW * n, &got, NULL) || got != (DWORD)(RAW * n)) {
                n = 1; ri.SectorCount = 1;   /* one at a time, zeros if still unreadable */
                if (!DeviceIoControl(drive_h, IOCTL_CDROM_RAW_READ, &ri, sizeof ri, drive_buf, RAW, &got, NULL) || got != RAW) memset(drive_buf, 0, RAW);
            }
            memcpy(r, drive_buf, (size_t)RAW * n);
        } else {
            memset(r, 0, RAW);
            if (read_sec_try(lba, s)) { memset(r + 1, 0xff, 10); r[15] = 1; memcpy(r + 16, s, 2048); }
        }
        if (fwrite(r, RAW, (size_t)n, out) != (size_t)n) die("cannot write the CD image copy (disk full?)");
        lba += n;
        static int last = -1; int pc = (int)((long long)lba * 100 / drive_leadout); if (pc != last) { last = pc; printf("PROGRESS %d\n", pc); fflush(stdout); }
    }
}
static void write_image(const char *dest)
{
    char bin[MAX_PATH], cue[MAX_PATH]; snprintf(bin, sizeof bin, "%s\\cd\\SCREAM2.bin", dest); snprintf(cue, sizeof cue, "%s\\cd\\SCREAM2.cue", dest);
    FILE *out = fopen(bin, "wb"); if (!out) die("cannot write %s", bin);
    long long total = 0, done = 0, start[99];
    if (drive_h == INVALID_HANDLE_VALUE) for (int i = 0; i < nfiles; i++) { FILE *f = fopen(files[i], "rb"); if (!f) die("cannot open %s", files[i]); _fseeki64(f, 0, SEEK_END); total += _ftelli64(f); fclose(f); }
    char text[8192]; int tl = snprintf(text, sizeof text, "FILE \"SCREAM2.bin\" BINARY\n");
    if (drive_h != INVALID_HANDLE_VALUE) {
        write_image_drive(dest, out);
        for (int i = 0; i < ntrk; i++) { long a = trk[i].index1;
            tl += snprintf(text + tl, sizeof text - tl, "  TRACK %02d %s\n    INDEX 01 %02ld:%02ld:%02ld\n", trk[i].number, trk[i].audio ? "AUDIO" : "MODE1/2352", a / 4500, a / 75 % 60, a % 75); }
    } else if (trk[0].mode2048) {   /* ISO: each 2048-byte sector becomes a raw one (user data at +16, as cdrom.c reads it) */
        FILE *f = fopen(files[0], "rb"); uint8_t s[2048], r[RAW];
        for (long long n = 0; fread(s, 1, 2048, f) == 2048; n++) {
            memset(r, 0, RAW); memset(r + 1, 0xff, 10); memcpy(r + 16, s, 2048); r[15] = 1;
            if (fwrite(r, 1, RAW, out) != RAW) die("cannot write the CD image copy (disk full?)");
            if (n % 4096 == 0) { printf("PROGRESS %d\n", (int)(n * 2048 * 100 / total)); fflush(stdout); }
        }
        fclose(f); tl += snprintf(text + tl, sizeof text - tl, "  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
    } else {
        long long pos = 0;
        for (int i = 0; i < nfiles; i++) {
            FILE *f = fopen(files[i], "rb"); _fseeki64(f, 0, SEEK_END); long long n = _ftelli64(f);
            if (n % RAW) die("%s is not made of 2352-byte sectors", files[i]);
            start[i] = pos / RAW; copy_range(f, 0, n, out, &done, total); pos += n; fclose(f);
        }
        for (int i = 0; i < ntrk; i++) {
            long a = (long)(start[trk[i].fileidx] + trk[i].index1);
            tl += snprintf(text + tl, sizeof text - tl, "  TRACK %02d %s\n", trk[i].number, trk[i].audio ? "AUDIO" : "MODE1/2352");
            if (trk[i].pregap) tl += snprintf(text + tl, sizeof text - tl, "    PREGAP %02ld:%02ld:%02ld\n", trk[i].pregap / 4500, trk[i].pregap / 75 % 60, trk[i].pregap % 75);
            tl += snprintf(text + tl, sizeof text - tl, "    INDEX 01 %02ld:%02ld:%02ld\n", a / 4500, a / 75 % 60, a % 75);
        }
    }
    fclose(out); write_file(cue, text, (size_t)tl);
}

/* ---------------------------------------------------------------- build */
static void run(const char *cmd, const char *what)
{
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi; char c[8192]; snprintf(c, sizeof c, "%s", cmd);
    if (!CreateProcessA(NULL, c, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) die("%s: cannot start (%lu)", what, GetLastError());
    WaitForSingleObject(pi.hProcess, INFINITE); DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    if (code) die("%s failed (exit code %lu)", what, code);
}

/* opens the CD image (cue sheet or ISO), checks the volume name, returns the number of music tracks; pvd = volume descriptor */
static int open_cd(const char *img, uint8_t *pvd)
{
    size_t il = strlen(img);
    if ((il == 2 || il == 3) && isalpha((unsigned char)img[0]) && img[1] == ':') {   /* a real CD in drive X: */
        char dev[16]; snprintf(dev, sizeof dev, "\\\\.\\%c:", img[0]);
        drive_h = CreateFileA(dev, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (drive_h == INVALID_HANDLE_VALUE) die("cannot open the CD drive %c: (is a CD in it?)", img[0]);
        drive_buf = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        CDROM_TOC toc; DWORD got;
        if (!DeviceIoControl(drive_h, IOCTL_CDROM_READ_TOC, NULL, 0, &toc, sizeof toc, &got, NULL)) die("cannot read the CD's table of contents (is a CD in the drive?)");
        ntrk = 0; nfiles = 1; snprintf(files[0], MAX_PATH, "%s", img);
        for (int t = toc.FirstTrack; t <= toc.LastTrack && ntrk < 99; t++) {
            TRACK_DATA *d = &toc.TrackData[t - toc.FirstTrack]; Track *k = &trk[ntrk++]; memset(k, 0, sizeof *k);
            k->number = d->TrackNumber; k->audio = !(d->Control & 4);
            k->index1 = ((long)d->Address[1] * 60 + d->Address[2]) * 75 + d->Address[3] - 150;
        }
        TRACK_DATA *lo = &toc.TrackData[toc.LastTrack - toc.FirstTrack + 1];
        drive_leadout = ((long)lo->Address[1] * 60 + lo->Address[2]) * 75 + lo->Address[3] - 150;
        if (!ntrk || trk[0].audio) die("the first track of this CD is not a data track");
        read_sec(16, pvd);
        goto volume;
    }
    if (il > 4 && !_stricmp(img + il - 4, ".iso")) { nfiles = 1; snprintf(files[0], MAX_PATH, "%s", img); ntrk = 1; memset(trk, 0, sizeof trk[0]); trk[0].number = 1; trk[0].mode2048 = 1; }
    else read_cue(img);
    data_f = fopen(files[trk[0].fileidx], "rb"); if (!data_f) die("cannot open %s", files[trk[0].fileidx]);
    data_2048 = trk[0].mode2048;
    read_sec(trk[0].index1 + 16, pvd);
volume:
    if (memcmp(pvd + 1, "CD001", 5)) die("this is not a CD-ROM image (no ISO 9660 volume)");
    char vol[33] = { 0 }; memcpy(vol, pvd + 40, 32); for (int k = 31; k >= 0 && vol[k] == ' '; k--) vol[k] = 0;
    if (strcmp(vol, "SCREAM2")) die("this CD is \"%s\", not Screamer 2 (SCREAM2)", vol);
    int naudio = 0; for (int i = 0; i < ntrk; i++) naudio += trk[i].audio;
    return naudio;
}
static void check_exe(const char *exe)
{
    char h[41]; sha1_file(exe, h); if (strcmp(h, EXE_SHA1)) die("%s is not the expected S2_3DFX.EXE (3Dfx update)", exe);
}

int main(int argc, char **argv)
{
    /* quick checks for the launcher: --check-cd <image> prints "OK <music tracks>", --check-exe <file> prints "OK" */
    if (argc == 3 && !strcmp(argv[1], "--check-cd")) {   /* volume name + every game file present with its size */
        uint8_t pvd[2048]; int n = open_cd(argv[2], pvd); verify_only = 1;
        walk(*(uint32_t *)(pvd + 156 + 2), *(uint32_t *)(pvd + 156 + 10), "", "", 1); check_all_found();
        printf("OK %d %lld\n", n, (image_bytes() + GAME_BYTES + BUILD_BYTES) >> 20); return 0; }
    if (argc == 3 && !strcmp(argv[1], "--check-exe")) { check_exe(argv[2]); printf("OK\n"); return 0; }
    if (argc != 5) { printf("usage: s2install <image.cue | image.iso> <install folder> <S2_3DFX.EXE> <kit folder>\n"
                            "       s2install --check-cd <image>   |   s2install --check-exe <S2_3DFX.EXE>\n"); return 2; }
    const char *img = argv[1], *exe = argv[3], *kit = argv[4]; char dest[MAX_PATH];
    if (!GetFullPathNameA(argv[2], MAX_PATH, dest, NULL)) die("bad install folder");

    step(1, "Checking the CD image and S2_3DFX.EXE");
    check_exe(exe);
    uint8_t pvd[2048]; int naudio = open_cd(img, pvd);
    printf("CD: Screamer 2, %d music tracks\n", naudio);

    {   /* disk space: the game files, the one-file CD image, the build */
        long long need = image_bytes() + GAME_BYTES + BUILD_BYTES; ULARGE_INTEGER fr; char root[MAX_PATH]; snprintf(root, sizeof root, "%.3s", dest);
        if (GetDiskFreeSpaceExA(root, &fr, NULL, NULL) && (long long)fr.QuadPart < need)
            die("not enough disk space on %.2s (%lld MB needed, %lld MB free)", dest, need >> 20, (long long)(fr.QuadPart >> 20));
    }

    step(2, "Copying the game files");
    char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\S2", dest); mkdirs(p); snprintf(p, sizeof p, "%s\\cd", dest); mkdirs(p);
    walk(*(uint32_t *)(pvd + 156 + 2), *(uint32_t *)(pvd + 156 + 10), "", dest, 1);
    check_all_found();
    printf("%d files, %lld MB\n", ncopied, bytes_copied >> 20);
    snprintf(p, sizeof p, "%s\\S2\\CONFIG\\DEFCTRL.CFG", dest);
    if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) die("the CD has no CONFIG\\DEFCTRL.CFG: not the expected Screamer 2 CD");

    step(3, "Writing the settings");
    { static const char scfg[16] = { 'C',':','\\','S','2','\t','D',':','\t','C',':','\\','S','2','\t','c' };   /* install dir, CD drive, data dir */
      snprintf(p, sizeof p, "%s\\S2\\SCREAMER.CFG", dest); write_file(p, scfg, 16); }
    { uint8_t s[160] = { 0 }; uint32_t v[] = { 1, 0x5401eb, 0xe016, 0x12, 0x220, 7, 1 };   /* sound: Sound Blaster, port 220, IRQ 7, DMA 1 */
      memcpy(s, v, sizeof v); uint32_t baud = 0x2580, one = 1, nine = 9; memcpy(s + 0x3c, &baud, 4); memcpy(s + 0x40, &one, 4); memcpy(s + 0x4c, &nine, 4);
      memcpy(s + 0x50, "AT Z\\N0", 7); memcpy(s + 0x98, &one, 4); memcpy(s + 0x9c, &one, 4);   /* modem defaults of the original setup */
      snprintf(p, sizeof p, "%s\\S2\\CONFIG\\SETUP.CFG", dest); write_file(p, s, sizeof s); }
    { char a[MAX_PATH], b[MAX_PATH]; snprintf(a, sizeof a, "%s\\S2\\CONFIG\\DEFCTRL.CFG", dest); snprintf(b, sizeof b, "%s\\S2\\CONFIG\\CONTROLS.CFG", dest);
      if (!CopyFileA(a, b, FALSE)) die("cannot write %s", b); }

    step(4, "Copying S2_3DFX.EXE");
    snprintf(p, sizeof p, "%s\\S2\\S2_3DFX.EXE", dest); if (!CopyFileA(exe, p, FALSE)) die("cannot write %s", p);

    step(5, "Copying the CD image (music)");
    write_image(dest);
    if (data_f) fclose(data_f);
    if (drive_h != INVALID_HANDLE_VALUE) CloseHandle(drive_h);

    step(6, "Translating the game into C");
    char cmd[8192], bdir[MAX_PATH]; snprintf(bdir, sizeof bdir, "%s\\build", dest); mkdirs(bdir);
    snprintf(cmd, sizeof cmd, "\"%s\\s2rc.exe\" \"%s\\S2\\S2_3DFX.EXE\" \"%s\\rc_gen.c\"", kit, dest, bdir); run(cmd, "the translation (s2rc)");

    step(7, "Building the game (a few minutes)");
    snprintf(cmd, sizeof cmd, "\"%s\\bin\\clang.exe\" --target=x86_64-pc-windows-msvc -O2 -ffunction-sections -fno-builtin -fno-stack-protector -mno-stack-arg-probe "
             "-nostdinc -isystem \"%s\\clang-include\" -I\"%s\\include\" -I\"%s\\include\\win\" -Wno-everything -c \"%s\\rc_gen.c\" -o \"%s\\rc_gen.o\"", kit, kit, kit, kit, bdir, bdir);
    run(cmd, "the compiler");
    snprintf(cmd, sizeof cmd, "\"%s\\bin\\lld-link.exe\" /nologo /out:\"%s\\S2Restomod.exe\" /entry:s2_start /subsystem:windows /nodefaultlib /machine:x64 /dynamicbase:no /highentropyva:no "
             "/stack:0x4000000,0x4000000 \"%s\\rc_gen.o\" /wholearchive:\"%s\\lib\\s2r_runtime.lib\" /libpath:\"%s\\lib\" "
             "d3d12.lib dxgi.lib gdi32.lib kernel32.lib msvcrt.lib ntdll.lib opengl32.lib user32.lib winmm.lib", kit, dest, bdir, kit, kit);
    run(cmd, "the linker");
    snprintf(p, sizeof p, "%s\\S2Restomod.ini", dest);
    if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) { const char *ini = "renderer=d3d12\n"; write_file(p, ini, strlen(ini)); }
    printf("DONE %s\\S2Restomod.exe\n", dest);
    return 0;
}
