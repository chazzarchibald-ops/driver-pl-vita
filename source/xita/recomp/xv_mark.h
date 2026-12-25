/* xv_mark.h - R449 ROW MARKS OUT (port, 11-17; research/xv_cur_fn_1117 V_plan.txt section 4): in a release Vita build the
 * decomp rows' profile marks (DPL_OWN_CALL, DPL_MARK_ROW / _LIFTED / _VLIFTED, DPL_CALL_LIFTED, DPL_PM_CALL, the timed
 * copies' ST / STV, XV_HLE_CALL's core-0 branch in a row, the ad hoc saves) compile to nothing. Every one of them is a
 * save, a set and a restore of xv_cur_fn, the sampling profiler's mark - one volatile host .bss word that no guest
 * instruction maps to and that no release behaviour reads (every reader is a log or profile line) - and on the Vita it is
 * one cache line that core 0, the region (core 2) and the typed parts (cores 1 / 3) all wrote around every row call.
 *
 * Reached through kernel/xk_object_jobs.h's last line, which xv_recomp_protos.h includes (:13028) AFTER its unguarded
 * `extern volatile uint32_t xv_cur_fn;` (:13025) and BEFORE XV_HLE_CALL / XV_FN and any row code. So in a TU that has
 * the define, every later use of the name is a fresh automatic object: the save reads 0, the set and the restore are
 * dead stores, and all three fold away (the call between them stays exactly as it was). The declaration itself, and
 * every TU without the define, is untouched.
 *
 * OPT-IN: active only with XV_MARK_ROWS_OFF=1, which vita/CMakeLists.txt appends to the row sources only (every .c of
 * dpl/decomp, DPL_M7AI_SRCS, DPL_T2G_SRCS, DPL_T2PJ_SRCS). The lifted code (dpl_guest), xv_fn_table.c,
 * xv_stubs_default.c, the runtime (xv_x86rt.c), the kernel xk_*.c files and the port's own files never see it, so none
 * of their "#ifdef xv_cur_fn = the profiling build" tests can flip, and the lifted XV_HLE_CALL marks stay (core 0's).
 * Stands down: in the profiling build (XV_PROF_THREADS: xv_prof_threads.h made xv_cur_fn the thread's slot already), and
 * with XV_MARK_KEEP=1 (CMake -DDPL_MARK_KEEP=ON: a release XV_PROF=1 sampler build that wants the rows' nested marks).
 * Not for host builds (__vita__ only). The port's own off-core marks have their own lines: xv_mark_slot.h. */
#pragma once
#include <stdint.h>
#if defined(__vita__) && defined(XV_MARK_ROWS_OFF) && XV_MARK_ROWS_OFF && !defined(xv_cur_fn) \
    && !(defined(XV_PROF_THREADS) && XV_PROF_THREADS) && !(defined(XV_MARK_KEEP) && XV_MARK_KEEP)
#define xv_cur_fn (*(uint32_t[1]){0})   /* a fresh automatic object per use: dead, folded away */
#endif
