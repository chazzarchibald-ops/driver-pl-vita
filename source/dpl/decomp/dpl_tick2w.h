/* dpl_tick2w.h - the second tick's work on a worker (recchain, 2026-10-25; the coordinator's port-driver order). Two
 * jobs of the tick 0x134E50 (src/dpl_frame_hle.c xv_hle_DplTick2Timed), each behind its own switch, both off by default:
 *
 * GROUP G, EXACT (int dpl_group_g = 0; menu "LIGHT SLOTS ON A WORKER (EXACT)"; decomp/results/groupg_tls_model.txt)
 *   The tick's light slots - 11 (0x138F90), 12 ([3399B4]+20h), 13 ([3399B0]+0Ch), 17 (0x9A460), 18 (0x133910),
 *   19 (0x1343D0), 21 (0x938F0), 22 (0x12FB90), 23 (0x93DC0) and the chain 26-28 (0x1B9AE0, 0x1B50D0, 0x1AB160 with the
 *   glue between them) - run as LOGGING-MODE COPIES (M7's worker_gen, gen/g_port_ext; runtime dpl_g.c) on one dpl_par
 *   worker, from the tick's start. At its own slot core 0 commits a task when it saw the serial inputs: the frame
 *   registers (ebx ebp esi edi, the x87 stack pointer, fcw, df) and the slot's own (ecx, eax / edx where the tick sets
 *   them, the call's target) as predicted, then dpl_g_check (esp, the fork's reads, every exposed byte against live
 *   memory now); then dpl_g_lay (its writes, the dead stack included), its queued SetVolume calls made (the platform),
 *   its end registers merged (a register the task wrote takes the task's value; the dead-in registers start as
 *   sentinels, so a write is told from the predicted value). Otherwise the task is dropped and the slot runs on core 0,
 *   as today. A task the worker has not started when core 0 reaches its slot is cancelled (the slot runs serially);
 *   one it is running is waited for. The forks (the zone's copy, the fork reads) are the worker's, so core 0 pays the
 *   checks, the lays and the merges only. Nothing of a task reaches live memory before its commit, so the game's state
 *   is the serial one at every slot.
 *
 * THE PHYSICS JOB, NOT EXACT (int dpl_phys_lag = 0; menu "PHYSICS ONE TICK LATE (NOT EXACT)";
 *   decomp/results/physics_job_design.txt)
 *   At slot 10 (0x22B850) of tick N: the job of tick N-1 is joined and LANDED (below); then job N is FORKED (M7's
 *   dpl_pj: the learned pages copied, the stack window, the job's own table) and posted: on its dpl_par worker it
 *   runs 0x22B850, then the world step exactly as slot 14 calls it (ecx = [0x339990] in the job's view, push 0, return
 *   address 0x134F31; JOB-MODE COPIES, gen/pj_port). Core 0 skips slot 10's call and slot 14's (the step) and goes on:
 *   the tick's physics reaches the game one tick late.
 *   The landing: the world-query scratch (0x337714.., 0x3894D0..) is not landed; a dword core 0 changed since the fork
 *   keeps core 0's value; every other logged dword gets the job's value (stamped as core 0's stores).
 *   dpl_phys_lag = 1, form (a*): a page the job read live (not in the learned set) that core 0 wrote during the window
 *     DISCARDS the job (core 0's write stamps: XV_STAMP_WRITES / XV_CHECK_GUEST_ADDRESS builds); so does a live page
 *     in a writable image section (the lifted code's image stores, X_IMG* / X_LW*, are not stamped) and any change
 *     of the page table (xv_xpt_gen). Such pages are LEARNED: copied at every later fork, until 600 windows pass in
 *     which core 0 did not write them (image pages: in which the job did not touch them). A build without stamps
 *     runs = 1 as form (a) (one [fail] line).
 *   dpl_phys_lag = 2, form (a) trap and learn: the job is DROPPED when it touched any page outside the learned set;
 *     every page a job touched is learned (aged out after 600 windows untouched). No stamps needed.
 *   dpl_phys_lag = 3, form (c) CHECKED (v4, 2026-10-27: on r331 form (a)'s fork copied ~183 learned pages, 22-40 ms
 *     of core 0 a frame; the host screen: core 0 writes only 13-26 of them in a window): the fork copies only the HOT
 *     pages - those core 0 was seen changing while a job ran - and the stack window. The job copies every other page
 *     it touches itself, at the first touch, on the worker (a COLD page; read-only image pages are read live), and
 *     at its end compares every copy, hot and cold, with the live page (dpl_pj_check). A changed page is learned hot
 *     (copied at the forks of the next 240 windows, again from each change); a changed COLD page also DISCARDS the job
 *     (its copy may be torn, or newer than the fork). No stamps needed. A cold page core 0 writes between the fork
 *     and the job's first touch is not seen: the job reads that newer value (as the serial step at slot 14 would).
 *   dpl_phys_lag = 4, form (c) that LANDS a job whose cold page changed (learned as in 3): the job's copy is older than
 *     core 0's value, and the landing keeps core 0's dwords where they changed.
 *   A discarded, dropped or aborted job's tick runs on core 0 at the landing, late (0x22B850, then the step). An
 *   abort: a call with no job-mode copy (an indirect target, an import), the CRT's error path, the stack window.
 *   At a global sync point (dpl_tick2w_sync: the tick guard, the menu's requests that call the game) the job in
 *   flight is joined and landed; one that cannot land there loses that tick's physics (counted: "skipped").
 *
 * The decomp side: this header, src/dpl_tick2w.c (the drivers), src/dpl_frame_hle.c (the hooks). The platform - the
 * port's dpl/dpl_tick2w_port.c, or a harness test - fills dpl_tick2w_plat and calls dpl_tick2w_install once. */
