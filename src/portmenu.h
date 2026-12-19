#ifndef PORTMENU_H
#define PORTMENU_H
#include <stdint.h>
typedef struct {
    int fps, interp, subpix, growth /* index into 0,.25,.5,.75,1 */, halftex, filter /* 0 game, 1 smooth, 2 nearest */,
        scale, deadzone /* % */, curve /* 0 linear, 1 squared, 2 cubed */, gearswap, changed, viewdist /* index: x1 .. x3 */, fogfollow,
        reflwin, reflcar /* ray-traced reflections, %: car windows, car bodies (-1 = from env S2REFLWIN / S2REFLCAR) */;
} PortCfg;
extern PortCfg port_cfg;
extern volatile int portmenu_open;
enum { PM_TOGGLE = 1, PM_UP, PM_DOWN, PM_LEFT, PM_RIGHT, PM_OK, PM_BACK };
typedef struct { float x0, y0, x1, y1, u0, v0, u1, v1; uint32_t rgba; int textured; } PmQuad;
void portmenu_action(int a);
void portmenu_frame(void);
int portmenu_build(PmQuad *q, int max, int vw, int vh, float fps);
float port_growth(void);
float port_view_scale(void);
/* host side */
int host_fullscreen(int toggle);        /* toggle < 0: query */
void host_save_settings(void);
#endif
