/* dpl_g.h - GROUP G's access runtime: the LOGGING mode, value-validated speculation, EXACT (worker_gen, 2026-10-24;
 * the coordinator's item 3, decomp/results/worker_copies_spec_recchain.txt section 2, results/groupg_tls_model.txt).
 *
 * The G tasks (recchain's logs/g_closure.txt: DplTick2Timed's tasks 10 11 12 16 17 18 20 21 22 24) run as
 * LOGGING-MODE COPIES (worker_gen/tools/mk_m7_ai.py --mode g, never edited) on a worker, ahead of their slots; each is
 * committed at its own slot on core 0. src/dpl_g_mode.h routes every guest access of the copies here:
 *   - RECORDS: a guest page's first touch copies it into a private host page, keyed by its arena page (aliases share
 *     one copy); the stack zone's pages are copied at the fork, the others at the task's first touch. Per page, byte
 *     maps: W, the bytes the task wrote; E, the bytes it read before writing them;
 *   - a store: into the copy, its bytes marked W - nothing reaches live memory before the commit;
 *   - a load of bytes the task has not written: EXPOSED - logged once per byte (dpl_g_ent: the dword's address and
 *     arena offset, its value as the task saw it, the byte mask); a load of bytes it wrote reads its own values;
 *   - the stack: the ZONE [esp - DPL_G_ZONE, esp) below the fork's esp, copied at the fork; its bytes are guest memory
 *     like any other (exposed when read before written, laid at the commit). An access to the game thread's stack
 *     outside the zone aborts the task (above the fork's esp: the tick's own frame);
 *   - imports: DirectSound's SetVolume 0x2A9991 is QUEUED (esp, return address, pStream, lVolume; eax = DS_OK, esp
 *     += 12 - the port's handler returns 0 and touches no guest memory); the driver replays the queue at the commit.
 *     Any other import, an indirect target or a direct callee with no logging-mode body, a trap (#DE), an unmapped
 *     page, the budget or the pool ABORTS the task (dpl_g_run's return).
 * The commit, on core 0 at the task's slot (the driver's, in this order):
 *   1. dpl_g_check: core 0's esp is the fork's, and every exposed byte (and the fork's own reads, dpl_g_fork_rd32)
 *      equals live memory now: the task saw the serial inputs, so its run is the serial run;
 *   2. dpl_g_lay: the W bytes onto live memory (the stack leftovers included; stamped through dpl_g_plat.mark_written);
 *   3. the queue replayed (dpl_g_q), then the end registers per the tick's convention (the driver's);
 *   any difference at 1: dpl_g_drop, and the task runs serially there.
 * Speculative inputs can be inconsistent (a torn list, a stale pointer): the copies never write live memory, the game
 * stack and the unmapped page are bounds-checked, loops and accesses are budgeted, a trap aborts. The worker's HOST
 * stack must take the zone's deepest recursion (1 MB is roomy).
 * Threads: forks, checks and lays on core 0; runs on ONE worker (dpl_g_tab is the running task's table). The records
 * and the log are shared by every live task until dpl_g_reset (no task live: after the tick's last commit). A task
 * handed between the threads needs the driver's release / acquire (its own flag, or dpl_g_task.state). */
#pragma once
#include <stdint.h>
#include <setjmp.h>
#include "xv_x86rt.h"

enum { DPL_G_ZONE = 0x2000u,          /* recchain: the deepest stale-stack access is 2,108 bytes below the slot's esp */
       DPL_G_QMAX = 16u,              /* SetVolume calls a task may queue */
       DPL_G_FORK_RD = 16u };         /* reads the driver makes at the fork (dpl_g_fork_rd32) */

typedef struct dpl_g_platform {
    uint32_t stack_lo, stack_hi;      /* the game thread's guest stack: an access there outside a task's zone aborts it */
    uint32_t trash_off;               /* the arena offset unmapped pages map to (xv_trash_off): a touch aborts the task */
    uint32_t arena_bytes;             /* g_xram's size: the alias map's range (an arena page past it aborts the task) */
    uint32_t pool_pages;              /* private pages, every live task together (0: 1024) */
    uint32_t log_max;                 /* exposure log entries, every live task together (0: 65536) */
    int32_t budget;                   /* a run's back-edges + guest accesses (0: 1 << 26) */
    void (*mark_written)(uint32_t off, uint32_t bytes);   /* the lay's stamps (the harness's xv_mark_written, the port's
                                                           * page epochs); may be NULL */
    const uint8_t *copy_from;         /* host tests only (NULL in the port): first touches copy pages from this image of
                                       * the arena (an older state: the validation's test), not from live memory */
    int copy_zone;                    /* host tests only: the fork's zone from copy_from too */
} dpl_g_platform;
extern dpl_g_platform dpl_g_plat;

