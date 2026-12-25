/* dpl_ground_pm.h (material 12-17, PH-32 S1, MA-35): the ground query 0x18BDE0's native in PART MODE, for a world-step part on a helper
 * thread (Physics' driver in 0x12CB0). dpl_material_ground_hle.c's header says what differs from the serial query; all of it is exact.
 * THE DRIVER'S SIDE:
 *   at the fork, per part:  res = a private 0x24-byte block (guest, in one page; it may lie in the part's zone: it is never marked),
 *                           take_back = its handler (the body goes back to the join; it need not return), dpl_gq_part_clear(pp),
 * (the game's instructions are left out here)
 *   a query in the part:    dpl_ground_pm(c, pp) instead of dpl_ground_fast (dpl_pm_world_query routes it)
 *   at the join, in body order, for each part: its marked stack bytes (the zone; [out] holds pp->res: map it to 0x337714),
 *                           dpl_gq_part_lay (the records' walker words), then the part's taken-back bodies serially;
 *                           after the last part that ran a query natively: dpl_gq_part_lay_res (its block at 0x337714) [the last query
 *                           in body order: if a later body runs serially at the join, its own query writes 0x337714 and wins anyway]
 *   counts: pp->n[0] native, pp->n[1] taken back; pp->why[] by reason (0..3 as dpl_ground_why, 4 window / [out] outside the zone,
 *                           5 a list slot's record changed within the part) */
#pragma once
#include <stdint.h>
#include "xv_x86rt.h"
typedef struct dpl_gq_part {
    uint32_t res;                                   /* the part's result block (guest address) */
    void (*take_back)(xctx *c, uint32_t addr);      /* the driver's */
    uint32_t ci[9];                                 /* list slot -> its grid record + 4 */
    uint32_t w[9][8];                               /* the walker words' last values, +4k (k 1..7) */
    uint8_t m[9];                                   /* which k */
    uint32_t n[2], why[6];
    uint32_t npre;   /* the X_PREEMPT checks the serial query would have made (never cleared here: the driver takes deltas) */
} dpl_gq_part;
void dpl_ground_pm(xctx *restrict c, dpl_gq_part *pp);
void dpl_gq_part_clear(dpl_gq_part *pp);
void dpl_gq_part_lay(xctx *restrict c, const dpl_gq_part *pp);
void dpl_gq_part_lay_res(xctx *restrict c, const dpl_gq_part *pp);
#if defined(XH_HARNESS)
extern __thread uint32_t dpl_ground_why[6];
#else
extern uint32_t dpl_ground_why[6];
#endif
