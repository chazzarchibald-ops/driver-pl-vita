/* dpl_freecam.h - the port's free camera, as a read hook in the view camera setter's timed copy (src/dpl_camsplit_hle.c,
 * tools/timed_copy.py --hook; the row 0x250230). Definitions in src/dpl_freecam_hle.c.
 *
 * The render views are slot objects (vtable 0x2F8E10; the frame object's slots +0x28.., the renderer's view k =
 * [0x39FC34 + 0x44 + 4k] = the slot object + 0x80). A slot object's camera sits at +0x1E0: three rotation rows (vec4,
 * w 0) at +0x1E0 / +0x1F0 / +0x200 and the position (x, y, z, 1) at +0x210; field of view +0x478, aspect +0x47C
 * (vtable +0x88 / +0x90; the camera's getter +0xA4 = 0x250250 returns obj+0x1E0). The camera director writes it once a
 * frame through the setter, vtable +0xA8 = 0x250230 (thiscall ecx = the slot object, one argument: a 4x4 matrix in the
 * (the game's instructions are left out here)
 * view (slot 3) that happens inside slot 3's traversal: 0x1C9C80 -> 0x1C6C10 -> ... 0x1126C0 -> 0x250230.
 *
 * dpl_freecam != 0: the setter's argument, for the slot object of view dpl_freecam_view, becomes a guest copy of
 * dpl_freecam_m (the port fills it each frame from the pad: rows 0-2 the rotation, row 3 the position, 16 floats in
 * the camera's layout above); the director's own camera for that view is ignored. Everything that reads the view
 * afterwards (the view matrices, culling, LOD distance, the draws) sees the free camera; the world streaming follows
 * its own follower (the car), so a far-away free camera shows unloaded cells. dpl_freecam = 0: the lift exactly. */
#pragma once
#include <stdint.h>
#include "xv_x86rt.h"

extern int dpl_freecam;            /* 0 (default): off */
extern int dpl_freecam_view;       /* the view whose camera is replaced (default 3, the main view) */
extern float dpl_freecam_m[16];    /* the camera: rotation rows 0-2 (w 0), position row 3 (w 1) */
uint32_t dpl_freecam_arg(xctx *c, uint32_t live);   /* the setter's argument: the free camera's guest copy or live */

 
#define DPL_RT_FREECAM(c, live) (dpl_freecam ? dpl_freecam_arg((c), (live)) : (live))
