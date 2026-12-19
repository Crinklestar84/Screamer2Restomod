/* Sound: replacement for the HMI SOS digital driver + CD audio.
 * The game's own SOS library code is kept (it manages its sample slots);
 * only the driver is replaced. sosDIGIInitDriver is trapped (INT F5h) and
 * builds a driver record whose slot array the mixer below reads directly:
 *   slot = copy of the game's 0xF0-byte start structure
 *   +00 sample pointer   +0C size (bytes)   +1C sample id
 *   +21 flags (0x80 active, 0x40 stop requested)
 *   +2C volume (0..7FFF, low/high word = left/right)
 *   +30 loop count (FFFFFFFF = forever), +34 playback rate (Hz), +38 bits (8)
 * CD audio tracks are streamed from the BIN image and mixed in. */
#include "runtime.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define MIX_RATE 44100
#define NSLOT 32
#define SLOT_SIZE 0xF0
#define MARK 0x53324D58u        /* "XM2S": slot already picked up by the mixer */

uint32_t va_to_lin_pub(uint32_t va);
int cdrom_read_audio_h(void *fh, uint32_t lba, uint8_t *out);
void *cdrom_audio_open(void);
uint32_t cd_play_lba(void);
int cdaudio_playing(void);
int cdrom_track_end(void);

static uint32_t drv_lin, slots_lin, master_vol_lin;
static struct { uint32_t pos_fx; int active; uint32_t loops; } voice[NSLOT];   /* 16.16 position in samples */
static int sound_ready;
static int log_starts;
uint32_t sound_starts_by_id[256];

/* INT F5h: sosDIGIInitDriver(hw_info* = EAX, handle_out* = EDX) -> 0 */
void sound_init_driver(CPU *c)
{
    if (!drv_lin) {
        drv_lin = heap_alloc(0x1000);
        slots_lin = heap_alloc(NSLOT * SLOT_SIZE);
        memset(LIN(drv_lin), 0, 0x1000);
        memset(LIN(slots_lin), 0, NSLOT * SLOT_SIZE);
        uint32_t n = NSLOT; memcpy(LIN(drv_lin + 0x14), &n, 4);
        memcpy(LIN(drv_lin + 0x58), &slots_lin, 4);
    }
    uint32_t table = va_to_lin_pub(0x135b84);
    if (table) memcpy(LIN(table), &drv_lin, 4);            /* driver handle 0 */
    master_vol_lin = va_to_lin_pub(0x1376b4);
    uint32_t zero = 0;
    if (c->edx) memcpy(LIN(c->edx), &zero, 4);
    c->eax = 0;
    sound_ready = 1;
    log_starts = 40;
    LOG("sound: digital driver emulated (%d voices)", NSLOT);
}

