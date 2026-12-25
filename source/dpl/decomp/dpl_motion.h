/* dpl_motion.h - PH-33 piece 3: a moving body's step by hand (dpl_motion_hle.c). A row's first line is MO_TRY(24170): it returns from the row when the native did
 * the work; otherwise the typed body runs as before. Core 0's own code only: in a worker's copy of these files the macro is empty. */
#ifndef DPL_MOTION_H
#define DPL_MOTION_H
enum { MO_24170, MO_1E420, MO_1A590, MO_N_ROOTS };
extern int dpl_motion_native;
extern uint32_t dpl_motion_n[MO_N_ROOTS], dpl_motion_back[MO_N_ROOTS];
int mo_24170(xctx *c); int mo_1E420(xctx *c); int mo_1A590(xctx *c);
#if defined(XH_HARNESS)
extern int (*dpl_motion_check)(xctx *c, int k);       /* (tests/t_lod_motion.c) */
#define MO_RUN(k) (dpl_motion_check ? dpl_motion_check(c, MO_##k) : mo_##k(c))
#else
#define MO_RUN(k) mo_##k(c)
#endif
#if defined(DPL_WORKER) || defined(DPL_WORKER_COPY) || defined(DPL_PART_MARKS) || defined(XV_ICALL_OFF)
#define MO_TRY(k) ((void)0)
#else
#define MO_TRY(k) do { if (__builtin_expect(dpl_motion_native != 0, 0) && MO_RUN(k)) return; } while (0)
#endif
#endif
