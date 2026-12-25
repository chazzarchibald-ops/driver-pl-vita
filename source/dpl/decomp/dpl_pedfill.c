/* dpl_pedfill.c (P2, 2026-10-30) - SKIP PED REFILL AT 0 % (NOT EXACT only when the pedestrian maximum is 0;
 * results/pedfill.txt): the fix for the 0 % density trap (r357, the user: TRAFFIC + PEDESTRIAN DENSITY OFF ran at
 * ~12 fps in a shop, 25 % at ~22-25; the pedestrian manager 0x8FE00 2.3 ms a call against 0.3).
 *
 * The pedestrian manager P = [0x3399A0] keeps a refill request [P+0x413] (set by the game's density setter 0x884F0).
 * While it is set, 0x8FE00 skips its normal spawn and, every other working tick ([P+0x3C6]), calls the refill 0x4B820
 * (thiscall on the traffic system V = [0x3399AC], ret; this row): over a ladder of radii it collects road segments
 * (0x49B70, a grid walk) and runs the spawn burst 0x8F140 (up to 32 tries of 0x8EBE0), returning al = 1 when a
 * pedestrian spawned; 0x8FE00 then sets [P+0x413] = (al == 0). With the density's maximum [P+0x3C4] = 0 (the menu's
 * PEDESTRIAN DENSITY OFF: dpl_physics_density.c writes (uint8)(0 x 32)) no try can spawn - 0x8EBE0 needs the count
 * below the maximum - so the refill returns 0 for ever and runs again every other working tick: ~43M host cycles a
 * time on vita_2, ~11x the 25 % cost (results/pedfill.txt).
 *
 * `int dpl_ped_fill_skip = 1;` menu SKIP PED REFILL AT 0 % (default ON - it acts only at maximum 0):
 *   - maximum [P+0x3C4] != 0, P null, or the switch off: the lift's verbatim copy (src/dpl_pedfill_copy_hle.c) - exact;
 *   - maximum 0: the refill's outcome without its work - al = 0 (nothing spawned, as the original returns: the request
 *     stays set, so a later density above 0 refills at once, as the game would) and the few words the skipped code
 *     leaves set: V+0x23424 = 1, [V+0x58]+0x1844 = 0 (0x4B820's own), [P+0x3C1] = 1, [P+0x3C3] = 0, [P+0x3BC] = 0
 *     (0x8F140's / 0x8EBE0's at maximum 0). Not done: 0x49B70's segment lists for the ladder's radii (the traffic tick
 *     refreshes its own each second, 0x49A50) and 0x8EBE0's per-try side calls (0x4AE40 / 0x4AEB0, its scratch
 *     [P+0x3C9]). eax's upper bytes: 0 (the lift leaves 0x8F140's; 0x8FE00 reads al only).
 * Counters for the 5 s line (dpl_menu.c "[peds] refills"): runs, runs that spawned, skips, and the pedestrians out
 * [P+0xD0] at the line. */
#include <stdint.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_guest.h"   /* (no DPL_GUEST_LOCALS: P and V as guest memory) */

int dpl_ped_fill_skip = 1;       /* 1: a refill at pedestrian maximum 0 is skipped (its outcome kept); 0: as the game */
uint32_t dpl_ped_fill_runs, dpl_ped_fill_spawned, dpl_ped_fill_skips;

void xv_hle_DplT0004B820Timed(xctx *restrict c);   /* the verbatim copy */

#define PF_PEDS 0x003399A0u      /* the pedestrian manager P */

static uint32_t pf_r32(uint32_t a) { return *(const xu32_u *)X_G(a); }
static void pf_w32(uint32_t a, uint32_t v) { *(xu32_u *)X_GW(a) = v; }
static void pf_w8(uint32_t a, uint8_t v) { *(uint8_t *)X_GW(a) = v; }
static uint8_t pf_r8(uint32_t a) { return *(const uint8_t *)X_G(a); }

#if defined(XH_HARNESS)
int dpl_ped_fill_mut;            /* (harness only: tests/t_lod_pedfill.c's mutant - the skip at any maximum) */
#define PF_MUT dpl_ped_fill_mut
#else
#define PF_MUT 0
#endif

void xv_hle_DplPedFill4B820(xctx *restrict c)
{
    const uint32_t p = pf_r32(PF_PEDS), v = c->r[1];
    if (!dpl_ped_fill_skip || !p || (pf_r8(p + 0x3C4u) != 0u && !PF_MUT)) {
        ++dpl_ped_fill_runs;
        { const uint32_t s_ = xv_cur_fn; xv_hle_DplT0004B820Timed(c); xv_cur_fn = s_; }
        if (c->r[0] & 0xFFu) ++dpl_ped_fill_spawned;
        return;
    }
    ++dpl_ped_fill_skips;
    pf_w8(v + 0x23424u, 1);                          /* 0x4B835 */
    { const uint32_t q = pf_r32(v + 0x58u); if (q) pf_w8(q + 0x1844u, 0); }   /* 0x4B83D */
    pf_w8(p + 0x3C1u, 1);                            /* 0x8F183 */
    pf_w8(p + 0x3C3u, 0);                            /* 0x8EC22: the count is never below maximum 0 */
    pf_w32(p + 0x3BCu, 0);                           /* 0x8F163 */
    c->r[0] = 0;                                     /* al = 0: nothing spawned */
    c->r[4] += 4u;                                   /* ret */
}
