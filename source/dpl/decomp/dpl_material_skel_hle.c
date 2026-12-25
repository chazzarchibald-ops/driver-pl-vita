/* dpl_material_skel_hle.c - SKELETON LOD: the game's own skeleton level-of-detail switch as a menu setting (material,
 * 2026-10-27; the user's idea after r331's ANIM LOD (D4) showed nothing; results/skel_lod.txt). NOT EXACT unless
 * dpl_skel_lod is 0 (the default: the game's own behaviour, the same call as before).
 *
 * The game's skeleton LOD: the bone pass 0x154D80 sends a character to its cheap path 0x154060 (no clip evaluation)
 * when its flags are 4, or - for the others whose state [ebx+40h] (idle 0 / walk 1 / run 2: the speed against the clip
 * speeds 1.87 / 7.5 of the table 0x33228C, NOT a distance) is 0..2 and flag 0x10 is clear - when the byte [0x33265C] is
 * set; otherwise a full update at most every 0.5 s. [0x33265C] is set once a tick by the virtual method 0xF4090 (vtable
 * entry 0x2F0C84): the speed of the object at [this+2BCh] (the player's), smoothed in [this+308h] (x += (s - x) * 0.2,
 * samples of 69 or more ignored), above 22.0 -> 1, else 0. Nothing but the bone pass (0x154E3B) reads the byte.
 *
 * Row DplSkelGov (0xF4090, stack_args 0): the method's verbatim copy (dpl_skelsplit_hle.c, timed_copy.py --keep-rows
 * F4090, xv_hle_DplT000F4090Timed) as before, then, with dpl_skel_lod set, the byte again from the same smoothed speed
 * against a lower threshold, or 1 always:
 *   0 GAME (22, the game's), 1 HALF (11), 2 QUARTER (5.5), 3 ALWAYS (every eligible character on the cheap path).
 * The byte is the method's only effect this changes (the rest of the method is its copy, untouched).
 * v2 (2026-10-28): v1 called f_000F4090, the row's own lift, which the port does not generate for an override (r333:
 * the player's per-tick method became an empty stub). Both files go into the port's build. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_skel_lod = 0;   /* menu SKELETON LOD: 0 GAME (default), 1 HALF, 2 QUARTER, 3 ALWAYS */

void xv_hle_DplT000F4090Timed(xctx *restrict c);   /* the governor's verbatim copy (dpl_skelsplit_hle.c) */

void xv_hle_DplSkelGov(xctx *restrict c)
{
    const uint32_t self = c->r[1];
    xv_hle_DplT000F4090Timed(c);
    if (!dpl_skel_lod) return;
    DPL_LOCAL_BASES(c);
    static const float k_thr[3] = { 22.0f, 11.0f, 5.5f };
    uint8_t on = 1;
    if (dpl_skel_lod < 3) {
        const uint32_t u = X_M32(self + 0x308u);
        float s;
        memcpy(&s, &u, 4);
        on = s > k_thr[dpl_skel_lod];                            /* comiss / ja: a NaN gives 0, as the game's */
    }
    X_W8(0x0033265Cu) = on;
}
