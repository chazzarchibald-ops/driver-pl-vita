/* SETUP FAST (material 2026-12-14, MA-21, RULINGS_1211_ADD74 AE2): the switch and the counters. `int dpl_setup_fast = 1;` (menu SETUP FAST):
 * 0 the two functions as before; 1 a draw's second set-up step 0x257BF7 and its state submit 0x252D80 leave out what today's state shows to be without effect;
 * (the game's instructions are left out here)
 * Code: params2_fast in src/dpl_drawcall_hle.c, submit_empty in src/dpl_rstate_hle.c. Exact: registers, SSE, memory, the dead stack.
 * WHY IT NEEDS NO MEMORY OF THE DRAW BEFORE: each part is left out only when the words it would write already hold what it would write.
 *   the texture set 0x269CB0   the game's own test: [3F0EF4] = the material slot, and the record behind [3F0EF8] has the same +0 and +8
 *   the polygon offset 0x268A04  the wanted values of states 51h, 4Eh, 4Dh in the state cache are the three it would set
 *   the detail texture 0x269057  record component 2 is absent, or has no texture set (+40h), or the shader has no stage for it: it returns at once
 *                                or (MA-24) with a texture set: its stage's states and its texture are already those it would set ([8] counts them)
 *   the submit 0x252D80          all ten lists are empty: it sets its flag byte and returns
 * dpl_setup_n: [0] 0x257BF7 with nothing left to do, [1] the texture set ran, [2] the offset ran, [3] the detail texture ran, [4] another kind of shader object (as before),
 *   [5] the submit had nothing to do, [6] it ran, [7] VERIFY: differences, [8] the detail texture had nothing to set. Plain words, the draw thread's. */
#include <stdint.h>
#if defined(XH_HARNESS)
#include "xv_x86rt.h"
#endif
#if defined(XH_HARNESS)
int dpl_setup_fast = 0;
#else
int dpl_setup_fast = 1;   /* the Vita: = the menu row's default 1 (12-15); the PC tests keep theirs and set it themselves */
#endif
uint32_t dpl_setup_n[9];
#if defined(XH_HARNESS)
int dpl_series_door;                   /* (the port's: gxm/series.inc) */
int (*xh_draw_member)(xctx *c, uint32_t prim, uint32_t data, uint32_t count);   /* the harness's stand-in for xd3d_draw_member */
#endif