/* an exposed dword: its guest address and arena offset (dword-aligned), its value as the task read it, the bytes
 * (bit k: byte k) the task read there before writing them */
typedef struct dpl_g_ent { uint32_t a, off, val, mask; } dpl_g_ent;

enum { DPL_G_FREE = 0, DPL_G_FORKED, DPL_G_RAN, DPL_G_ABORTED, DPL_G_LAID };
typedef struct dpl_g_task {
    volatile uint32_t state;          /* DPL_G_*: forked (core 0), ran / aborted (the worker), laid (core 0) */
    uint32_t why, at;                 /* an abort's reason (G_ABORT_*) and address; a check's difference (dpl_g_check) */
    uint32_t esp;                     /* the fork's esp (the commit's must be the same) */
    uint32_t zone_lo, zone_top;       /* the zone: [esp - DPL_G_ZONE, esp + above) (dpl_g_fork) */
    const uint32_t *xpt;              /* core 0's page table at the fork: first touches and the commit read through it */
    uint32_t rec_head;                /* its records (a list through g_rec.next; 0 ends it) */
    uint32_t log_lo, log_hi;          /* its exposure entries: dpl_g_log[log_lo .. log_hi) */
    uint32_t nfrd;                    /* the fork's own reads (dpl_g_fork_rd32), validated with the log */
    uint32_t frd[DPL_G_FORK_RD][2];   /* (address, value) */
    uint32_t nq;                      /* SetVolume calls queued: (esp, return address, pStream, lVolume) */
    uint32_t q[DPL_G_QMAX][4];
    uint32_t npages, nexposed, nwritten;   /* stats: pages touched, bytes exposed, bytes written */
    int32_t left;                     /* the task's budget left (its runs and reads share dpl_g_plat.budget) */
} dpl_g_task;

/* core 0, at the fork point: the task's context (= c), its zone copied from c's stack: DPL_G_ZONE bytes below
 * c->r[4], and `above` bytes above it - 0 (recchain's rule: the tick's frame is not the task's), or the frame's
 * bytes a task takes pointers to (the self-check's task 24: 0x1B9AE0 / 0x1B50D0 write out-parameters at
 * [ebp-4] / [ebp-10h]); those bytes are validated and laid like the rest. 1, 0 when the platform is not set up,
 * or minus an abort reason (the pool, a zone outside the game stack). The driver then sets the task's registers. */
int dpl_g_fork(dpl_g_task *t, xctx *job, const xctx *c, uint32_t above);
/* core 0, at the fork: a dword the driver reads to set the task's registers (esi = [[0x339BA8]+24h]): read live
 * through core 0's table, validated at the commit with the task's exposed bytes */
uint32_t dpl_g_fork_rd32(dpl_g_task *t, uint32_t a);
/* the worker: npush dwords pushed in order onto the task's stack (the call's arguments, then its return address),
 * then the task's code at target (g_call: its logging-mode body). 0, or the abort reason (G_ABORT_*): t->why, t->at */
int dpl_g_run(dpl_g_task *t, xctx *job, uint32_t target, const uint32_t *push, unsigned npush);
/* a task of several calls (task 24: 0x1B9AE0, then eax = [eax], esi = [0x339ABC], 0x1B50D0, 0x1AB160), on the worker
 * right after its previous step - no other task's run in between (else the task aborts, G_ABORT_ORDER):
 *   dpl_g_cont(t, &job, target, push, npush)  the next call, as dpl_g_run on the same task: its records, zone, queue
 *                                             and log go on (log_hi grows), its budget too; 0 or the abort reason
 *   dpl_g_rd32(t, a)                          the driver's glue between two calls: a dword as the task sees it (its
 *                                             own writes; else exposed, logged, validated at the commit); 0 when the
 *                                             task aborted on it (t->state DPL_G_ABORTED, t->why) */
int dpl_g_cont(dpl_g_task *t, xctx *job, uint32_t target, const uint32_t *push, unsigned npush);
uint32_t dpl_g_rd32(dpl_g_task *t, uint32_t a);
/* core 0, at the task's slot: 0 when core 0's esp is the fork's and every exposed byte equals live memory now, else
 * the difference (G_CONFLICT_*; t->at its address) - then dpl_g_drop and the serial run */
int dpl_g_check(dpl_g_task *t, const xctx *c);
void dpl_g_lay(dpl_g_task *t);        /* core 0, after a check of 0: the task's writes onto live memory */
void dpl_g_drop(dpl_g_task *t);       /* (a dropped task's records stay allocated until dpl_g_reset) */
void dpl_g_reset(void);               /* no task live: the records, the pool and the log free again */
void dpl_g_reinit(void);              /* host tests only: forget the set-up (a new platform) */
enum { G_CONFLICT_ESP = 1, G_CONFLICT_MEM = 2, G_CONFLICT_FORK_RD = 3, G_CONFLICT_STATE = 4 };

