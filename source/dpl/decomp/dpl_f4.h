/* dpl_f4.h - M4's F4 (experiments/m4_pipeline/f4, 2026-10-24; STAGED, not in decomp/src): parts of the render frame as
 * exact jobs beside core 0 (core_fit_table F4).
 *
 * F4a, the sky beside the occlusion manager. Slot 3's traversal 0x1C9C80 calls the occlusion manager
 * ([0x339924]->vtbl+0x14 = 0x1E3B60, at 0x1C9CDE; ~1.2 ms a frame on the device, r303) and then, unconditionally,
 * 0x1C9D50, whose 0xB7A10 ends with the sky [0x339AE4]->0x1A3BB0(view) (~0.6 ms) and the effects renderer
 * [0x339AE8]->0x120480(view). The sky reads nothing the occlusion manager, 0x1C9D50's head (0x11B700) and 0xB7A10's head
 * write, and writes nothing they read or write, the record system's serial words included (M6's screen; M4's reorder
 * tests both ways and the sky on a stack of its own: memory and every HLE call as serial). With dpl_f4_sky = 1 the sky
 * starts as an asynchronous typed job (dpl_par_start_typed, worker dpl_f4_sky_worker) right before the occlusion call
 * (dpl_vc_f4_occ: 0x1C9C80's copy src/dpl_slot3split_hle.c, timed_copy.py --vcall 1C9CDE=dpl_vc_f4_occ) with the view
 * (the game's instructions are left out here)
 * (src/dpl_skysplit_hle.c, timed_copy.py --entry-gate 1A3BB0=DPL_F4_SKYRUN:4) waits for the job and skips the body (esp
 * past the return address and the view). (Post point 214 does not serve: it sits inside 0x1C9CC3's conditional.)
 * On the job's own context (par != 0) the gate runs the body. Its records land where serial puts them: nothing else
 * allocates between the fork and the sky's call. What differs from serial: the sky's dead stack (on the job's stack,
 * not below 0xB7A10's frame; M6's poison runs A8 / B8: nothing reads it, and the sky reads no stale stack). */
#pragma once
#include <stdint.h>
#include "xv_x86rt.h"

extern int dpl_f4_sky;                 /* 0 (the default): off - the sky runs at its place */
extern unsigned dpl_f4_sky_worker;     /* the typed worker the job uses (dpl_par_start_typed's wi; default 0) */
extern uint32_t dpl_f4_sky_jobs;       /* statistics: jobs started and joined */
extern uint32_t dpl_f4_sky_points;     /* statistics: occlusion calls through dpl_vc_f4_occ (a fork considered) */
extern uint32_t dpl_f4_sky_busy;       /* forks the worker refused (busy): the sky ran at its place */
extern uint32_t dpl_f4_sky_fails;      /* [fail]: the call did not match the job (it was joined and ran again), or a job
                                        * was never called (joined at post point 222) */
extern uint64_t dpl_f4_sky_wait_us;    /* core 0's wait at the joins (us on the Vita) */
/* v2 (2026-10-27, after r331's join waits): the job's window, summed over the joined jobs (us on the Vita) */
extern uint64_t dpl_f4_sky_start_us;   /* the fork -> the job's start on the worker */
extern uint64_t dpl_f4_sky_run_us;     /* the job's body (the sky row on the worker) */
extern uint64_t dpl_f4_sky_occ_us;     /* the occlusion manager's call on core 0 after the fork */
extern void (*dpl_f4_log)(const char *line);   /* the port's logger, NULL by default: each [fail] line once a run */
void dpl_vc_f4_occ(xctx *c, uint32_t target);   /* the occlusion manager's vcall at 0x1C9CDE: the fork, then the call */
int  dpl_f4_sky_gate(xctx *c);         /* the sky row's entry gate: 1 = run the body here, 0 = the job ran it (skip) */
void dpl_f4_sky_drain(xctx *c);        /* post point 222 (after 0xB7A10): a job still pending is joined, [fail] */
#define DPL_F4_SKYRUN(c) dpl_f4_sky_gate(c)
