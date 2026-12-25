/* dpl_pj.h - the PHYSICS JOB's access runtime (worker_gen, 2026-10-24; the coordinator's item 3,
 * decomp/results/worker_copies_spec_recchain.txt section 1, results/physics_job_design.txt section 3 form (a*)).
 *
 * The job's code - 0x22B850 and the world step 0x1DF8C0 with their closure (recchain's logs/pj_closure.txt) - runs as
 * JOB-MODE COPIES (worker_gen/tools/mk_m7_ai.py --mode pj, never edited) on a worker, one tick behind, NOT EXACT. Its
 * accesses are M7's AI mode (src/dpl_pj_mode.h is v3's dpl_m7_ai_mode.h with these names):
 *   - the stack: the job's own stack run, one contiguous run of pool pages as long as the game thread's stack, at the
 *     same guest offsets; the job's stk_bias points there, so its stack accesses take the release form. The window
 *     below the fork's esp (DPL_PJ_STACK_WINDOW bytes, whole pages, with the call's frame) is copied at the fork; a
 *     canary page below it and the table abort a job that goes past it. The stack run is never copied or learned: a
 *     stack word reached by pointer (through the table) and by the stack fast path is one word;
 *   - every other access through the job's own table dpl_pj_tab, empty at the fork but for the LEARNED set the driver
 *     passes (copied there: the pages core 0 will write while the job reads them), the image included;
 *   - a page not in the learned set: read live at its first touch (form (a*)) - and listed, reads included, so the
 *     driver's landing can discard the job when core 0 stamped one of them - or, with dpl_pj_plat.strict, a TRAP
 *     that aborts the job (form (a));
 *   - a store: the page copied first (copy on first write) and a pristine copy kept; the table entry then carries the
 *     private flag (bit 0), so later stores cost what a load costs. dpl_pj_finish compares each written page with
 *     its pristine copy: the LOG, (address, base, value) for every dword that changed.
 * A call the copies have no job-mode body for (an indirect target or a direct callee outside the closure, an import),
 * the CRT's error path, the CRT's atexit 0x26CD43 or a stack past the window ABORTS the job (dpl_pj_run's return):
 * nothing of it is kept; the driver runs that tick's physics serially at the landing point.
 * The driver (recchain's: the fork at DplTick2Timed's CALL(10), the landing rule, the stamps) owns the scheduling; this
 * runtime owns the job's memory. One job at a time. */
#pragma once
#include <stdint.h>
#include <setjmp.h>
#include "xv_x86rt.h"

enum { DPL_PJ_STACK_WINDOW = 0x2000u };   /* the partner step 0x202913 reads ~40 locals down to esp - ~0x1000 */

typedef struct dpl_pj_platform {
    uint32_t pool_off, pool_pages;      /* private pages: one arena run, at least the game stack's pages + 512 (the job
                                         * writes 18-38 pages and learns 11-115: + 2048 is roomy) */
    uint32_t stack_lo, stack_hi;        /* the game thread's guest stack (the job's stack run mirrors it) */
    uint32_t trash_off;                 /* the arena offset unmapped pages map to (xv_trash_off) */
    int strict;                         /* 1: form (a) - a page outside the learned set traps the job; 0: form (a*) */
    void (*mark_written)(uint32_t off, uint32_t bytes);   /* host only (may be NULL): the harness's write stamps */
    /* recchain 2026-10-27 (tick2w v4), form (c) CHECKED: a page outside the learned set is copied by the job at its first
     * touch (a COLD page: the worker's copy, not core 0's), and dpl_pj_check compares every copy with the live page at
     * the job's end - core 0 needs no write stamps and copies only the HOT pages at the fork. Read-only image pages
     * (img_rw[vp - img_lo] == 0) are read live in that form: nothing writes them. */
    int checked;
    uint32_t img_lo, img_n;             /* the image's first guest page and page count (img_rw's range) */
    const uint8_t *img_rw;              /* one byte a page: 1 writable (NULL: every page writable) */
    /* (v7, recchain 2026-10-29) the job's BUDGET: back-edges a job may run, its two entries together (0: DPL_PJ_BUDGET).
     * Past it the job aborts (PJ_ABORT_BUDGET): a job on a torn view can loop for ever, and core 0's next landing
     * would wait for it for ever (r355's hang). now_us (may be NULL): the fork's parts timed (dpl_pj_st.us_*). */
    int32_t budget;
    uint64_t (*now_us)(void);
} dpl_pj_platform;
extern dpl_pj_platform dpl_pj_plat;

