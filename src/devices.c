/* Keyboard, Sound Blaster and CD-ROM device emulation (first pass). */
#include "runtime.h"
#include <string.h>

/* ---------------------------------------------------------------- keyboard */
static uint8_t sc_queue[64]; static int sc_head, sc_tail; static uint8_t last_sc;
void kbd_push_scancode(uint8_t sc) { int n = (sc_tail + 1) & 63; if (n != sc_head) { sc_queue[sc_tail] = sc; sc_tail = n; } }
int kbd_port60(void) { if (sc_head != sc_tail) { last_sc = sc_queue[sc_head]; sc_head = (sc_head + 1) & 63; } return last_sc; }
int kbd_pending(void) { return sc_head != sc_tail; }
int kbd_peek_bios(void) { return 0; }
int kbd_pop_bios(void) { return 0; }

/* ------------------------------------------------------------ Sound Blaster */
/* Placeholder: report no card until the HMI layer is replaced. */
uint32_t sb_in(uint16_t port) { (void)port; return 0xff; }
void sb_out(uint16_t port, uint32_t val) { (void)port; (void)val; }

/* ----------------------------------------------------------- debug dump */
#include <stdio.h>
void dump_screen(const char *path)
{
    if (!video.fb_lin || !video.width) return;
    FILE *f = fopen(path, "wb"); if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", video.width, video.height);
    for (int y = 0; y < video.height; y++) for (int x = 0; x < video.width; x++) {
        uint8_t rgb[3];
        if (video.bpp == 8) { uint8_t i = LIN(video.fb_lin)[y * video.pitch + x]; for (int k = 0; k < 3; k++) rgb[k] = video.pal[i][k] * 255 / 63; }
        else { uint16_t v; memcpy(&v, LIN(video.fb_lin) + y * video.pitch + x * 2, 2);
            if (video.bpp == 16) { rgb[0] = (v >> 11) << 3; rgb[1] = ((v >> 5) & 63) << 2; rgb[2] = (v & 31) << 3; }
            else { rgb[0] = ((v >> 10) & 31) << 3; rgb[1] = ((v >> 5) & 31) << 3; rgb[2] = (v & 31) << 3; } }
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}
