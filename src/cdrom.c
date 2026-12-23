/* Virtual CD-ROM drive backed by a CUE/BIN image (MSCDEX device driver
 * requests). Data sectors are read from the image; audio tracks are played
 * by the audio mixer (cdaudio_* hooks), with positions tracked in real time
 * so the game's Q-channel / status polling behaves like a real drive. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef struct { int number, audio; uint32_t lba; uint64_t file_off; } CdTrack;
static CdTrack trk[100];
static int ntrk;
static uint32_t leadout_lba;
static FILE *bin;
static char bin_path[1024];

/* audio state */
static int playing, paused;
static uint32_t play_start, play_end, play_pos_at_start, play_t0;
uint32_t cd_play_lba(void);
static volatile int alt_disc, alt_want, alt_on; static volatile uint32_t alt_start, alt_len;   /* other discs (end of file) */

static void alt_play(uint32_t start);
static void lba_to_msf(uint32_t lba, int *m, int *s, int *f) { lba += 150; *m = lba / 4500; *s = (lba / 75) % 60; *f = lba % 75; }

int cdrom_open(const char *cue_path)
{
    FILE *f = fopen(cue_path, "r");
    if (!f) { LOG("cdrom: cannot open %s", cue_path); return -1; }
    char line[512]; uint32_t pregap_total = 0; int cur = -1;
    while (fgets(line, sizeof line, f)) {
        char *p = line; while (isspace((unsigned char)*p)) p++;
        if (!strncasecmp(p, "FILE", 4)) {
            char *q1 = strchr(p, '"'), *q2 = q1 ? strchr(q1 + 1, '"') : 0;
            if (q1 && q2) {
                char dir[1024]; snprintf(dir, sizeof dir, "%s", cue_path);
                char *sl = strrchr(dir, '/'); char *bs = strrchr(dir, '\\'); if (bs > sl) sl = bs;
                if (sl) sl[1] = 0; else dir[0] = 0;
                snprintf(bin_path, sizeof bin_path, "%s%.*s", dir, (int)(q2 - q1 - 1), q1 + 1);
            }
        } else if (!strncasecmp(p, "TRACK", 5)) {
            int n; char mode[32];
            if (sscanf(p + 5, "%d %31s", &n, mode) == 2 && ntrk < 99) {
                cur = ntrk++; trk[cur].number = n; trk[cur].audio = !strncasecmp(mode, "AUDIO", 5);
            }
        } else if (!strncasecmp(p, "PREGAP", 6) && cur >= 0) {
            int m, s, fr; if (sscanf(p + 6, "%d:%d:%d", &m, &s, &fr) == 3) pregap_total += (m * 60 + s) * 75 + fr;
        } else if (!strncasecmp(p, "INDEX", 5) && cur >= 0) {
            int idx, m, s, fr;
            if (sscanf(p + 5, "%d %d:%d:%d", &idx, &m, &s, &fr) == 4 && idx == 1) {
                uint32_t file_frames = (m * 60 + s) * 75 + fr;
                trk[cur].file_off = (uint64_t)file_frames * 2352;
                trk[cur].lba = file_frames + pregap_total;
            }
        }
    }
    fclose(f);
    bin = fopen(bin_path, "rb");
    if (!bin) { LOG("cdrom: cannot open image %s", bin_path); return -1; }
    fseek(bin, 0, SEEK_END);
    uint64_t sz = (uint64_t)ftell(bin);
    leadout_lba = (uint32_t)(sz / 2352) + pregap_total;
    LOG("cdrom: %s, %d tracks, lead-out at LBA %u", bin_path, ntrk, leadout_lba);
    return 0;
}

int cdrom_present(void) { return bin != NULL; }