/* the job, one at a time:
 *   dpl_pj_fork(&job, c, learned, n)   the job's context from core 0's at the fork (its registers; the job's table,
 *                                      stack run and bias); the table empty but for the learned pages (copied now) and
 *                                      the stack window (copied from c->r[4] down); 0 when the platform is not set up
 *   dpl_pj_push(&job, v)               a dword onto the job's stack (the step's push 0 / return address)
 *   dpl_pj_peek32(a)                   a dword as the job sees it now (the step's ecx = [0x339990] on the snapshot)
 *   dpl_pj_run(&job, entry)            one entry on the job's context; 0, or the abort reason (PJ_ABORT_*): then the
 *                                      job is dropped (dpl_pj_reset)
 *   dpl_pj_finish()                    after the last entry: the canary, then the log; 0 or an abort reason
 *   ... the driver reads dpl_pj_log / dpl_pj_touched, lands or discards ...
 *   dpl_pj_reset()                     the table empty again, the pool free (before the next fork) */
int dpl_pj_fork(xctx *job, const xctx *c, const uint32_t *learned, uint32_t nlearned);
void dpl_pj_push(xctx *job, uint32_t v);
uint32_t dpl_pj_peek32(uint32_t a);
int dpl_pj_run(xctx *job, void (*entry)(xctx *restrict c));
int dpl_pj_finish(void);
void dpl_pj_reset(void);
void dpl_pj_reinit(void);               /* host tests only: forget the set-up (a new pool for each case) */
/* form (c), after dpl_pj_finish (the worker): each private page that is a copy - the fork's (hot) or the job's (cold) -
 * against the live page now: the pages core 0 changed meanwhile (the content at the copy, the pristine copy where the
 * job wrote the page). Their guest pages in dpl_pj_changed (dpl_pj_changed_cold: 1 a cold page); the count returned. */
uint32_t dpl_pj_check(void);
extern const uint32_t *dpl_pj_changed;
extern const uint8_t *dpl_pj_changed_cold;

/* the results (valid from dpl_pj_finish to dpl_pj_reset) */
typedef struct dpl_pj_ent { uint32_t a, base, val; } dpl_pj_ent;
extern const dpl_pj_ent *dpl_pj_log;    /* every dword the job changed: its address, its value at the fork (base), the
                                         * job's value - the landing rule's input (recchain's driver) */
extern uint32_t dpl_pj_nlog;
extern const uint32_t *dpl_pj_touched;  /* every guest page the job touched, learned ones included, its stack run never */
extern const uint8_t *dpl_pj_touched_w; /* 1 where the job wrote that page */
extern uint32_t dpl_pj_ntouched;
extern uint32_t dpl_pj_abort_target;    /* the abort's address (a call target, the page) */

typedef struct dpl_pj_stats {
    uint32_t forks, runs, aborts, abort_by_why[16];
    uint32_t pg_learned, pg_touched, pg_cow, pg_dirty, pg_unmapped, pg_stack_outside, rd_cross, wr_cross, dw_logged;
    uint32_t pg_cold, pg_ro, pg_checked, pg_changed;   /* form (c): cold copies, read-only image pages read live, checks */
    uint32_t pg_same;                                  /* (v6) written pages whole-page equal to their pristine copies */
    uint32_t edges_max, canary_kept;                   /* (v7) the most back-edges a finished job ran; forks whose canary
                                                        * slot still held a checked canary (no fill) */
    uint64_t us_reset, us_stack, us_canary, us_learned;   /* (v7) the fork's parts, microseconds (dpl_pj_plat.now_us) */
} dpl_pj_stats;
extern dpl_pj_stats dpl_pj_st;

