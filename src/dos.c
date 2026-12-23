#define _GNU_SOURCE
/* DOS INT 21h services, re-implemented on the host file system. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

Runtime rt;

/* ------------------------------------------------------------------ paths */
#ifndef _WIN32
/* case-insensitive resolution of one path component inside dir */
static int ci_component(char *dir, const char *comp, int must_exist)
{
    DIR *d = opendir(dir[0] ? dir : ".");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcasecmp(e->d_name, comp)) {
                strcat(dir, "/"); strcat(dir, e->d_name); closedir(d); return 1;
            }
        }
        closedir(d);
    }
    if (must_exist) return 0;
    strcat(dir, "/"); strcat(dir, comp);
    for (char *p = dir + strlen(dir) - strlen(comp); *p; p++) *p = toupper((unsigned char)*p);
    return 1;
}
#endif

/* The replays (REPxxxx.RPL) and Time Attack ghosts (attackN.rpl) of an extra track (phys_c.c s1x_apply) live in their own
 * folder replays\<this>: the game names them after England's slot. Empty = the game's folder. */
char dos_replay_dir[16];
/* Convert a DOS path (as seen by the game) to a host path. */
int dos_to_host(const char *dpath, char *out, size_t outsz)
{
    char tmp[256]; int drive = rt.cur_drive;
    const char *p = dpath;
    if (p[0] && p[1] == ':') { drive = toupper((unsigned char)p[0]) - 'A'; p += 2; }
    if (*p == '\\' || *p == '/') snprintf(tmp, sizeof tmp, "%s", p);
    else snprintf(tmp, sizeof tmp, "%s%s%s", rt.cwd, (rt.cwd[strlen(rt.cwd) - 1] == '\\') ? "" : "\\", p);
    const char *root = (drive == 3) ? rt.cd_dir : rt.game_dir;
    /* normalize components, resolve . and .. */
    char comps[32][64]; int n = 0;
    char *save, *tok = strtok_r(tmp, "\\/", &save);
    while (tok) {
        if (!strcmp(tok, ".")) {}
        else if (!strcmp(tok, "..")) { if (n) n--; }
        else if (n < 32) { snprintf(comps[n++], 64, "%s", tok); }
        tok = strtok_r(NULL, "\\/", &save);
    }
#ifdef _WIN32
    if (dos_replay_dir[0] && root == rt.game_dir && n >= 2 && n < 32 && !strcasecmp(comps[n - 2], "replays") && (!strncasecmp(comps[n - 1], "REP", 3) || !strncasecmp(comps[n - 1], "attack", 6))) {
        snprintf(comps[n], 64, "%s", comps[n - 1]); snprintf(comps[n - 1], 64, "%s", dos_replay_dir); n++;
        snprintf(out, outsz, "%s", root); for (int i = 0; i < n - 1; i++) { strncat(out, "\\", outsz - strlen(out) - 1); strncat(out, comps[i], outsz - strlen(out) - 1); }
        _mkdir(out); }
    snprintf(out, outsz, "%s", root);
    for (int i = 0; i < n; i++) { strncat(out, "\\", outsz - strlen(out) - 1); strncat(out, comps[i], outsz - strlen(out) - 1); }
#else
    char buf[1024]; snprintf(buf, sizeof buf, "%s", root);
    for (int i = 0; i < n; i++) ci_component(buf, comps[i], 0);
    snprintf(out, outsz, "%s", buf);
#endif
    return 0;
}

/* ---------------------------------------------------------------- handles */
#define MAX_FILES 64
static FILE *files[MAX_FILES];
static char  file_names[MAX_FILES][64];
static int ftrace[MAX_FILES];   /* env S2FILETRACE: reads / seeks of the track files logged */

static int alloc_handle(FILE *f, const char *name)
{
    for (int i = 5; i < MAX_FILES; i++) if (!files[i]) { files[i] = f; snprintf(file_names[i], 64, "%s", name); return i; }
    return -1;
}

/* ------------------------------------------------------------- find first */
typedef struct { char pattern[16]; char hostdir[512]; int index; uint8_t attr; } FindState;
static FindState find_state;

