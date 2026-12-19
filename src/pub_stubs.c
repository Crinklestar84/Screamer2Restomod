/* pub_stubs.c: the public build (installer, docs/INSTALLER_PLAN.md step I1) links this file instead of phys_c.c (hand
 * ports, derived from the game: not distributed) and rc_lift_gen.c (lifted functions, made from the game exe). The
 * game then runs on the generated code (rc_gen.c, made by tools/s2rc.c on the user's machine) and the host runtime.
 * Every symbol below is what the runtime files take from those two files, set to its "not there" value. */
#include "rc_lift.h"

const RcLift rc_lifts[1] = { { 0, 0 } };   /* no lifted functions */
const int rc_nlifts = 0;
const RcLift rc_hand[1] = { { 0, 0 } };    /* no hand functions */
const int rc_nhand = 0;

/* rc_runtime.c saves / restores the hands' context pointer around the SOS IRQ longjmp: no hands, nothing to keep */
void *hand_ctx_get(void) { return 0; }
void hand_ctx_set(void *p) { (void)p; }

/* patches.c pad_in_race: -1 = the race loop is not in C, the controller finds the race its other way */
int s2_race_loop = -1;

/* aiexp.c experiment counters (tyre dead zone of the hand physics): unused without the hands */
int tyre_dz_hits, tyre_dz_player;
float tyre_dz_scale = 1.0f;