/* ---- the job-mode runtime (the generated copies call these through src/dpl_pj_mode.h) ---- */
extern uint8_t *g_xram;
#define dpl_pj_hole 0xFFFFF000u                        /* the job table's entry for a page not touched yet */
#define DPL_PJ_PRIV 1u                                 /* an entry's bit 0: a private page the job stores into */
extern uint32_t dpl_pj_tab[1u << 20];                  /* the job's page table: arena offset | DPL_PJ_PRIV */
void *pj_rd_slow(uint32_t a, uint32_t n);
void *pj_wr_slow(uint32_t a, uint32_t n);
void pj_call(xctx *c, uint32_t target);                /* an indirect call: the generated job-mode call table */
void pj_hle(xctx *c, uint32_t addr);                   /* an HLE call: the generated table of job-mode rows */
__attribute__((noreturn)) void pj_abort(uint32_t target, uint32_t why);
enum { PJ_ABORT_VCALL = 1, PJ_ABORT_CALL = 2, PJ_ABORT_NEVER = 3, PJ_ABORT_CROSS = 4, PJ_ABORT_POOL = 5, PJ_ABORT_HLE = 6,
       PJ_ABORT_CRT = 7, PJ_ABORT_STACK = 8,
       PJ_ABORT_TRAP = 9,     /* (form (a)) a page outside the learned set */
       PJ_ABORT_BUDGET = 10 }; /* (v7) the job ran past its back-edge budget (dpl_pj_plat.budget) */
enum { DPL_PJ_BUDGET = 1 << 24 };      /* (v7) the default budget: back-edges + guest accesses (v7b); ~300x the host's largest job (see
                                         * tick2w_v7/README.txt for the host fixtures' largest job) */
extern int32_t dpl_pj_left;            /* (v7) the running job's budget left: dpl_pj_mode.h's X_PREEMPT (back-edges) and
                                         * (v7b) pj_rd / pj_wr (every access) count it down */

enum { PJP_FREE = 0, PJP_STACK, PJP_SNAP, PJP_COW, PJP_OLD, PJP_COLD };
typedef struct pj_page { uint8_t kind, flagged; uint32_t vpage, live_off, pristine_off; } pj_page;
extern pj_page *dpl_pj_pages;

static inline __attribute__((always_inline)) void *pj_rd(uint8_t *xram, uint32_t a, uint32_t n)
{
    if (__builtin_expect(--dpl_pj_left < 0, 0)) pj_abort(a, PJ_ABORT_BUDGET);   /* (v7b) every access counts too */
    const uint32_t off = dpl_pj_tab[a >> 12];
    if (__builtin_expect(off == dpl_pj_hole || (a & 0xFFFu) > 0x1000u - n, 0)) return pj_rd_slow(a, n);
    return xram + (off & ~DPL_PJ_PRIV) + (a & 0xFFFu);
}
static inline __attribute__((always_inline)) void *pj_wr(uint8_t *xram, uint32_t a, uint32_t n)
{
    if (__builtin_expect(--dpl_pj_left < 0, 0)) pj_abort(a, PJ_ABORT_BUDGET);   /* (v7b) */
    const uint32_t off = dpl_pj_tab[a >> 12];
    if (__builtin_expect(!(off & DPL_PJ_PRIV) || (a & 0xFFFu) > 0x1000u - n, 0)) return pj_wr_slow(a, n);
    return xram + (off - DPL_PJ_PRIV) + (a & 0xFFFu);
}
static inline __attribute__((always_inline)) void *pj_rp(uint8_t *xram, uint32_t a) { return pj_rd(xram, a, 1u); }