static int wild_match(const char *pat, const char *name)
{
    /* DOS 8.3 matching: split name/ext */
    char pn[16] = "", pe[8] = "", nn[16] = "", ne[8] = "";
    const char *d = strchr(pat, '.');
    if (d) { snprintf(pn, sizeof pn, "%.*s", (int)(d - pat), pat); snprintf(pe, sizeof pe, "%s", d + 1); }
    else { snprintf(pn, sizeof pn, "%s", pat); strcpy(pe, "*"); if (!strcmp(pat, "*")) strcpy(pe, "*"); else pe[0] = 0; }
    d = strrchr(name, '.');
    if (d && d != name) { snprintf(nn, sizeof nn, "%.*s", (int)(d - name), name); snprintf(ne, sizeof ne, "%s", d + 1); }
    else snprintf(nn, sizeof nn, "%s", name);
    if (strlen(nn) > 8 || strlen(ne) > 3) return 0;
    for (int part = 0; part < 2; part++) {
        const char *a = part ? pe : pn, *b = part ? ne : nn;
        int len = part ? 3 : 8;
        for (int i = 0; i < len; i++) {
            char ca = a[i] ? toupper((unsigned char)a[i]) : ' ';
            char cb = (i < (int)strlen(b)) ? toupper((unsigned char)b[i]) : ' ';
            if (ca == '*') break;
            if (ca == '?') continue;
            if (ca != cb) return 0;
            if (!a[i]) break;
        }
    }
    return 1;
}