extern const dpl_g_ent *dpl_g_log;    /* every live task's exposure entries (a task's: log_lo .. log_hi) */

typedef struct dpl_g_stats {
    uint32_t forks, runs, conts, aborts, abort_by_why[16], checks, conflicts, conflict_by_why[8], lays;
    uint32_t pages, aliases, exposed_dw, bounce, laid_bytes, queued;
} dpl_g_stats;
extern dpl_g_stats dpl_g_st;

/* ---- the logging-mode runtime (the generated copies call these through src/dpl_g_mode.h) ---- */
extern uint8_t *g_xram;
#define G_SLOW 0x80000000u                    /* a table entry's flag: every access to the page takes the slow path */
typedef struct g_rec {
    uint64_t w[64], e[64];                    /* the byte maps: written; exposed (read before written) */
    uint8_t *host;                            /* the private copy */
    uint32_t vp, live_off, next;              /* its first guest page, the arena page, the task's next record */
    uint32_t zlo, zhi;                        /* a stack page: the zone's bytes in it [zlo, zhi); else 0, 0x1000 */
    uint32_t stack;
} g_rec;
extern uint32_t dpl_g_tab[1u << 20];          /* the running task's table: record index (0: not touched) | G_SLOW */
extern g_rec *dpl_g_rec;
extern int32_t dpl_g_left;                    /* the running task's budget */
void *g_rd_slow(uint32_t a, uint32_t n);
void *g_wr_slow(uint32_t a, uint32_t n);
void g_expose(g_rec *p, uint32_t o, uint32_t n);
void g_call(xctx *c, uint32_t target);        /* an indirect call: the generated logging-mode call table */
void g_hle(xctx *c, uint32_t addr);           /* an HLE call: the generated table of logging-mode rows */
int g_import(xctx *c, uint32_t addr);         /* the generated table's default: 1 when the runtime took the import */
__attribute__((noreturn)) void g_abort(uint32_t at, uint32_t why);
__attribute__((noreturn)) void g_xv_trap(xctx *c, uint32_t eip);   /* xv_trap in the copies (G_EARLY) */
enum { G_ABORT_VCALL = 1, G_ABORT_CALL = 2, G_ABORT_NEVER = 3, G_ABORT_CROSS = 4, G_ABORT_POOL = 5, G_ABORT_HLE = 6,
       G_ABORT_CRT = 7, G_ABORT_STACK = 8, G_ABORT_TRAP = 9, G_ABORT_UNMAPPED = 10, G_ABORT_BUDGET = 11,
       G_ABORT_LOG = 12, G_ABORT_QUEUE = 13,
       G_ABORT_ORDER = 14,     /* a continuation (dpl_g_cont / dpl_g_rd32) after another task's run */
       G_ABORT_COP60 = 15 };   /* (recchain 11-27) an indirect call to the police tick 0x71E50 while its row (cop60
                                * package 2) is not the lift: 60 Hz with cop60 or cop60eval on (dpl_g_cops_refuse) */
int dpl_g_cops_refuse(void);   /* (recchain 11-27) 1: g_call aborts a task's call to 0x71E50 (G_ABORT_COP60) */

/* the fast paths: a touched page, a scalar inside one 64-byte block of its byte maps */
static inline __attribute__((always_inline)) void *g_rd(uint32_t a, uint32_t n)
{
    const uint32_t e = dpl_g_tab[a >> 12], o = a & 0xFFFu;
    if (__builtin_expect(((e - 1u) >= G_SLOW - 1u) | (n > 8u) | ((o & 63u) > 64u - n) | (--dpl_g_left < 0), 0))
        return g_rd_slow(a, n);
    g_rec *const p = &dpl_g_rec[e];
    const uint64_t m = ((1ull << n) - 1u) << (o & 63u);
    if (__builtin_expect(((p->w[o >> 6] | p->e[o >> 6]) & m) != m, 0)) g_expose(p, o, n);
    return p->host + o;
}
static inline __attribute__((always_inline)) void *g_wr(uint32_t a, uint32_t n)
{
    const uint32_t e = dpl_g_tab[a >> 12], o = a & 0xFFFu;
    if (__builtin_expect(((e - 1u) >= G_SLOW - 1u) | (n > 8u) | ((o & 63u) > 64u - n) | (--dpl_g_left < 0), 0))
        return g_wr_slow(a, n);
    g_rec *const p = &dpl_g_rec[e];
    p->w[o >> 6] |= ((1ull << n) - 1u) << (o & 63u);
    return p->host + o;
}
