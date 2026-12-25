/* xv_mark_slot.h - R449 (port, 11-17): the port's off-core profile marks, one 32-byte line (an A9 L1D line) each, so
 * no core but core 0 writes the shared xv_cur_fn any more (the rows' marks are compiled out: xv_mark.h). Defined in
 * xv_funchist.c. No macro here: a file that includes this still sees the real xv_cur_fn (dpl_crash.c reads both).
 *   [0] unused - core 0's mark is xv_cur_fn itself (the lifted XV_HLE_CALL, xk_yield's save / restore)
 *   [1] the region thread's AUX_CALL (dpl_offload.c; only with REGION MARKS, dpl_aux_mark = 1)
 *   [2] the tick thread's AUX_CALL (dpl_offload.c)
 *   [3..6] dpl_par_hle on typed parts 1..4 (dpl_par.c; c->par), [7] parts 5 and up (none today: DPL_PAR_MAX <= 4)
 * Profile state only (crash.txt prints [1..7]; nothing else reads them). The profiling build (XV_PROF_THREADS) keeps its
 * own per-thread slots (xv_prof_threads.h) and leaves these at 0. */
#pragma once
#include <stdint.h>
typedef struct { volatile uint32_t fn; uint32_t pad_[7]; } __attribute__((aligned(32))) xv_mark_line_t;
#define XV_MARK_SLOTS 8u
#define XV_MARK_REGION 1u
#define XV_MARK_TICK 2u
extern xv_mark_line_t xv_mark_slot[XV_MARK_SLOTS];
static inline unsigned xv_mark_par_slot(uint32_t par) { return par - 1u < 4u ? 2u + par : 7u; }   /* parts 1..4 -> 3..6 */