static int find_next(void)
{
    uint8_t *dta = LIN(rt.dta_lin);
#ifdef _WIN32
    char spec[600]; snprintf(spec, sizeof spec, "%s\\*", find_state.hostdir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(spec, &fd); int idx = 0;
    if (h == INVALID_HANDLE_VALUE) return 0x12;
    do {
        const char *nm = fd.cFileName; int isdir = !!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        uint32_t size = fd.nFileSizeLow;
#else
    DIR *d = opendir(find_state.hostdir); int idx = 0;
    if (!d) return 0x12;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *nm = e->d_name; struct stat st; char full[1100];
        snprintf(full, sizeof full, "%s/%s", find_state.hostdir, nm);
        if (stat(full, &st)) continue;
        int isdir = S_ISDIR(st.st_mode); uint32_t size = (uint32_t)st.st_size;
#endif
        if (nm[0] == '.' ) goto next;
        if (isdir && !(find_state.attr & 0x10)) goto next;
        if (!wild_match(find_state.pattern, nm)) goto next;
        if (idx++ < find_state.index) goto next;
        find_state.index++;
        memset(dta + 0x15, 0, 43 - 0x15);
        dta[0x15] = isdir ? 0x10 : 0x20;
        dta[0x16] = 0; dta[0x17] = 0x60; dta[0x18] = 0x21; dta[0x19] = 0x21; /* fake time/date */
        memcpy(dta + 0x1a, &size, 4);
        for (int i = 0; nm[i] && i < 12; i++) dta[0x1e + i] = toupper((unsigned char)nm[i]);
#ifdef _WIN32
        FindClose(h);
#else
        closedir(d);
#endif
        return 0;
    next:;
#ifdef _WIN32
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    }
    closedir(d);
#endif
    return 0x12;
}

/* ------------------------------------------------------------------ INT 21 */
static char *dos_str(uint32_t lin) { return (char *)LIN(lin); }

int int21(CPU *c)
{
    int ah = AH(c);
    char hp[1024];
    switch (ah) {
    case 0x02: putchar(c->edx & 0xff); return 0;
    case 0x06: if ((c->edx & 0xff) != 0xff) putchar(c->edx & 0xff); else { SET_AL(c, 0); c->eflags |= ZF; } return 0;
    case 0x09: { char *s = dos_str(c->edx); while (*s != '$') putchar(*s++); fflush(stdout); return 0; }
    case 0x0b: SET_AL(c, 0); return 0;
    case 0x0e: rt.cur_drive = c->edx & 0xff; SET_AL(c, 26); return 0;
    case 0x19: SET_AL(c, rt.cur_drive); return 0;
    case 0x1a: rt.dta_lin = c->edx; return 0;
    case 0x25: {   /* flat extender: sets the protected-mode vector */
        extern FarPtr32 pm_vec[256];
        pm_vec[AL(c)].sel = SEL_FLAT_CS; pm_vec[AL(c)].off = c->edx;
        LOG("int21/25 set PM vector %02x -> %08x", AL(c), c->edx); return 0; }
    case 0x2a: { time_t t = time(0); struct tm *m = localtime(&t);
        SET_CX(c, m->tm_year + 1900); SET_DX(c, (m->tm_mon + 1) << 8 | m->tm_mday); SET_AL(c, m->tm_wday); return 0; }
    case 0x2c: { uint32_t ms = host_ticks_ms(); time_t t = time(0); struct tm *m = localtime(&t);
        SET_CX(c, m->tm_hour << 8 | m->tm_min); SET_DX(c, m->tm_sec << 8 | (ms / 10) % 100); return 0; }
    case 0x30:
        /* Report a "CB"-style flat extender: the Watcom startup then takes a
         * path that only uses flat pointers (no PSP/environment selectors). */
        c->eax = 0x42430000u | 0x0007;   /* 'CB' + DOS 7.0 */
        c->edx = rt.info_lin;
        c->ebx = 0;
        return 0;
    case 0x33: SET_DX(c, 0); return 0;
    case 0x35: { extern FarPtr32 pm_vec[256];
        c->ebx = pm_vec[AL(c)].off ? pm_vec[AL(c)].off : THUNK_BASE + 0x100 + AL(c) * 4; c->es = SEL_FLAT_CS; return 0; }
    case 0x36: SET_AX(c, 64); SET_BX(c, 0x7fff); SET_CX(c, 512); SET_DX(c, 0xffff); return 0;
    case 0x39:
        dos_to_host(dos_str(c->edx), hp, sizeof hp);
#ifdef _WIN32
        _mkdir(hp);
#else
        mkdir(hp, 0755);
#endif
        set_cf(c, 0); return 0;
    case 0x3b: {
        const char *p = dos_str(c->edx);
        if (p[0] && p[1] == ':') { rt.cur_drive = toupper((unsigned char)p[0]) - 'A'; p += 2; }
        if (*p == '\\') snprintf(rt.cwd, sizeof rt.cwd, "%s", p);
        else if (*p) { char t[128]; snprintf(t, sizeof t, "%s%s%s", rt.cwd, strcmp(rt.cwd, "\\") ? "\\" : "", p); snprintf(rt.cwd, sizeof rt.cwd, "%s", t); }
        LOG("chdir -> %c:%s", 'A' + rt.cur_drive, rt.cwd);
        set_cf(c, 0); return 0; }
    case 0x3c: case 0x5b: {
        dos_to_host(dos_str(c->edx), hp, sizeof hp);
        FILE *f = fopen(hp, "w+b");
        if (!f) { LOG("create %s FAILED", hp); SET_AX(c, 3); set_cf(c, 1); return 0; }
        int h = alloc_handle(f, dos_str(c->edx));
        LOG("create '%s' -> %d", dos_str(c->edx), h);
        SET_AX(c, h); set_cf(c, 0); return 0; }
    case 0x3d: {
        dos_to_host(dos_str(c->edx), hp, sizeof hp);
        if (!getenv("S2SOUND") && strcasestr(dos_str(c->edx), ".386")) { LOG("open '%s' refused (sound disabled)", dos_str(c->edx)); SET_AX(c, 2); set_cf(c, 1); return 0; }
        {   /* env S2REDIR="a=hostpath;b=hostpath": a guest file name ending in a is read from hostpath instead (other games' data, e.g. Screamer Rally tracks) */
            extern char dos_redir_extra[], dos_redir_cars[];   /* set at run time (phys_c.c: the extra tracks of the Arcade / Time Attack lists, the
                                                                * Screamer Rally team's cars), looked at first */
            const char *lists[2] = { dos_redir_extra[0] ? dos_redir_extra : getenv("S2REDIR"), dos_redir_cars }, *g = dos_str(c->edx); size_t gl = strlen(g); int done = 0;
            for (int li = 0; li < 2 && !done; li++) for (const char *r = lists[li]; r && *r;) {
                const char *eq = strchr(r, '='), *sc = strchr(r, ';'); if (!eq) break; if (!sc) sc = r + strlen(r);
                size_t al = (size_t)(eq - r);
                if (eq < sc && al <= gl && !strncasecmp(g + gl - al, r, al)) { snprintf(hp, sizeof hp, "%.*s", (int)(sc - eq - 1), eq + 1); LOG("open '%s' redirected to %s (S2REDIR)", g, hp); done = 1; break; }
                r = *sc ? sc + 1 : sc;
            } }
        int mode = AL(c) & 3;
        FILE *f = fopen(hp, mode == 0 ? "rb" : "r+b");
        if (!f && mode) f = fopen(hp, "rb");
        if (!f) { LOG("open '%s' (%s) -> not found", dos_str(c->edx), hp); SET_AX(c, 2); set_cf(c, 1); return 0; }
        int h = alloc_handle(f, dos_str(c->edx));
        { static int e = -1; if (e < 0) e = getenv("S2FILETRACE") ? 1 : 0; ftrace[h] = e && strcasestr(dos_str(c->edx), "map") != NULL; }
        if (rt.trace || strcasestr(dos_str(c->edx), "map")) LOG("open '%s' -> %d", dos_str(c->edx), h);   /* track files always logged (which track a race uses) */
        SET_AX(c, h); set_cf(c, 0); return 0; }
    case 0x3e: {
        int h = BX(c);
        if (h >= 5 && h < MAX_FILES && files[h]) { fclose(files[h]); files[h] = 0; }
        set_cf(c, 0); return 0; }
    case 0x3f: {
        int h = BX(c);
        if (h == 0) { SET_AX(c, 0); set_cf(c, 0); return 0; }
        if (h >= MAX_FILES || !files[h]) { SET_AX(c, 6); set_cf(c, 1); return 0; }
        long p0 = ftell(files[h]); size_t n = fread(LIN(c->edx), 1, c->ecx, files[h]);
        if (ftrace[h]) {   /* + the code addresses (LE) found on the guest stack: the callers */
            extern uint32_t rc_delta; char cs[200]; int k = 0, m = 0;
            for (int i = 0; i < 64 && m < 8; i++) { uint32_t v; memcpy(&v, LIN(c->esp + 4 * i), 4); v -= rc_delta;
                if (v >= 0x10000 && v < 0xf2000) { k += snprintf(cs + k, sizeof cs - k, " %x", v); m++; } }
            cs[k] = 0;
            LOG("read h%d at %ld: %u asked, %u got -> %08x  callers%s", h, p0, c->ecx, (unsigned)n, c->edx, cs);
        }
        c->eax = (uint32_t)n; set_cf(c, 0); return 0; }
    case 0x40: {
        int h = BX(c);
        if (h == 1 || h == 2) { fwrite(LIN(c->edx), 1, c->ecx, stdout); fflush(stdout); c->eax = c->ecx; set_cf(c, 0); return 0; }
        if (h >= MAX_FILES || !files[h]) { SET_AX(c, 6); set_cf(c, 1); return 0; }
        size_t n = c->ecx ? fwrite(LIN(c->edx), 1, c->ecx, files[h]) : 0;
        c->eax = (uint32_t)n; set_cf(c, 0); return 0; }
    case 0x41:
        dos_to_host(dos_str(c->edx), hp, sizeof hp);
        if (remove(hp)) { SET_AX(c, 2); set_cf(c, 1); } else set_cf(c, 0);
        return 0;
    case 0x42: {
        int h = BX(c);
        if (h >= MAX_FILES || !files[h]) { SET_AX(c, 6); set_cf(c, 1); return 0; }
        int32_t off = (int32_t)((CX(c) << 16) | DX(c));
        fseek(files[h], off, AL(c) == 0 ? SEEK_SET : AL(c) == 1 ? SEEK_CUR : SEEK_END);
        long pos = ftell(files[h]);
        if (ftrace[h]) LOG("seek h%d %d mode %d -> %ld", h, off, AL(c), pos);
        SET_AX(c, pos & 0xffff); SET_DX(c, pos >> 16); set_cf(c, 0); return 0; }
    case 0x43: {
        dos_to_host(dos_str(c->edx), hp, sizeof hp);
        FILE *f = fopen(hp, "rb");
        if (!f) {
#ifndef _WIN32
            struct stat st; if (!stat(hp, &st) && S_ISDIR(st.st_mode)) { SET_CX(c, 0x10); set_cf(c, 0); return 0; }
#endif
            SET_AX(c, 2); set_cf(c, 1); return 0; }
        fclose(f); SET_CX(c, 0x20); set_cf(c, 0); return 0; }
    case 0x44:
        switch (AL(c)) {
        case 0x00: SET_DX(c, BX(c) < 5 ? 0x80d3 : 0x0002); set_cf(c, 0); return 0;
        case 0x08: SET_AX(c, 1); set_cf(c, 0); return 0;
        case 0x09: SET_DX(c, 0); set_cf(c, 0); return 0;
        default: set_cf(c, 0); SET_AX(c, 0); return 0;
        }
    case 0x47: { char *o = dos_str(c->esi); snprintf(o, 64, "%s", rt.cwd + (rt.cwd[0] == '\\')); set_cf(c, 0); return 0; }
    case 0x48:
        if (c->eax & 0x80000000u) {      /* flat extender: allocate EBX bytes, return linear in EAX */
            uint32_t a = heap_alloc(c->ebx);
            if (rt.trace) LOG("flat alloc %u -> %08x", c->ebx, a);
            if (!a) { set_cf(c, 1); c->eax = 8; } else { c->eax = a; set_cf(c, 0); }
            return 0;
        }
        { uint32_t largest; uint32_t seg = dosmem_alloc(BX(c), &largest);
        if (!seg) { SET_AX(c, 8); SET_BX(c, largest); set_cf(c, 1); } else { SET_AX(c, seg); set_cf(c, 0); } return 0; }
    case 0x49: dosmem_free(c->es); set_cf(c, 0); return 0;
    case 0x4a: set_cf(c, 0); return 0;   /* resize PSP block: always fine */
    case 0x4c: LOG("game exit code %d (caller %08x)", AL(c), *(uint32_t *)LIN(c->esp)); host_exit(AL(c)); return 0;
    case 0x4e: {
        const char *spec = dos_str(c->edx);
        const char *slash = strrchr(spec, '\\'); if (!slash) slash = strrchr(spec, ':');
        char dir[256] = ".";
        if (slash) { snprintf(dir, sizeof dir, "%.*s", (int)(slash - spec + (slash[0] == ':' )), spec); if (!dir[0]) strcpy(dir, "\\"); }
        dos_to_host(dir, find_state.hostdir, sizeof find_state.hostdir);
        snprintf(find_state.pattern, sizeof find_state.pattern, "%s", slash ? slash + 1 : spec);
        find_state.index = 0; find_state.attr = CX(c);
        int r = find_next();
        if (rt.trace) LOG("findfirst '%s' -> %d", spec, r);
        if (r) { SET_AX(c, r); set_cf(c, 1); } else set_cf(c, 0);
        return 0; }
    case 0x4f: { int r = find_next(); if (r) { SET_AX(c, r); set_cf(c, 1); } else set_cf(c, 0); return 0; }
    case 0x56: { char hp2[1024]; dos_to_host(dos_str(c->edx), hp, sizeof hp); dos_to_host(dos_str(c->edi), hp2, sizeof hp2);
        if (rename(hp, hp2)) { SET_AX(c, 5); set_cf(c, 1); } else set_cf(c, 0); return 0; }
    case 0x57: SET_CX(c, 0); SET_DX(c, 0x2121); set_cf(c, 0); return 0;
    case 0x62: c->ebx = rt.psp_lin >> 4; return 0;
    case 0xff:
        /* DOS/4GW presence check (AX=FF00h). Answer "not DOS/4GW". */
        return 0;
    }
    LOG("int21 AH=%02x AL=%02x unhandled (eip=%08x)", ah, AL(c), c->eip);
    set_cf(c, 1);
    return 0;
}

char dos_redir_extra[512];   /* "a=hostpath;b=hostpath", like env S2REDIR (empty = none) */
char dos_redir_cars[512];    /* the same for the cars (phys_c.c: the Screamer Rally team) */
