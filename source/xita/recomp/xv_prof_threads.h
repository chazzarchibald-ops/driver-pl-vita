/* xv_prof_threads.h - the sampling profiler per host thread (r281; the profiling build only: XV_PROF_THREADS=1, which
 * vita/CMakeLists.txt sets with DPL_PROF_THREADS).
 *
 * Every host thread that runs guest code marks its own slot: 0 core 0 (and any thread not registered), 1 the region
 * thread (the draw passes, dpl_offload.c), 2 the tick thread (dpl_tick.c), 3 / 4 dpl_par's workers (r284, their typed
 * parts), each known by its TLS base, TPIDRURO.
 * xv_funchist.c's sampler keeps the slots' tp current (xd3d_rg_tp, xk_aux_tp) and dumps a histogram per slot.
 * xv_cur_fn becomes the calling thread's slot, so every existing mark - the generated XV_FN / XV_FN_BACK /
 * XV_HLE_CALL, the decomp handlers' DPL_OWN_CALL / DPL_CALL_LIFTED, xv_call's dispatch, the kernel's saves around
 * a switch - lands in its own thread's histogram. A declaration of xv_cur_fn goes under #ifndef xv_cur_fn.
 * Other builds: nothing here; xv_cur_fn is the one global as before. */
#pragma once
#include <stdint.h>
#if defined(XV_PROF_THREADS) && XV_PROF_THREADS && defined(__vita__)
typedef struct { volatile uint32_t fn[6]; volatile uint32_t tp[6]; } xv_prof_slots_t;   /* r284: + 3 / 4, dpl_par's workers */
extern xv_prof_slots_t xv_prof_slots;
static inline __attribute__((always_inline)) unsigned xv_prof_i(void)
{
    uint32_t v;
    __asm__ ("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));   /* constant per thread: the compiler may keep it */
    return v == xv_prof_slots.tp[1] ? 1u : v == xv_prof_slots.tp[2] ? 2u : v == xv_prof_slots.tp[3] ? 3u : v == xv_prof_slots.tp[4] ? 4u : 0u;
}
#define xv_cur_fn (xv_prof_slots.fn[xv_prof_i()])
#endif
