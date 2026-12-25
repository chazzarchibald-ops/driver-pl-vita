/* dpl_par.h - the port's worker pool for parallel native sections (the decomp session's handlers).
 *
 * dpl_par_run(fn, ctx, parts) runs fn(ctx, part, parts) for part = 0 .. parts-1 and returns when all are done:
 * part 0 on the calling thread (the game's, core 0), parts 1.. on the worker threads - core 3 when CoreUnlocker
 * lets the port use it, else core 1 (beside the music decoder). With no worker (or DPL_PAR=0 / rtrig.txt par=0)
 * every part runs on the caller, in order, so a handler behaves the same either way.
 *
 * What fn may do: native C over guest memory through the X_ macros, its own locals, and per-part outputs.
 * What it must not do: run lifted code, call an HLE (XV_HLE_CALL), touch an xctx or the guest stack, allocate
 * through the game or log through the guest - those are the game thread's alone. Shared outputs are merged by
 * the caller after dpl_par_run returns.
 * Workers run with the guest threads' float controls (FPSCR: no flush-to-zero, no default NaN - x86 semantics).
 */
#pragma once
#include <stdint.h>

#if defined(DPL_LAYOUT_INLINE)
#define DPL_PAR_MAX 4                     /* r310 inline layout: caller + 3 workers (cores 3, 1 and the freed core 2) */
#else
#define DPL_PAR_MAX 3                     /* parts dpl_par_run can spread (caller + up to 2 workers) */
#endif

unsigned dpl_par_workers(void);           /* worker threads available besides the caller (0: all serial) */
void dpl_par_run(void (*fn)(void *ctx, unsigned part, unsigned parts), void *ctx, unsigned parts);

/* One asynchronous job beside the game thread, for work that must overlap the game thread's own (lifted, HLE)
 * code - e.g. precomputing for a serial loop. dpl_par_start hands fn(ctx) to an idle worker and returns 1, or
 * returns 0 (no worker, par=0 / DPL_PAR=0, or a job already in flight) and the caller goes without. dpl_par_wait
 * blocks until that job has returned (a no-op when none was started). At most one job at a time; while it runs,
 * dpl_par_run uses the other workers only (its parts then run on the caller). Game thread only. The job follows
 * the same rules as dpl_par_run's parts: native C, no lifted code, no HLE, no xctx, no guest writes; it may read
 * guest memory racily, as long as whatever uses its results validates them. */
int dpl_par_start(void (*fn)(void *ctx), void *ctx);
void dpl_par_wait(void);

/* Typed parts (r284, for the decomp's ordered parallel loops: recchain's 0x151DC0 -> 0x14AC60 pilot, then physics'
 * traffic agents). fn(wc, ctx, part, parts) for part = 0 .. parts-1, each on a PRIVATE guest context wc of its own:
 * its own guest stack (one contiguous commit, so its own stk_bias), TLS and fs/KPCR, the live page table (xpt = g_xpt;
 * the driver may point it at a table of its own, xv_ctx_table.h), preemption off, wc->par = part + 1. Part 0 runs on
 * the caller's thread (core 0), parts 1.. on the workers (cores 2 and 1, Halo layout); more parts than workers run on
 * the caller after part 0, in order. Every part's context starts as a copy of c's registers and machine state with
 * its own esp, x87 empty (TOP 0) with c's control word; the caller's own c is never touched. Returns when every
 * part is done (a full barrier); dpl_par_part(p) then gives each part's context and stack range for the driver's
 * merge (the dead stack in part order). On a part: typed C, lifted code (xv_call takes the off-owner path with its
 * own call cache) and the profile's rows through XV_HLE_CALL; any other HLE or kernel import logs
 * "[fail] [par] ... on a typed part" once per address and still runs. DPL_PAR_MAX parts at most. */
struct xctx;
typedef void (*dpl_par_typed_fn)(struct xctx *wc, void *ctx, unsigned part, unsigned parts);
typedef struct { const struct xctx *wc; uint32_t stack_limit, stack_base, esp0; } dpl_par_part_t;
unsigned dpl_par_typed_workers(void);    /* workers for typed parts (0: every part on the caller); makes the contexts */
void dpl_par_run_typed(dpl_par_typed_fn fn, const struct xctx *c, void *ctx, unsigned parts);
/* r309: an asynchronous typed job on worker wi (0: dpl_par, 1: dpl_par2, 2: dpl_par3 in the inline layout) on part
 * 1 + wi's context; 0 = that worker busy, nothing run. r311: one per worker, several in flight at once:
 * dpl_par_typed_wait_on(wi) joins worker wi's, dpl_par_typed_wait all of them; dpl_par_run_typed joins first those
 * whose context it needs (1 + wi < parts). The game thread only. */
int dpl_par_start_typed(unsigned wi, dpl_par_typed_fn fn, const struct xctx *c, void *ctx);
void dpl_par_typed_wait(void);
void dpl_par_typed_wait_on(unsigned wi);
int dpl_par_typed_busy(unsigned wi);      /* 1 while worker wi runs an async typed job */
/* F1 2b's helpers: a typed job started held - its worker sleeps until dpl_par_typed_release(wi), which any thread may
 * call (the game thread starts it; dpl_par_typed_wait_on releases it first if nobody did) */
int dpl_par_start_typed_held(unsigned wi, dpl_par_typed_fn fn, const struct xctx *c, void *ctx);
void dpl_par_typed_release(unsigned wi);
/* F1 SPLIT WALKS (P2 2026-10-29): a running async typed job's second hold, on its own worker - it sleeps (after JOB
 * WORKER SPIN's spin) until dpl_par_typed_rerelease(wi); counted (one rerelease for each rehold, either order). 0 on
 * the device. dpl_par_typed_yield: a job's spin step while it waits for others on its own core; 0 on the device. */
int dpl_par_typed_rehold(unsigned wi);
void dpl_par_typed_rerelease(unsigned wi);
int dpl_par_typed_yield(void);
const dpl_par_part_t *dpl_par_part(unsigned part);
extern volatile int dpl_par_busy[DPL_PAR_MAX - 1];   /* a worker in a part now (the profiler's per-thread slots) */