/* mix `frames` stereo frames of signed 16-bit into out */
void sound_mix(int16_t *out, int frames)
{
    static int32_t acc[4096 * 2];
    if (frames > 4096) frames = 4096;
    memset(acc, 0, frames * 2 * sizeof(int32_t));

    { static uint32_t last; uint32_t now = host_ticks_ms();
      if (sound_ready && now - last > 5000) { last = now; char b[600]; int o = 0;
        for (int i = 0; i < NSLOT; i++) { uint8_t *s = LIN(slots_lin + i * SLOT_SIZE); if (!(s[0x21] & 0x80)) continue;
            uint32_t id, v, r; memcpy(&id, s + 0x1c, 4); memcpy(&v, s + 0x2c, 4); memcpy(&r, s + 0x34, 4);
            o += snprintf(b + o, 600 - o, " [%d id%u v%08x r%u]", i, id, v, r); }
        uint32_t m = 0; if (master_vol_lin) memcpy(&m, LIN(master_vol_lin), 4);
        LOG("sound: master %04x voices%s", m, b); } }
    if (sound_ready) {
        uint32_t master = 0x7fff;
        if (master_vol_lin) { memcpy(&master, LIN(master_vol_lin), 4); master &= 0x7fff; }
        for (int i = 0; i < NSLOT; i++) {
            uint8_t *s = LIN(slots_lin + i * SLOT_SIZE);
            if (!(s[0x21] & 0x80)) { voice[i].active = 0; continue; }
            uint32_t mark; memcpy(&mark, s + 0xe4, 4);
            if (mark != MARK) {                  /* newly started sample */
                voice[i].pos_fx = 0; voice[i].active = 1; mark = MARK; memcpy(s + 0xe4, &mark, 4);
                memcpy(&voice[i].loops, s + 0x30, 4);
                { uint32_t id; memcpy(&id, s + 0x1c, 4); sound_starts_by_id[id & 255]++; }
                if (log_starts > 0) {
                    log_starts--;
                    uint32_t f[20]; memcpy(f, s, 80);
                    LOG("sound: start slot %d ptr=%08x size=%u id=%u v=%08x rate=%u mode=%u +10=%08x +30=%08x +38=%08x +40=%08x data=%02x %02x %02x %02x",
                        i, f[0], f[3], f[7], f[11], f[13], f[15], f[4], f[12], f[14], f[16], LIN(f[0])[0], LIN(f[0])[1], LIN(f[0])[2], LIN(f[0])[3]);
                }
            }
            if (s[0x21] & 0x40) { s[0x21] &= ~0xC0; voice[i].active = 0; continue; }
            uint32_t ptr, size, vol, rate, bits;
            memcpy(&ptr, s + 0x00, 4); memcpy(&size, s + 0x0c, 4); memcpy(&vol, s + 0x2c, 4);
            memcpy(&rate, s + 0x34, 4); memcpy(&bits, s + 0x38, 4);
            int b16 = bits == 16;
            uint32_t nsamp = b16 ? size / 2 : size;
            if (!ptr || !size) { s[0x21] &= ~0x80; continue; }
            if (rate < 1000 || rate > 96000) rate = 11025;
            int vl = (int)(vol & 0x7fff), vr = (int)((vol >> 16) & 0x7fff);
            if (!vr && vl) vr = vl;
            vl = (int)((int64_t)vl * master >> 15); vr = (int)((int64_t)vr * master >> 15);
            uint32_t step = (uint32_t)(((uint64_t)rate << 16) / MIX_RATE);
            const uint8_t *data = LIN(ptr);
            uint32_t pos = voice[i].pos_fx;
            for (int k = 0; k < frames; k++) {
                uint32_t idx = pos >> 16;
                if (idx >= nsamp) {
                    if (voice[i].loops) {
                        if (voice[i].loops != 0xffffffffu) voice[i].loops--;
                        pos -= nsamp << 16; idx = pos >> 16; if (idx >= nsamp) { pos = 0; idx = 0; }
                    } else { s[0x21] &= ~0x80; voice[i].active = 0; break; }
                }
                /* 8-bit unsigned or 16-bit signed PCM, linear interpolation */
                int a, b;
                if (b16) { int16_t x, y; memcpy(&x, data + idx * 2, 2); memcpy(&y, data + (idx + 1 < nsamp ? idx + 1 : idx) * 2, 2); a = x >> 8; b = y >> 8; }
                else { a = (int)data[idx] - 128; b = (idx + 1 < nsamp) ? (int)data[idx + 1] - 128 : a; }
                int smp = a + (((b - a) * (int)(pos & 0xffff)) >> 16);
                acc[k * 2] += smp * vl >> 9;          /* one voice at full volume ~ -12 dB */
                acc[k * 2 + 1] += smp * vr >> 9;
                pos += step;
            }
            voice[i].pos_fx = pos;
        }
    }

    /* CD audio */
    static void *cdfh; static uint32_t cd_lba = 0xffffffff; static uint8_t sec[2352]; static int sec_pos = 2352;
    static uint32_t cd_frac;
    if (cdaudio_playing()) {
        if (!cdfh) cdfh = cdrom_audio_open();
        uint32_t want = cd_play_lba();
        if (cd_lba == 0xffffffff || want > cd_lba + 75 || want + 75 < cd_lba) { cd_lba = want; sec_pos = 2352; }
        for (int k = 0; k < frames && cdfh; k++) {
            if (sec_pos >= 2352) { if (cdrom_read_audio_h(cdfh, cd_lba, sec)) { memset(sec, 0, sizeof sec); } cd_lba++; sec_pos = 0; }
            int16_t l, r; memcpy(&l, sec + sec_pos, 2); memcpy(&r, sec + sec_pos + 2, 2);
            acc[k * 2] += l * 3 / 4; acc[k * 2 + 1] += r * 3 / 4;
            sec_pos += 4;
        }
        (void)cd_frac;
    } else cd_lba = 0xffffffff;

    for (int k = 0; k < frames * 2; k++) {
        int32_t v = acc[k];
        /* soft knee above 24000 */
        if (v > 24000) v = 24000 + (v - 24000) / 4; else if (v < -24000) v = -24000 + (v + 24000) / 4;
        out[k] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

/* Game-thread service, called when IRQ0 is delivered (where the real driver
 * did its bookkeeping): drop finished/stopped voices from the driver's active
 * chain (head at drv+0x30, link at slot+0xEC). sosDIGIStartSample appends to
 * that chain after memcpy'ing a fresh slot, so a reused slot that was still
 * linked made the walk loop forever. */
void sound_service(void)
{
    if (!sound_ready) return;
    uint32_t prev = drv_lin + 0x30, node;
    int guard = 0;
    memcpy(&node, LIN(prev), 4);
    while (node && guard++ < NSLOT + 1) {
        if (node < slots_lin || node >= slots_lin + NSLOT * SLOT_SIZE) { uint32_t z = 0; memcpy(LIN(prev), &z, 4); break; }
        volatile uint8_t *s = LIN(node);
        uint32_t next; memcpy(&next, (void *)(s + 0xec), 4);
        if (!(s[0x21] & 0x80)) { memcpy(LIN(prev), &next, 4); uint32_t z = 0; memcpy((void *)(s + 0xec), &z, 4); }
        else prev = node + 0xec;
        node = next;
    }
    if (guard > NSLOT) { uint32_t z = 0; memcpy(LIN(prev), &z, 4); }   /* cut a cycle */
}
