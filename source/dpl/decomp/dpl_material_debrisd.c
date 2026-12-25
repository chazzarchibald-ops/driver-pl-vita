/* dpl_material_debrisd.c (material, 2026-10-30) - DEBRIS DENSITY: fewer debris pieces from crashes
 * (results/debris_density.txt; the user's "less debris / fewer loose world items" request). NOT EXACT unless
 * dpl_debris_density is 0 (the default: the game's own spawn; the prologue returns at once).
 *
 * The effects object's debris pieces are a pool of 50 (an array at +0x1D4). The update 0x120530 moves each live piece
 * and casts one ground ray for it (0x18BD50) until it lands. The vehicle damage / collision code spawns them through
 * 0x120850 (row DplDebrisSpawn120850, dpl_material_debris_hle.c): thiscall, nine stack arguments (ret 0x24), returns
 * 0. The 8th argument ([ebp+24h], [esp+0x20] at entry) is the number of pieces; the loop takes a free slot of the 50
 * per piece, with random velocities (rand 0x26CEC5), counting the argument down to 0.
 * Here the row's prologue scales that count before the body reads it: floor(n x keep / 4), at least 1 at 75 % and
 * 50 % when the game asked for one or more (a small hit still shows a piece), 0 allowed at 25 %. The slot ends at 0
 * either way (the loop's count-down, or 0 written here), so the stack the call leaves is the game's.
 * Side effect (NOT EXACT beyond the debris): rand is the CRT's, one seed for the game thread. The spawn calls it ~6
 * times a piece, so fewer pieces shift the random sequence other code draws next (0x14DBD0 in the pedestrian code,
 * 0x67C30, 0xA7780, 0x135730, 0x1374B0 / 0x1376C0 / 0x1378E0): their random picks differ from the game's after a crash.
 *   dpl_debris_density   0 all (100 %, default), 1 75 %, 2 50 %, 3 25 %   (menu DEBRIS DENSITY (NOT EXACT))
 *   dpl_debris_timing    1: count the spawn calls and the pieces asked / allowed for the 5 s line (menu DEBRIS TIMING) */
#include <stdint.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_guest.h"   /* (no DPL_GUEST_LOCALS: the stack argument as guest memory) */

int dpl_debris_density = 0;
uint32_t dpl_debris_timing = 0;
uint32_t dpl_debris_calls, dpl_debris_asked, dpl_debris_allowed;   /* (counted while dpl_debris_timing is set) */

static uint32_t db_r32(uint32_t a) { return *(const xu32_u *)X_G(a); }
static void db_w32(uint32_t a, uint32_t v) { *(xu32_u *)X_GW(a) = v; }

/* the row's prologue (ssa.py --prologue): the count for this call, from the switch */
void dpl_debris_prologue(xctx *restrict c)
{
    const int d = dpl_debris_density < 0 ? 0 : dpl_debris_density > 3 ? 3 : dpl_debris_density;
    if (!d && !dpl_debris_timing) return;
    const uint32_t a = c->r[4] + 0x20u;          /* the 8th stack argument: the number of pieces */
    const int32_t n = (int32_t)db_r32(a);
    int32_t m = n;
    if (d && n > 0) {
        m = (int32_t)(((int64_t)n * (4 - d)) / 4);
        if (m < 1 && d < 3) m = 1;
        db_w32(a, (uint32_t)m);
    }
    if (dpl_debris_timing) {
        ++dpl_debris_calls;
        if (n > 0) { dpl_debris_asked += (uint32_t)n; dpl_debris_allowed += (uint32_t)m; }
    }
}