#pragma once
#include <stdint.h>
#include "xv_x86rt.h"

/* the switches (exported, non-static: the port's menu rows read and write them) */
extern int dpl_group_g;           /* int dpl_group_g = 0;  1 LIGHT SLOTS ON A WORKER (EXACT) */
extern int dpl_group_g_worker;    /* int dpl_group_g_worker = -1;  the dpl_par worker of G (-1: the platform's default) */
extern int dpl_phys_lag;          /* int dpl_phys_lag = 0;  1 form (a*), 2 form (a) trap and learn, 3 form (c) checked,
                                   * 4 form (c) landing a changed cold page (NOT EXACT) */
extern int dpl_phys_lag_worker;   /* int dpl_phys_lag_worker = -1;  the dpl_par worker of the physics job (-1: default) */

/* src/dpl_frame_hle.c's hooks (dpl_tick2_begin / _slot / _chain / _end): dpl_tick2w_install points them here */
void dpl_tick2w_install(void);
/* a global sync point (core 0): the physics job in flight joined and landed */
void dpl_tick2w_sync(void);
void dpl_tick2w_reinit(void);     /* host tests only: forget the set-up and the learned set */
/* the 5 s lines (core 0): G's and the physics job's, fr frames in the period; each returns its length (0: nothing to
 * say: the switch off and nothing ran) */
unsigned dpl_tick2w_line_g(char *buf, unsigned size, double fr);
unsigned dpl_tick2w_line_pj(char *buf, unsigned size, double fr);

typedef struct dpl_tick2w_platform {
    /* job(arg) on worker wi beside core 0, not waited for: 1 started, 0 not (busy, no such worker: nothing ran);
     * join(wi) returns when it has returned. Core 0 only. */
    int (*start)(unsigned wi, void (*job)(void *arg), void *arg, const xctx *c);
    void (*join)(unsigned wi);
    unsigned (*workers)(void);            /* worker indexes 0 .. workers() - 1 */
    unsigned g_worker, pj_worker;         /* the defaults (dpl_group_g_worker / dpl_phys_lag_worker = -1) */
    /* core 0 at the first use of each job (c: the hook's context): fill dpl_g_plat / dpl_pj_plat (stack, trash, arena,
     * pool); 1 done, 0 not possible (that job stays serial; the platform says why once). Its guest stack range. */
    int (*setup_g)(const xctx *c);
    int (*setup_pj)(const xctx *c);
    uint32_t stack_lo, stack_hi;          /* the game fiber's guest stack (set by setup_g / setup_pj) */
    /* 1 when the jobs may run from this hook's context (core 0's game fiber on the live table, not a snapshot batch) */
    int (*live)(const xctx *c);
    /* G: the queued SetVolume call (q: esp, return address, pStream, lVolume) made now, on core 0 (c: its context) */
    void (*setvolume)(xctx *c, const uint32_t q[4]);
    /* the physics job: 0x22B850 as core 0 runs it (the late serial tick); write stamps: a new epoch (core 0's later
     * stores stamp at least that), an arena page's stamp; NULL: no stamps in this build (form (a*) runs as (a)) */
    void (*phys_22b850)(xctx *c);
    uint32_t (*epoch_new)(void);
    uint32_t (*page_epoch)(uint32_t arena_page);
    uint32_t (*xpt_gen)(void);            /* the page table's generation (NULL: not checked) */
    uint32_t image_lo, image_hi;          /* the XBE image's guest range */
    const uint8_t *image_rw;              /* one byte a page of it: 1 a writable section (NULL: every page writable) */
    void (*log)(const char *line);        /* a [fail] / note line (core 0) */
    uint64_t (*now_us)(void);             /* microseconds (the 5 s lines' times; may be NULL) */
} dpl_tick2w_platform;
extern dpl_tick2w_platform dpl_tick2w_plat;

/* counters (the 5 s lines print them; host tests read them) */
typedef struct dpl_tick2w_g_stats {
    uint32_t ticks, posted, busy, notlive, setup_fail;
    uint32_t ok[10], conflict[10], aborted[10], cancelled[10];   /* per task (k_g's order: slots 11 12 13 17 18 19 21 22 23 26) */
    uint32_t why_conf[8];                 /* 0 registers, 5 the call's target, 6 memory on the game stack, G_CONFLICT_* */
    uint32_t why_abort[16];               /* G_ABORT_* (0: the fork failed) */
    uint32_t waits, setvol;
    uint64_t wait_us, hook_us, worker_us;
    uint32_t pages_max, log_max;
    uint32_t first_why[10], first_at[10]; /* per task: the first abort since the last 5 s line (its G_ABORT_* and address) */
} dpl_tick2w_g_stats;
typedef struct dpl_tick2w_pj_stats {
    uint32_t forks, landed, discard_stamp, discard_image, discard_remap, discard_target, dropped_a, aborted, late,
             skipped, busy, notlive, setup_fail, nostamps;
    uint32_t abort_why[16], abort_target;
    uint32_t learned, learned_image, lazy, dw_landed, dw_kept, dw_scratch;
    uint32_t c_forks, c_hot, c_cold, c_ro, c_hot_changed, c_cold_changed, discard_cold;   /* form (c) */
    uint32_t pb_queued, pb_replayed, pb_dropped;   /* v5: the job's particle builds (0x252B00), deferred to the landing */
    uint64_t fork_us, land_us, wait_us, late_us, worker_us;
} dpl_tick2w_pj_stats;
extern dpl_tick2w_g_stats dpl_tick2w_gst;
extern dpl_tick2w_pj_stats dpl_tick2w_pst;