/* Read audio PCM (16-bit stereo 44.1 kHz) at a given LBA, used by the mixer. */
int cdrom_read_audio(uint32_t lba, uint8_t *out2352)
{
    if (!bin) return -1;
    for (int i = ntrk - 1; i >= 0; i--) if (lba >= trk[i].lba) {
        uint64_t off = trk[i].file_off + (uint64_t)(lba - trk[i].lba) * 2352;
        fseek(bin, (long)off, SEEK_SET);
        return fread(out2352, 1, 2352, bin) == 2352 ? 0 : -1;
    }
    return -1;
}
static int read_data(uint32_t lba, uint8_t *dst, int raw)
{
    if (!bin) return -1;
    for (int i = ntrk - 1; i >= 0; i--) if (lba >= trk[i].lba) {
        if (trk[i].audio) return -1;
        uint64_t off = trk[i].file_off + (uint64_t)(lba - trk[i].lba) * 2352 + (raw ? 0 : 16);
        fseek(bin, (long)off, SEEK_SET);
        return fread(dst, 1, raw ? 2352 : 2048, bin) == (size_t)(raw ? 2352 : 2048) ? 0 : -1;
    }
    return -1;
}

uint32_t cd_play_lba(void)
{
    if (!playing) return play_pos_at_start;
    uint32_t pos = play_pos_at_start + (host_ticks_ms() - play_t0) * 75 / 1000;
    if (pos >= play_end) { playing = 0; play_pos_at_start = play_end; return play_end; }
    return pos;
}
int cdaudio_playing(void) { return playing && cd_play_lba() < play_end; }

static uint8_t bcd(int v) { return (uint8_t)((v / 10) << 4 | (v % 10)); }
static uint32_t far_lin(const uint8_t *p) { uint16_t off, seg; memcpy(&off, p, 2); memcpy(&seg, p + 2, 2); return ((uint32_t)seg << 4) + off; }
static uint32_t addr_to_lba(int mode, uint32_t v)
{
    if (mode == 1) { int f = v & 0xff, s = (v >> 8) & 0xff, m = (v >> 16) & 0xff; return (uint32_t)(m * 4500 + s * 75 + f) - 150; }
    return v;
}
static int track_of(uint32_t lba) { int t = 0; for (int i = 0; i < ntrk; i++) if (lba >= trk[i].lba) t = i; return t; }

void cdrom_request(CPU *c)
{
    uint8_t *req = LIN(c->ebx);
    uint16_t status = 0x0100;   /* done */
    switch (req[2]) {
    case 3: {      /* IOCTL input */
        uint8_t *cb = LIN(far_lin(req + 0xe));
        switch (cb[0]) {
        case 0: memset(cb + 1, 0, 4); break;
        case 1: { uint32_t l = cd_play_lba(); if (cb[1] == 1) { int m, s, f; lba_to_msf(l, &m, &s, &f); cb[2] = f; cb[3] = s; cb[4] = m; cb[5] = 0; } else memcpy(cb + 2, &l, 4); } break;
        case 4: memset(cb + 1, 0, 8); break;
        case 6: { uint32_t ds = 0x00000310u; memcpy(cb + 1, &ds, 4); } break;   /* door closed, audio, read raw */
        case 7: { uint16_t ss = cb[1] ? 2352 : 2048; memcpy(cb + 2, &ss, 2); } break;
        case 8: memcpy(cb + 1, &leadout_lba, 4); break;
        case 9: cb[1] = 1; break;                                               /* media not changed */
        case 10: { int m, s, f; lba_to_msf(leadout_lba, &m, &s, &f);
            cb[1] = ntrk ? trk[0].number : 1; cb[2] = ntrk ? trk[ntrk - 1].number : 1; cb[3] = f; cb[4] = s; cb[5] = m; cb[6] = 0; } break;
        case 11: { int t = cb[1], m, s, f; int i;
            for (i = 0; i < ntrk && trk[i].number != t; i++) {}
            if (i == ntrk) { status = 0x8100 | 0x08; break; }
            lba_to_msf(trk[i].lba, &m, &s, &f);
            cb[2] = f; cb[3] = s; cb[4] = m; cb[5] = 0; cb[6] = trk[i].audio ? 0x01 : 0x41; } break;
        case 12: { uint32_t l = cd_play_lba(); int t = track_of(l); int m, s, f, rm, rs, rf;
            lba_to_msf(l, &m, &s, &f); uint32_t rel = l - (ntrk ? trk[t].lba : 0); rel -= 150; lba_to_msf(rel, &rm, &rs, &rf);
            cb[1] = ntrk && trk[t].audio ? 0x01 : 0x41; cb[2] = bcd(ntrk ? trk[t].number : 1); cb[3] = 1;
            cb[4] = rm; cb[5] = rs; cb[6] = rf; cb[7] = 0; cb[8] = m; cb[9] = s; cb[10] = f; } break;
        case 15: { uint16_t ps = paused ? 1 : 0; memcpy(cb + 1, &ps, 2);
            memcpy(cb + 3, &play_start, 4); memcpy(cb + 7, &play_end, 4); } break;
        default: LOG("cdrom: ioctl input %d unsupported", cb[0]); break;
        }
        break; }
    case 12: break;       /* IOCTL output: eject/lock/reset/close: accept */
    case 13: case 14: break;
    case 128: {           /* read long */
        uint16_t cnt; uint32_t start; memcpy(&cnt, req + 0x12, 2); memcpy(&start, req + 0x14, 4);
        int raw = req[0x18] == 1;
        uint32_t lba = addr_to_lba(req[0xd], start);
        uint8_t *dst = LIN(far_lin(req + 0xe));
        { static int n; if (rt.trace && n++ < 200) LOG("cdrom: read lba %u x%u raw=%d", lba, cnt, raw); }
        for (int i = 0; i < cnt; i++) if (read_data(lba + i, dst + i * (raw ? 2352 : 2048), raw)) { status = 0x8100 | 0x0b; break; }
        break; }
    case 130: break;      /* seek */
    case 132: {           /* play audio */
        uint32_t start, n; memcpy(&start, req + 0x0e, 4); memcpy(&n, req + 0x12, 4);
        play_start = addr_to_lba(req[0xd], start); play_end = play_start + n;
        play_pos_at_start = play_start; play_t0 = host_ticks_ms(); playing = 1; paused = 0;
        LOG("cdrom: play LBA %u..%u (track %d)", play_start, play_end, ntrk ? trk[track_of(play_start)].number : 0);
        alt_play(play_start);
        break; }
    case 133:             /* stop audio */
        if (playing) { play_pos_at_start = cd_play_lba(); playing = 0; paused = 1; }
        else { paused = 0; play_pos_at_start = 0; }
        break;
    case 136:             /* resume */
        if (paused) { play_t0 = host_ticks_ms(); playing = 1; paused = 0; }
        break;
    default: LOG("cdrom: request %d unsupported", req[2]); break;
    }
    if (cdaudio_playing()) status |= 0x0200;   /* busy = audio playing */
    memcpy(req + 3, &status, 2);
}

