/* dpl_vol2s_hle.c - coordinator 2026-12-24 (ADD96 BA433): SHADOW SHAPES IN ONE PASS, the game's half (dpl_vol2s.h says what and why).
 * The render's half, xd3d_r_vol2s(on): from this call on, on the thread that records the draws, a volume draw (depth test on, no depth write, no colour, stencil test ALWAYS, an op that counts,
 * cull 0x900) is recorded with no culling, its back faces' stencil ops = its own with INCR_WRAP and DECR_WRAP exchanged; (0) ends it. Returns 1 when it does that, 0 when it cannot (the walk then
 * stays as today, and so does the second).
 * One thread at a time runs 0x24AFCB (the draw core's region, or core 0 inline), so the state is a plain int. The switch is read once a frame, at the first walk: a change of the row between the
 * two walks cannot leave one of them out alone.
 * Counters: dpl_vol2s_n[0] frames whose second walk was left out, [1] frames the render refused. */
#include "dpl_vol2s.h"
#if defined(XH_HARNESS)
int dpl_vol2s = 0;
#else
int dpl_vol2s = 1;                     /* = the menu row's default */
#endif
uint32_t dpl_vol2s_n[2];
int xd3d_r_vol2s(int on);              /* dpl_render_vgl.c */
static int g_one;                      /* the mode 4 walk is being drawn with both faces */
int dpl_vol2s_open(void)
{
    g_one = 0;
    if (dpl_vol2s) { if (xd3d_r_vol2s(1)) g_one = 1; else ++dpl_vol2s_n[1]; }
    return 1;
}
int dpl_vol2s_close(void)
{
    if (!g_one) return 1;
    g_one = 0; (void)xd3d_r_vol2s(0); ++dpl_vol2s_n[0];
    return 0;
}
