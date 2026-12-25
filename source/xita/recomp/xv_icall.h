/* xv_icall.h - a cache at every call site of xv_call in the generated code (r298; included by the generated files'
 * header, so the function bodies stay exactly as generated - decomp's lifted.py copies them verbatim).
 *
 * The VM profiler (r292) had xv_call at 6.8% of core 0's samples: the game's ~12,450 indirect call sites (vtables,
 * callbacks) all go through it, and each call pays its checks (the off-owner contexts, the call sampler, the trace
 * marker, kernel imports) and a 32 KB direct-mapped cache. Here each site keeps a pointer to the function table entry
 * (xv_fn_table: immutable) it called last; a call to the same target calls that entry's function directly - what
 * xv_call does for a function-table target on every context. A pointer is one store, so a site shared by threads
 * (the game, the region, dpl_par's parts) never sees half an update. A miss goes through xv_call_ic (xv_x86rt.c),
 * which notes the target and calls xv_call as before; a site that misses 8 times (a call with many targets) stops
 * caching and always calls xv_call. Off in the profiling builds (their trace markers are xv_call's to restore), and at
 * run time with xv_icall_on = 0 (the menu's CALL CACHE). */
#ifndef XV_ICALL_H
#define XV_ICALL_H
#if !defined(XV_PROF_THREADS) && !defined(XV_EXPERIMENTAL_OBJECT_JOBS) && !defined(XV_ICALL_OFF)
extern int xv_icall_on;
void xv_call_ic(xctx *c, uint32_t target, const xv_fn_entry_t **site, uint8_t *misses);
#define xv_call(cc, tt) do { \
        static const xv_fn_entry_t *xv_ics_; \
        static uint8_t xv_icm_; \
        const uint32_t xv_ict_ = (uint32_t)(tt); \
        const xv_fn_entry_t *const xv_ice_ = __atomic_load_n(&xv_ics_, __ATOMIC_RELAXED); \
        if (__builtin_expect(xv_ice_ != 0 && xv_ice_->eip == xv_ict_ && xv_icall_on, 1)) xv_ice_->fn(cc); \
        else xv_call_ic((cc), xv_ict_, &xv_ics_, &xv_icm_); \
    } while (0)
#endif
#endif