/* separate handle for the audio thread */
void *cdrom_audio_open(void) { return bin_path[0] ? fopen(bin_path, "rb") : NULL; }
static int alt_read(uint32_t lba, uint8_t *out2352);
int cdrom_read_audio_h(void *fh, uint32_t lba, uint8_t *out2352)
{
    FILE *f = fh;
    if (alt_on && lba >= play_start && lba < play_end) return alt_read(lba, out2352);
    for (int i = ntrk - 1; i >= 0; i--) if (lba >= trk[i].lba) {
        if (!trk[i].audio) return -1;
        uint64_t off = trk[i].file_off + (uint64_t)(lba - trk[i].lba) * 2352;
        fseek(f, (long)off, SEEK_SET);
        return fread(out2352, 1, 2352, f) == 2352 ? 0 : -1;
    }
    return -1;
}

/* Other discs (2026-12-21): the Screamer 1 and Screamer Rally CD images, for the extra tracks of the Arcade / Time Attack
 * lists (phys_c.c s1x_apply -> cdrom_alt_play(disc, track)). While one is chosen, a race music the game plays (any audio
 * track but the menu one, track 2) sounds from that disc's track for the map (Screamer 1: GEN.DAT CD_TRACKS, Screamer
 * Rally: GAME.DAT MISC.DTR CD_TRACKS). The game still sees its own disc and track (positions, end of track); only the sound
 * read by the mixer comes from the other disc, looped. */
typedef struct { CdTrack trk[100]; int ntrk; char path[1024]; uint32_t end_lba; } AltDisc;
static AltDisc alt[3];   /* [1] Screamer 1, [2] Screamer Rally */

