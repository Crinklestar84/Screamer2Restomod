/* Software interrupt dispatch shared by all hosts. */
#include "runtime.h"
#include "glide.h"
Perf perf;

int rt_interrupt(CPU *c, int vec)
{
    switch (vec) {
    case 0x21: perf.veh_int21++; perf.int21_ah[AH(c)]++; return int21(c);
    case 0x31: perf.veh_int31++; return int31(c);
    case 0x10: return int10(c);
    case 0x16: return int16(c);
    case 0x33: return int33(c);
    case 0x2f: return int2f(c);
    case 0x1a: { uint32_t t = host_ticks_ms() * 182 / 10000; SET_CX(c, t >> 16); SET_DX(c, t); return 0; }
    case 0xf2: glide_loadlib(c); return 0;
    case 0xf3: glide_getproc(c); return 0;
    case 0xf4: glide_dispatch(c); return 0;
    case 0xf7: { extern void sim_step_query(CPU *); sim_step_query(c); return 0; }
    case 0xf8: { extern void sim_render_done(CPU *); sim_render_done(c); return 0; }
    case 0xf9: { extern void sim_leave(CPU *); sim_leave(c); return 0; }
    case 0xfa: { extern void sim_interp(CPU *); sim_interp(c); return 0; }
    case 0xfc: { extern void set_far_plane(CPU *); set_far_plane(c); return 0; }
    case 0xfd: { extern void pvs_count(CPU *); pvs_count(c); return 0; }
    case 0xfe: { extern void nr_obj_draw(CPU *); nr_obj_draw(c); return 0; }
    case 0xff: { extern void cam_view(CPU *); cam_view(c); return 0; }
    case 0xfb: { extern void pad_controls(CPU *); pad_controls(c); return 0; }
    case 0xf6: { extern void frame_timer(CPU *); frame_timer(c); return 0; }
    case 0xf5: { extern void sound_init_driver(CPU *); sound_init_driver(c); return 0; }
    }
    return -1;
}
