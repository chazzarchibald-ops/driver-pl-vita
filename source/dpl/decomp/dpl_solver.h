/* dpl_solver.h - PH-33: the solver's natives (dpl_solver_hle.c). A row's first line is SV_TRY(387E0): it returns from the row when the
 * native did the work; otherwise the typed body runs as before. SV_CALL(3EA30, f) is the same at a by-name call of a lift.
 * Core 0's own code only: in a worker's copy of these files (M7's, the physics lag's, the part-mode ones) both are the plain old code. */
#ifndef DPL_SOLVER_H
#define DPL_SOLVER_H
enum { SV_387E0, SV_3DCD0, SV_3DDE0, SV_3EA30, SV_3D880, SV_3CE30, SV_39BA0, SV_395F0, SV_N_ROOTS };
extern int dpl_solver_native;
extern uint32_t dpl_solver_n[SV_N_ROOTS], dpl_solver_back[SV_N_ROOTS], dpl_solver_singular;
int sv_387E0(xctx *c); int sv_3DCD0(xctx *c); int sv_3DDE0(xctx *c); int sv_3EA30(xctx *c); int sv_3D880(xctx *c); int sv_3CE30(xctx *c); int sv_39BA0(xctx *c); int sv_395F0(xctx *c);
#if defined(XH_HARNESS)
extern int (*dpl_solver_check)(xctx *c, int k);       /* (tests/t_solver.c: the native and the typed body on the same state) */
#define SV_RUN(k) (dpl_solver_check ? dpl_solver_check(c, SV_##k) : sv_##k(c))
#else
#define SV_RUN(k) sv_##k(c)
#endif
#if defined(DPL_WORKER) || defined(DPL_WORKER_COPY) || defined(DPL_PART_MARKS) || defined(XV_ICALL_OFF)
#define SV_TRY(k) ((void)0)
#define SV_CALL(k, f) f(c)
#else
#define SV_TRY(k) do { if (__builtin_expect(dpl_solver_native != 0, 0) && SV_RUN(k)) return; } while (0)
#define SV_CALL(k, f) do { if (!(__builtin_expect(dpl_solver_native != 0, 0) && SV_RUN(k))) f(c); } while (0)
#endif
#endif