int cdrom_alt_open(int which, const char *cue_path)
{
    if (which < 1 || which > 2) return -1;
    AltDisc *A = &alt[which]; static const char *nm[3] = { "", "Screamer 1", "Screamer Rally" };
    FILE *f = fopen(cue_path, "r"); if (!f) { LOG("cdrom: %s disc not found (%s): its tracks play Screamer 2 music", nm[which], cue_path); return -1; }
    char line[512]; int cur = -1;
    while (fgets(line, sizeof line, f)) {
        char *p = line; while (isspace((unsigned char)*p)) p++;
        if (!strncasecmp(p, "FILE", 4)) {
            char *q1 = strchr(p, '"'), *q2 = q1 ? strchr(q1 + 1, '"') : 0;
            if (q1 && q2) { char dir[1024]; snprintf(dir, sizeof dir, "%s", cue_path);
                char *sl = strrchr(dir, '/'), *bs = strrchr(dir, '\\'); if (bs > sl) sl = bs; if (sl) sl[1] = 0; else dir[0] = 0;
                snprintf(A->path, sizeof A->path, "%s%.*s", dir, (int)(q2 - q1 - 1), q1 + 1); }
        } else if (!strncasecmp(p, "TRACK", 5)) {
            int n; char mode[32];
            if (sscanf(p + 5, "%d %31s", &n, mode) == 2 && A->ntrk < 99) { cur = A->ntrk++; A->trk[cur].number = n; A->trk[cur].audio = !strncasecmp(mode, "AUDIO", 5); }
        } else if (!strncasecmp(p, "INDEX", 5) && cur >= 0) {
            int idx, m, s, fr;
            if (sscanf(p + 5, "%d %d:%d:%d", &idx, &m, &s, &fr) == 4 && idx == 1) { uint32_t ff = (m * 60 + s) * 75 + fr; A->trk[cur].file_off = (uint64_t)ff * 2352; A->trk[cur].lba = ff; }
        }
    }
    fclose(f);
    FILE *b = fopen(A->path, "rb"); if (!b) { LOG("cdrom: %s disc image missing (%s)", nm[which], A->path); A->ntrk = 0; return -1; }
    fseek(b, 0, SEEK_END); A->end_lba = (uint32_t)((uint64_t)ftell(b) / 2352); fclose(b);
    LOG("cdrom: %s disc %s, %d tracks (music of its tracks)", nm[which], A->path, A->ntrk);
    return 0;
}
/* the extra track chosen: its disc (1 Screamer 1, 2 Screamer Rally, 0 none) and audio track */
void cdrom_alt_play(int disc, int track)
{
    int want = disc >= 1 && disc <= 2 && alt[disc].ntrk ? track : 0;
    if (want != alt_want || disc != alt_disc) LOG("cdrom: race music %s", want ? (disc == 2 ? "from the Screamer Rally disc" : "from the Screamer 1 disc") : "from the Screamer 2 disc");
    alt_on = 0; alt_disc = want ? disc : 0; alt_want = want;
}
static void alt_play(uint32_t start)
{
    alt_on = 0;
    if (!alt_want || !ntrk || trk[track_of(start)].number == 2) return;   /* menu music stays */
    const AltDisc *A = &alt[alt_disc];
    for (int i = 0; i < A->ntrk; i++) if (A->trk[i].number == alt_want && A->trk[i].audio) {
        uint32_t e = i + 1 < A->ntrk ? A->trk[i + 1].lba : A->end_lba;
        alt_start = A->trk[i].lba; alt_len = e > alt_start ? e - alt_start : 1; alt_on = 1;
        LOG("cdrom: playing %s disc track %d instead (%u sectors)", alt_disc == 2 ? "Screamer Rally" : "Screamer 1", alt_want, alt_len);
        return;
    }
}
static int alt_read(uint32_t lba, uint8_t *out2352)
{
    static FILE *af[3]; int d = alt_disc;
    if (d < 1 || d > 2) return -1;
    if (!af[d]) af[d] = fopen(alt[d].path, "rb"); if (!af[d]) return -1;
    uint32_t rel = lba >= play_start ? lba - play_start : 0;
    uint64_t off = (uint64_t)(alt_start + rel % alt_len) * 2352;
    fseek(af[d], (long)off, SEEK_SET);   /* images under 2 GB */
    return fread(out2352, 1, 2352, af[d]) == 2352 ? 0 : -1;
}
