/* dpl_offload.c - the draw passes on the render thread (core 2): the port's half of the offload (dpl_offload.h;
 * the design is the coordinator's, decomp/results/drawrun_offload_design.txt and drawrun_offload_part2.txt).
 *
 * The render thread gets a guest context of its own - a guest thread made by Xita's kernel only for its stack
 * (one contiguous run, as the generated stack fast path needs), KPCR (fs:, its own SEH chain) and TLS block (a
 * copy of the game thread's), never scheduled - and runs the moved region on it inside one ring record
 * (dpl_render_post_region). Xita's runtime knows that context as xv_aux_ctx: indirect calls skip the owner's
 * target cache, back-edges never yield into the owner's fibers, and every HLE call it makes comes through
 * xv_aux_hle here, which reports once with [fail] each XAPILIB / DSOUND function (dpl_offload_ok.h) and each
 * kernel import the region reaches - the single-owner kernel is not safe there while the game thread runs; the
 * decomp's measured closure (INTEGRATION 51) reaches them only under the buffer tables' one-time creation - and
 * lets D3D, XGRAPHICS and the decomp's rows (game code the timed copies call through XV_HLE_CALL) through.
 *
 * Modes (the menu's "DRAW PASSES ON CORE 2"): 0 off; 1 synchronous - the game thread hands over and waits, the
 * mechanics without any overlap (packet fields 0: the region reads the live globals); 2 overlapped - the game
 * thread waits only for the region before, publishes its results and prepares the next (the decomp's
 * dpl_offload_publish / dpl_offload_prepare, which double-buffer the arena and the list and snapshot the
 * views), and goes on with the traversal while the render thread draws. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include "xk.h"
#include "dpl_offload.h"
#include "dpl_offload_ok.h"
#include "dpl_menu.h"                            /* dpl_render_get(DPL_RS_FRAME): menu frames run their passes here */
#include "dpl_hitch.h"                           /* R443 (port, 11-15): dpl_offload_hitch_totals (HITCH LOG) */
#include "decomp/dpl_n14.h"                      /* R450 (port, 11-17): N14's dpl_n14_pass (n14_pass_start, below) */

int dpl_offload_menus_inline = 0;                /* the menu's DRAW PASSES IN MENUS: 1 game core, 0 as the mode says (default 0 since
                                                  * 12-18, ADD96 BA295, the user: "draw passes in menus as default") */
static int g_hold_inline;                         /* frames whose passes run on the game thread (a level change: below) */
void dpl_offload_hold_inline(int frames) { if (frames > g_hold_inline) g_hold_inline = frames; }
static int g_menu_inline;                        /* the last hand-off ran a menu frame here */
static unsigned g_menu_frames;                   /* this stats period: menu frames run here */

#define OLOG(...) xk_os_log("[offload] " __VA_ARGS__)

xctx *dpl_rt_ctx;
const dpl_rt_packet_t *dpl_rt_packet;
extern xctx *volatile xv_aux_ctx;                /* xv_x86rt.c */

/* the decomp side: weak, so a build without it links (and the menu hides the option) */
extern uint32_t dpl_offload_on __attribute__((weak));
extern uint32_t dpl_offload_snapbuf __attribute__((weak));
void dpl_region_run(xctx *c) __attribute__((weak));
void dpl_offload_prepare(xctx *c, dpl_rt_packet_t *p, int slot) __attribute__((weak));
void dpl_offload_publish(xctx *c) __attribute__((weak));

/* the renderer (dpl_render_vgl.c) */
uint32_t dpl_render_post_region(void (*fn)(void *), const void *arg, uint32_t bytes);
void dpl_render_wait_region(uint32_t seq);
uint32_t dpl_render_region_us(int reset);
void dpl_present_game_side(void);
/* r418: a snapshot taken in dpl_present_game_side gets its "HPRE" chunk here, at the decision (dpl_render_vgl.c, above
 * mem_snapshot): path 0 overlapped (publish + prepare into slot), 1 held, 2 a menu frame, 3 no prepare. Nothing pending:
 * a return. */
void dpl_render_snapshot_hpre(uint32_t mode, uint32_t slot, uint32_t path, uint32_t sort_region);
extern uint32_t dpl_offload_sort_region __attribute__((weak));
#define SNAP_HPRE(path) dpl_render_snapshot_hpre((uint32_t)g_mode, (uint32_t)g_slot, (path), &dpl_offload_sort_region ? dpl_offload_sort_region : 0u)

static int g_mode;                               /* what runs: 0 game thread, 1 sync, 2 overlapped, 3 own core */
static uint32_t g_rt_esp0, g_last_seq, g_frames;
static uint32_t g_last_rg_seq;                   /* mode 3: the last region handed to the region thread */
static uint32_t g_region_us_period;              /* this stats period: the region's time on whichever thread ran it */
/* The packets (r217): one per prepare slot, kept where the region reads them. The decomp finds a region's snapshot slot
 * by the packet's ADDRESS (dpl_offload_ho_of: slot.packet == the region's packet), so the packet prepare filled must be
 * the very one the region gets, never a copy. Until r216 the hand-off's stack packet was copied on the way (the region
 * thread's g_rg_pkt, the render ring, then a render-thread copy): every lookup missed - the 5 s line's "packets not
 * prepared", ~2,500 a second - and every region fell back to the latest hand-off record: the LIVE views and dynamic
 * geometry, not the snapshots, in both ON modes (SYNC TEST prepares nothing): the car drawn against the next frame's
 * camera. g_pk_sync: SYNC TEST's packet, never prepared, so it never matches a slot. */
static dpl_rt_packet_t g_pk[2], g_pk_sync;
static int g_slot;
static uint64_t g_wait_us, g_sync_us;            /* this stats period: the game thread waiting (overlap / sync) */
/* running totals for the frame-rate line (dpl_offload_osd), never reset: the region's time on the render thread, the
 * game thread's waits (hand-off, sync, early join) and its publish + prepare, and the frames handed off */
static uint32_t g_cum_region_us;
static uint64_t g_cum_wait_us, g_cum_join_us, g_cum_prep_us;
static unsigned g_cum_frames;
static unsigned g_handoffs, g_inline, g_guard_hits, g_stack_bad;

/* the decomp's state and counters (dpl_offload_hle.c, dpl_lod_offload_hle.c; INTEGRATION 51) */
extern uint32_t dpl_offload_prepared_ok __attribute__((weak));   /* 0 after a prepare that could not: the region inline */
extern uint32_t dpl_offload_shadow_full __attribute__((weak)), dpl_offload_shadow_peak __attribute__((weak)),
                dpl_offload_unknown_packet __attribute__((weak)), dpl_offload_present_drift __attribute__((weak)),
                dpl_offload_prepare_fail __attribute__((weak)), dpl_offload_rebased __attribute__((weak));

int dpl_offload_available(void) { return &dpl_offload_on != NULL && dpl_region_run != NULL; }
static int overlap_available(void) { return dpl_offload_prepare && dpl_offload_publish && &dpl_offload_prepared_ok; }

static int ctx_create(void)
{
    if (dpl_rt_ctx) return 1;
    xk_thread *t = xk_thread_create(0x40000, 0, 0, 0, 0, 1);    /* never resumed: its context only */
    if (!t) { OLOG("[fail] no guest thread for the render thread's context: the passes stay on the game thread\n"); return 0; }
    xk_thread *m = xk_cur;
    if (m && m->tls && t->tls) {                 /* the game thread's TLS block, so the region's TLS reads see the same */
        uint32_t n = m->stack_base - (m->tls + 4u), tn = t->stack_base - (t->tls + 4u);
        if (n == tn) for (uint32_t i = 0; i + 4u <= n; i += 4u) X_W32(t->tls + 4u + i) = X_M32(m->tls + 4u + i);
        else OLOG("[fail] TLS blocks differ (game %u bytes, render %u): the render context's left as made\n", n, tn);
    }
    g_rt_esp0 = t->ctx.r[4];
    dpl_rt_ctx = &t->ctx;
    xv_aux_ctx = dpl_rt_ctx;
    OLOG("the render thread's guest context: thread %d, stack %08X..%08X, fs %08X, esp %08X\n",
         t->id, t->stack_limit, t->stack_base, t->ctx.fs_base, g_rt_esp0);
    return 1;
}

/* Mode 3, "ON (OWN CORE)": the region on a thread of its own (DPL_ROLE_REGION: core 3 with CapUnlocker, else 2) that
 * records into the render ring as the game thread does, the render thread on core 1 drawing behind it - the passes'
 * producer / consumer of r160 with the producer off core 0, so the region's guest code and its GL no longer run one
 * after the other on one core (modes 1 and 2 run both on the render thread). The renderer (rq_begin) holds any ring
 * record another thread makes while the region runs until it is done (dpl_offload_rg_join). */
extern volatile int dpl_render_rg_busy;          /* dpl_render_vgl.c */
extern SceUID dpl_render_rg_tid;
static SceUID g_rg_go = -1, g_rg_done = -1;
static volatile uint32_t g_rg_posted, g_rg_finished;
/* REGION SLACK probe (port, ideas 11-29 PO-5e sort-on-draw-core-fulloff rev 2; EXACT, log only): how long the draw core sat
 * idle between the end of region N-1 and core 0's frame-start join - its headroom before it binds (a core-0 cut, SORT ON
 * DRAW CORE or any region growth spends it). Behind THREAD DETAIL (dpl_cores.c dpl_thrinfo; the menu's DEBUG / PROFILING
 * AND TOOLS row, default 0; review F7, coordinator Q7 11-30): off, core 0 pays the switch's test at each join (~10 Thumb
 * instructions + 4 saved registers, objdump none.o; 2-4 joins a frame: < 0.1 us a frame [derived]). region_rt
 * stores its end (the low 32 bits of the clock it already reads, us) before rg_entry's release of g_rg_finished, always (the
 * region's thread, not core 0); join_at(0) reads it after its acquire load, against the wait's own w0: no clock read added.
 * A frame whose region an earlier join (kinds 1-4) or the region guard already waited for counts as joined (F7: it would read
 * as slack). Mode 3 only (g_last_rg_seq); no reading while B3's S window is open (M4 11-30: B3 opens S instead of joining).
 * Totals: core 0's (g_sl_bound_seq also the tick thread's guard: relaxed atomics), read as deltas by dpl_offload_report. */
extern int dpl_thrinfo __attribute__((weak));     /* dpl_cores.c: THREAD DETAIL (the menu's thrinfo row) */
static volatile uint32_t g_rg_end_lo;
static uint32_t g_sl_bound_seq;                  /* the last region a join of kinds 1-4 or the region guard found running */
static uint32_t g_sl_n, g_sl_us, g_sl_joined, g_sl_early, g_sl_lt1, g_sl_lt3, g_sl_stale;
static const dpl_rt_packet_t *volatile g_rg_cur;   /* the packet posted to the region thread (g_pk[slot]: not copied) */
static unsigned g_rg_guard_joins;
/* B3 #1a, the hand-off join (M4 11-11, the port's screen research/b3_handoff_join_port_screen_2026-11-11.txt): with
 * dpl_offload_join_handoff the frame start does not join region N-1; S - the render frame from 0x248EE0's entry to the
 * hand-off - runs beside it, and the hand-off's wait_last is the join. xd3d.c defers S's SetViewport / Clear and
 * replays them right after that wait (before dpl_present_game_side: today's order), lets the back buffer's reads through
 * (GetBackBuffer2, and GetDesc / Release on the back buffer), and closes the window at any other D3D call from S
 * (dpl_offload_s_d3d: the join, the replay, then the call); a ring record from S closes it too (dpl_offload_rg_join,
 * through rq_begin's dpl_render_s_watch when the renderer has it). The window is core 0's flag (g_s_open, xd3d_s_window,
 * S's host TP), never dpl_render_rg_busy: region N-1 may end between the SetViewport and the Clear. Exported switch
 * (the menu's OVERLAP WINDOW values 2 / 3): 0 off (today), 1 B3, 2 VERIFY - joins at the frame start as today, then opens
 * the same window: every would-join is counted and logged as name@return. */
int dpl_offload_join_handoff = 0;
/* xd3d.c: the window (0 / 1 B3 / 2 VERIFY, core 0's) and S's host thread (TPIDRURO), alone in their 64 bytes (v2, DEF-3:
 * the region reads the window at every D3D call; nothing written often may share its cache line) */
struct xd3d_s_hot { int window; uint32_t tp; uint32_t pad[14]; };
extern struct xd3d_s_hot xd3d_s_hot __attribute__((weak));
#define xd3d_s_window (xd3d_s_hot.window)
#define xd3d_s_tp (xd3d_s_hot.tp)
extern uint32_t xd3d_s_deferred[2] __attribute__((weak)), xd3d_s_exempt __attribute__((weak)), xd3d_s_qfull __attribute__((weak));   /* xd3d.c, counts */
void xd3d_s_replay(void) __attribute__((weak));            /* xd3d.c: the deferred calls, in S's order */
extern volatile int dpl_render_s_watch __attribute__((weak));   /* dpl_render_vgl.c (the GPU session's): rq_begin's */
extern int dpl_tick_mode __attribute__((weak));            /* dpl_ticksched_hle.c: TICK THREAD */
extern int dpl_m7_ai_lag __attribute__((weak));            /* dpl_m7_ai.c: AI ONE TICK LATE */
extern volatile int dpl_vehjob_late_open __attribute__((weak));   /* decomp dpl_vehloop_par_hle.c: VEHICLE JOB LATE JOIN */
int dpl_menu_frame_calls_game(void) __attribute__((weak)); /* dpl_menu.c: a request that calls the game this frame */
enum { S_R_MODE = 1u, S_R_IDLE = 2u, S_R_ORDER = 4u, S_R_TICK = 8u, S_R_M7 = 0x10u, S_R_VEHLATE = 0x20u, S_R_MENUREQ = 0x40u,
       S_R_MENUFRAME = 0x80u, S_R_BBSCALE = 0x100u, S_R_VIEWS = 0x200u, S_R_WATCH = 0x400u, S_R_KINDS = 11 };
/* S_R_WATCH (v2, CONC-2): the renderer has no dpl_render_s_watch (the GPU line), so a ring record from S after region N-1
 * ends would pass unseen: B3 refuses; VERIFY opens anyway and says once that its ring count cannot see those */
enum { S_C_HANDOFF, S_C_D3D, S_C_RING, S_C_JOIN, S_C_FRAMEEND, S_C_FIBER, S_C_OTHER, S_C_KINDS };
/* S_C_FIBER (v2, P-1): S's guest fiber hands the baton to another (xk_os_fiber_switch): every guest fiber is a host thread
 * of its own, so another fiber's D3D calls and ring records would be neither deferred nor closers - the window closes
 * first (dpl_offload_s_leave) */
extern volatile int xv_overlap_watch;            /* xv_x86rt.c (declared again below) */
static int g_s_open;                                       /* 0 / 1 B3 / 2 VERIFY: core 0 only */
static uint64_t g_s_t0;
/* the 5 s line's counts: running totals written by core 0 only, read as deltas by dpl_offload_report (no reset) */
static uint32_t g_s_starts, g_s_windows, g_s_refused, g_s_why_n[S_R_KINDS], g_s_close_n[S_C_KINDS], g_s_us, g_s_wait_us, g_s_early_us;
static uint32_t g_s_first_ret, g_s_logged;      /* (v2, LC-1: reset when the switch changes - each mode its own 8 lines) */
static const char *g_s_first_nm;
static unsigned g_s_why_frame;                   /* this frame's refusal bits (VERIFY's would-join lines print them) */
static unsigned g_views_last;                              /* views 4-15 set at the last hand-off (S_R_VIEWS) */
static inline int s_mine(void) { return &xd3d_s_hot && xk_host_tp() == xd3d_s_tp; }
static void s_close(unsigned why)
{
    if (&xd3d_s_hot) xd3d_s_window = 0;                     /* the flags clear first: the replayed Clear's rq_begin passes */
    if (&dpl_render_s_watch) dpl_render_s_watch = 0;
    g_s_open = 0;
    if (xd3d_s_replay) xd3d_s_replay();
    g_s_close_n[why < S_C_KINDS ? why : S_C_OTHER]++;
}
static void s_open(int m)
{
    xd3d_s_tp = xk_host_tp();
    g_s_open = m;
    if (&dpl_render_s_watch) __atomic_store_n(&dpl_render_s_watch, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&xd3d_s_window, m, __ATOMIC_RELEASE);
    xv_overlap_watch = 0;                                  /* as the frame start's join: S's clock reads are not watched */
    g_s_t0 = sceKernelGetProcessTimeWide();
    g_s_windows++;
}
/* an early close's [fail] line (B3) or would-join line (VERIFY): the first 8, and the first since the boot kept */
static void s_early(unsigned kind, const char *name, uint32_t ret)
{
    if (!g_s_first_nm) { g_s_first_nm = name; g_s_first_ret = ret; }
    if (g_s_logged++ < 8) {
        static const char *const k[S_C_KINDS] = { "the hand-off", "a D3D call", "a ring record", "a join", "the frame end", "a fiber switch", "other" };
        if (g_s_open == 1) OLOG("[fail] B3: S window closed early by %s (%s) from %08X (joined region N-1 there)\n", name, k[kind < S_C_KINDS ? kind : S_C_OTHER], ret);
        else OLOG("B3 VERIFY: would have joined at %s (%s) from %08X; this frame B3 %s (refusal bits %03X)\n", name,
                  k[kind < S_C_KINDS ? kind : S_C_OTHER], ret,
                  /* port R432 (review 2 L1): WATCH set = B3 refuses this frame (the renderer lacks the GPU line) */
                  g_s_why_frame & S_R_WATCH ? "refuses (watch)" : g_s_why_frame ? "joins at the frame start (region N-1 idle)" : "opens",
                  g_s_why_frame);
    }
}
static int g_after_pending_any(void);
static uint32_t s_cur_fn(void);   /* port R432 (review 2 L2): xv_cur_fn, defined below its declaration / the profiler macro */
static unsigned s_refuse(void);
static void region_rt(void *arg);
/* r300: the region thread's float mode. The guest fibers and dpl_par's workers run with FPSCR DN and FZ off
 * (x86_float_mode, vita/xk_os_vita_dpl.c: the x86 behaviour, and the SSE helpers need it); this thread started in the
 * Vita's default (RunFast: DN + FZ on), so the passes on core 2 flushed denormals and used default NaNs while the
 * same passes inline on core 0 did not. ON gives it the game thread's mode (the two DRAW PASSES modes then compute
 * the same); OFF keeps the thread's own start mode. Applied before every region. */
int dpl_region_x86fp = 0;                         /* exported switch (menu DRAW CORE FLOATS), 0 until device-tested */
/* R428 (A7): both asm statements clobber "memory", so no load or store can move across the mode switch when region_rt
 * is inlined here (LTO, PGO); the code is the same today (objdump of the object compared) */
static void rg_float_mode(uint32_t start)
{
    uint32_t f;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f) :: "memory");
    const uint32_t want = dpl_region_x86fp ? (f & ~0x03000000u) : ((f & ~0x03000000u) | (start & 0x03000000u));
    if (want != f) __asm__ volatile("vmsr fpscr, %0" :: "r"(want) : "memory");
}
/* M4-14 (12-14) SORT EARLY (dpl_lod_offload_hle.c has the why): the draw list sort on the region thread while core 0 publishes and
 * prepares. The thread can sleep on one semaphore only, so every wake is a post of g_rg_go, and the thread looks at what is posted and not yet
 * taken: first the sort, last the region (g_rg_posted). A wake may find its work done by an earlier one. The semaphore's room is 8:
 * at most three works are open (copy, sort, region), so from room 3 on a refused post leaves a wake for each; with 2 the region's is lost. A sort is no region: it sets no dpl_render_rg_busy and counts no g_rg_finished, so no join, guard or slack reading sees it,
 * and a hand-off that refuses afterwards leaves the thread waiting as before. Core 0 waits for a sort only before it runs the passes
 * itself (es_wait). */
extern uint32_t dpl_offload_sort_early_begin(void) __attribute__((weak));
extern void dpl_offload_sort_early_run(xctx *c) __attribute__((weak));
static volatile uint32_t g_es_req, g_es_done;    /* posted (core 0) and ended (the region thread) */
static uint32_t g_es_taken_req, g_rg_taken;      /* the region thread's: sorts and regions it has taken */
static int es_pending(void) { return __atomic_load_n(&g_es_req, __ATOMIC_ACQUIRE) != g_es_taken_req; }
static volatile uint32_t g_es_end_lo, g_es_prep_lo;   /* the sort's end; prepare's end (0: no sort posted); the clock's low 32 bits, us */
static uint32_t g_es_late_n, g_es_late_us, g_es_late_worst;   /* the region's waits for a sort that outlasted prepare (its thread) */
static uint32_t g_es_c0_n, g_es_c0_us;           /* core 0's (es_wait: an inline run) */
static void es_run(void)
{
    xctx *const c = dpl_rt_ctx;
    c->r[4] = g_rt_esp0; c->preempt = 20000;     /* as region_rt */
    dpl_offload_sort_early_run(c);
    __atomic_store_n(&g_es_end_lo, (uint32_t)sceKernelGetProcessTimeWide(), __ATOMIC_RELAXED);
    __atomic_store_n(&g_es_done, g_es_taken_req, __ATOMIC_RELEASE);
}
/* M4-14 (12-14) EARLY COPY (dpl_lod_offload_hle.c has the why): pieces of prepare's arena copy on the region thread, from the frame
 * start on. A sort posted meanwhile goes between two pieces */
extern uint32_t dpl_offload_copy_early __attribute__((weak)), dpl_offload_ec_bad __attribute__((weak)), dpl_offload_ec_bad_at __attribute__((weak)),
                dpl_offload_ec_bad_was __attribute__((weak)), dpl_offload_ec_bad_is __attribute__((weak));
extern int dpl_offload_copy_early_begin(xctx *c) __attribute__((weak));
extern int dpl_offload_copy_step(xctx *c) __attribute__((weak));
extern void dpl_offload_copy_stop(void) __attribute__((weak));
static volatile uint32_t g_ec_req;               /* copies posted (core 0) */
static uint32_t g_ec_taken_req;                  /* the region thread's: copies it has taken */
static uint32_t g_ec_us;                         /* its time in them (the sorts between not counted) */
static uint32_t g_ec_not;                        /* core 0: frame starts with the switch on that did not ask for one (frame_start) */
static void ec_run(void)
{
    uint64_t t = sceKernelGetProcessTimeWide();
    uint32_t us = 0u;
    while (dpl_offload_copy_step(dpl_rt_ctx))
        if (es_pending()) {
            us += (uint32_t)(sceKernelGetProcessTimeWide() - t);
            ++g_es_taken_req; es_run();
            t = sceKernelGetProcessTimeWide();
        }
    __atomic_add_fetch(&g_ec_us, us + (uint32_t)(sceKernelGetProcessTimeWide() - t), __ATOMIC_RELAXED);
}
static int es_post(void)                         /* core 0, region N-1 ended: 1 = the sort is posted */
{
    if (!dpl_offload_sort_early_begin || !dpl_offload_sort_early_run || !dpl_offload_sort_early_begin()) return 0;
    __atomic_add_fetch(&g_es_req, 1u, __ATOMIC_RELEASE);
    sceKernelSignalSema(g_rg_go, 1);
    return 1;
}
static void es_wait(void)                        /* core 0, before it runs the passes itself: a posted sort has ended */
{
    if (__atomic_load_n(&g_es_done, __ATOMIC_ACQUIRE) == g_es_req) return;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    unsigned n = 0;
    while (__atomic_load_n(&g_es_done, __ATOMIC_ACQUIRE) != g_es_req) {
        sceKernelDelayThread(50);
        if (++n == 2000u) OLOG("[fail] SORT EARLY: the region thread has not ended the sort after 100 ms; still waiting\n");
    }
    g_es_c0_n++; g_es_c0_us += (uint32_t)(sceKernelGetProcessTimeWide() - t0);
}
static int rg_entry(SceSize args, void *argp)
{
    (void)args; (void)argp;
    uint32_t fp_start;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fp_start));
    xk_foreign_register();                        /* guest code, no fibers: a present inside the passes must not yield (xk_yield) */
    {   /* r266: xd3d.c notes D3D calls from other threads while this one runs a region (the OWN CORE flicker race) */
        extern uint32_t xd3d_rg_tp __attribute__((weak));
        if (&xd3d_rg_tp) xd3d_rg_tp = xk_host_tp();
    }
    for (;;) {
        if (sceKernelWaitSema(g_rg_go, 1, NULL) < 0) { sceKernelDelayThread(1000); continue; }
        rg_float_mode(fp_start);                  /* r300 */
        const uint32_t rg_seen = __atomic_load_n(&g_rg_posted, __ATOMIC_ACQUIRE);   /* M4-14: read BEFORE the sort's: a region seen here
                                                   * has its sort visible below, however long this thread stands still between */
        if (es_pending()) { ++g_es_taken_req; es_run(); continue; }   /* what is posted (es_run's note) */
        const uint32_t ec_seen = __atomic_load_n(&g_ec_req, __ATOMIC_ACQUIRE);
        if (ec_seen != g_ec_taken_req) { g_ec_taken_req = ec_seen; ec_run(); continue; }   /* (an older copy's request has nothing left) */
        if (rg_seen == g_rg_taken) continue;      /* (posted since: its own wake is still to come) */
        ++g_rg_taken;
        if (g_es_prep_lo) {                       /* M4-14: this region's sort was early; did it outlast prepare? */
            const int32_t late = (int32_t)(g_es_end_lo - g_es_prep_lo);
            g_es_prep_lo = 0u;
            if (late > 0) {
                __atomic_add_fetch(&g_es_late_n, 1u, __ATOMIC_RELAXED); __atomic_add_fetch(&g_es_late_us, (uint32_t)late, __ATOMIC_RELAXED);
                if ((uint32_t)late > __atomic_load_n(&g_es_late_worst, __ATOMIC_RELAXED)) __atomic_store_n(&g_es_late_worst, (uint32_t)late, __ATOMIC_RELAXED);
            }
        }
        region_rt((void *)g_rg_cur);
        __atomic_store_n(&dpl_render_rg_busy, 0, __ATOMIC_RELEASE);
        __atomic_add_fetch(&g_rg_finished, 1u, __ATOMIC_RELEASE);
        sceKernelSignalSema(g_rg_done, 1);
    }
    return 0;
}
static int rg_start(void)
{
    if (dpl_render_rg_tid > 0) return 1;
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c */
    if (g_rg_go < 0) g_rg_go = sceKernelCreateSema("dpl_rg_go", 0, 0, 8, NULL);   /* M4-14: room for every wake (es_run's note) */
    if (g_rg_done < 0) g_rg_done = sceKernelCreateSema("dpl_rg_done", 0, 0, 0x7FFFFFFF, NULL);
    /* 1 MB of stack, as the render thread's that ran the region before */
    SceUID t = dpl_cores_create ? dpl_cores_create("dpl_region", rg_entry, 0x10000100, 1024 * 1024, 6 /* DPL_ROLE_REGION */)
                                : sceKernelCreateThread("dpl_region", rg_entry, 0x10000100, 1024 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (g_rg_go < 0 || g_rg_done < 0 || t < 0) {
        OLOG("[fail] the region thread: sema %08X / %08X, thread %08X - mode 3 not available\n", (unsigned)g_rg_go, (unsigned)g_rg_done, (unsigned)t);
        return 0;
    }
    int r = sceKernelStartThread(t, 0, NULL);
    if (r < 0) { OLOG("[fail] the region thread: start 0x%08X\n", (unsigned)r); sceKernelDeleteThread(t); return 0; }
    dpl_render_rg_tid = t;
    { extern void dpl_jobs_thread(int, SceUID, int) __attribute__((weak));   /* r338 dpl_jobs.c: REGION PRIORITY */
      if (dpl_jobs_thread) dpl_jobs_thread(2 /* DPL_JOBP_REGION */, t, 0); }
    extern int dpl_cores_role_core(int role) __attribute__((weak));
    OLOG("the region thread: %08X on core %d\n", (unsigned)t, dpl_cores_role_core ? dpl_cores_role_core(6) : -1);
    return 1;
}
static void rg_wait(uint32_t seq)
{
    extern int dpl_job_spin_join __attribute__((weak));   /* r338 dpl_jobs.c: JOB JOIN SPIN - the join's last microseconds spun */
    if (&dpl_job_spin_join && dpl_job_spin_join > 0 && (int32_t)(__atomic_load_n(&g_rg_finished, __ATOMIC_ACQUIRE) - seq) < 0) {
        const uint64_t end = sceKernelGetProcessTimeWide() + (uint64_t)dpl_job_spin_join;
        do for (int i = 0; i < 64 && (int32_t)(__atomic_load_n(&g_rg_finished, __ATOMIC_ACQUIRE) - seq) < 0; ++i) __asm__ volatile("yield" ::: "memory");
        while ((int32_t)(__atomic_load_n(&g_rg_finished, __ATOMIC_ACQUIRE) - seq) < 0 && sceKernelGetProcessTimeWide() < end);
    }
    while ((int32_t)(__atomic_load_n(&g_rg_finished, __ATOMIC_ACQUIRE) - seq) < 0) {
        SceUInt to = 100000;
        sceKernelWaitSema(g_rg_done, 1, &to);
    }
}
static uint32_t rg_post(const dpl_rt_packet_t *p)
{
    g_rg_cur = p;                                /* the prepared packet itself (the semaphore orders it before the region) */
    __atomic_store_n(&dpl_render_rg_busy, 1, __ATOMIC_RELEASE);
    uint32_t seq = __atomic_add_fetch(&g_rg_posted, 1u, __ATOMIC_RELEASE);   /* (M4-14: the thread reads it, any wake) */
    sceKernelSignalSema(g_rg_go, 1);
    return seq;
}
/* The overlap watch (xv_x86rt.c xv_overlap_*): from a hand-off to its join, the game thread's clock reads and kernel
 * imports, reported - the device shows the car drawn against a newer camera only while the passes overlap the rest of
 * the frame (SYNC TEST: none), and the harness, whose clock does not move with the work, sees no data race. */
extern volatile int xv_overlap_watch;            /* xv_x86rt.c */
static SceUID g_game_tid;
static unsigned g_ov_clock, g_ov_clock_period, g_ov_kernel;
void xv_overlap_time(void)
{
    if (sceKernelGetThreadId() != g_game_tid) return;
    g_ov_clock++; g_ov_clock_period++;
}
void xv_overlap_kernel(xctx *c, uint32_t target)
{
    static struct { uint32_t t, ret; } seen[64]; static unsigned ns;
    const uint32_t ret = X_M32(c->r[4]);
    g_ov_kernel++;
    for (unsigned i = 0; i < ns; ++i) if (seen[i].t == target && seen[i].ret == ret) return;
    if (ns < 64) {
        seen[ns].t = target; seen[ns].ret = ret; ns++;
        OLOG("[overlap] the game thread called kernel import %04X (returning to %08X) while the passes ran; clock reads so far %u\n",
             target & 0xFFFFu, ret, g_ov_clock);
    }
}
static void post_after_now(void);
static void wait_last_x(unsigned why)            /* the last region handed off, wherever it runs */
{
    if (g_after_pending_any()) post_after_now();  /* the order test's region never posted (no join came): now */
    if (g_last_rg_seq) rg_wait(g_last_rg_seq);
    if (g_last_seq) dpl_render_wait_region(g_last_seq);
    xv_overlap_watch = 0;
    if (__builtin_expect(g_s_open != 0, 0) && s_mine()) s_close(why);   /* B3: S's deferred calls, right after the wait */
}
#define wait_last() wait_last_x(S_C_OTHER)
/* R428 (E4): the guard's waits (dpl_offload_rg_join, below) for the 5 s line's "region guard": a count, the time and the
 * worst wait in each 5 s, by caller - xd3d.c's D3D state calls (rgx_note: "a D3D state call ..."), the renderer's ring
 * records (rq_begin: "a ring record ..."), any other - and how many of them waited on the tick thread. The clock is read
 * only around the wait, so a frame without a join pays nothing; the game thread and the tick thread may both be here at
 * once (atomics). Statistics only: the wait is as before. */
enum { RGJ_D3D, RGJ_RING, RGJ_OTHER, RGJ_KINDS };
static uint32_t g_rgj_n[RGJ_KINDS], g_rgj_us[RGJ_KINDS], g_rgj_worst[RGJ_KINDS], g_rgj_aux;
static uint64_t g_rgj_cum_us;                    /* R443 (port, 11-15): the same waits' us, never reset (HITCH LOG; atomics) */
static void rgj_note(const char *why, uint32_t us)
{
    const unsigned k = !why ? RGJ_OTHER : !strncmp(why, "a D3D", 5) ? RGJ_D3D : !strncmp(why, "a ring", 6) ? RGJ_RING : RGJ_OTHER;
    __atomic_add_fetch(&g_rgj_n[k], 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_rgj_us[k], us, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_rgj_cum_us, (uint64_t)us, __ATOMIC_RELAXED);   /* R443 (port, 11-15): HITCH LOG's running total */
    uint32_t w = __atomic_load_n(&g_rgj_worst[k], __ATOMIC_RELAXED);
    while (us > w && !__atomic_compare_exchange_n(&g_rgj_worst[k], &w, us, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (xk_on_aux()) __atomic_add_fetch(&g_rgj_aux, 1u, __ATOMIC_RELAXED);
}
/* the renderer's guard (rq_begin, another thread's ring record while the region runs): wait for it, and say so */
void dpl_offload_rg_join(const char *why)
{
    if (__builtin_expect(g_s_open != 0, 0) && s_mine()) {  /* B3: a ring record from S - join, replay, then the record */
        s_early(S_C_RING, why, xk_cur ? X_M32(xk_cur->ctx.r[4]) : 0u);
        if (g_s_open == 1) {
            const uint64_t t0 = sceKernelGetProcessTimeWide();
            rg_wait(g_last_rg_seq); xv_overlap_watch = 0;
            g_s_early_us += (uint32_t)(sceKernelGetProcessTimeWide() - t0);
        }
        s_close(S_C_RING);
        return;
    }
    if (!dpl_render_rg_busy) return;              /* (rq_begin's s_watch: another thread, no region running) */
    if (g_rg_guard_joins++ < 8) OLOG("[fail] %s while the region thread runs: waiting for it (guest return %08X)\n", why,
                                     xk_cur ? X_M32(xk_cur->ctx.r[4]) : 0u);
    const uint64_t t0 = sceKernelGetProcessTimeWide();   /* R428 (E4): the wait itself, timed (rgj_note, above) */
    if (__builtin_expect(&dpl_thrinfo && dpl_thrinfo, 0) && g_last_rg_seq)   /* REGION SLACK probe: this region bound here */
        __atomic_store_n(&g_sl_bound_seq, g_last_rg_seq, __ATOMIC_RELAXED);
    rg_wait(g_last_rg_seq);
    rgj_note(why, (uint32_t)(sceKernelGetProcessTimeWide() - t0));
}
/* B3: xd3d.c, a D3D call from S other than the deferred and exempt ones - join (B3), replay, then it runs */
void dpl_offload_s_d3d(const char *name, uint32_t ret)
{
    s_early(S_C_D3D, name, ret);
    if (g_s_open == 1) {
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        rg_wait(g_last_rg_seq); xv_overlap_watch = 0;
        g_s_early_us += (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    }
    s_close(S_C_D3D);
}
/* v2 (P-1): xk_os_fiber_switch (vita/xk_os_vita_dpl.c), on the fiber giving the baton away, while the window is open (its
 * test: xd3d_s_hot.window): S's fiber leaving closes it here - join (B3), replay on S's own thread - before any other guest
 * fiber runs. 0 hand-overs a frame while driving (R425 / R426 dpl.log, "core 0: 7 guest threads, 0 hand-overs"). */
void dpl_offload_s_leave(void)
{
    if (!g_s_open || !s_mine()) return;
    const int shown = g_s_logged < 8;            /* s_early prints its line while the budget lasts */
    const uint32_t ret = xk_cur ? X_M32(xk_cur->ctx.r[4]) : 0u;
    s_early(S_C_FIBER, "the baton leaving S's fiber (xk_os_fiber_switch)", ret);
    /* port R432 (review 2 L2; R432 review: ADD the mark, keep [esp]): [esp] is the call site on a kernel wait (KeWait, Sleep,
     * a critical section: the import's return address) but not on a preempt (xv_preempt -> xk_yield: a local or a pushed
     * register at the back-edge). xv_cur_fn names a function only in XV_PROF_THREADS builds (slot 0 = S's thread); in release
     * it is the one shared global: 0 or an HLE / row mark, possibly core 2's draw rows' */
    if (shown) OLOG("B3%s: the fiber close from %08X: mark xv_cur_fn %08X (that [esp] is a return address on a kernel wait, not on a preempt)\n",
                    g_s_open == 2 ? " VERIFY" : "", ret, s_cur_fn());
    if (g_s_open == 1) {
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        rg_wait(g_last_rg_seq); xv_overlap_watch = 0;
        g_s_early_us += (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    }
    s_close(S_C_FIBER);
}

/* the menu (game thread, at the frame boundary; no region is in flight then in modes 0 and 1, and modes 2 and 3 have
 * waited for their last one in dpl_offload_handoff before the boundary runs) */
static const char *const k_mode_nm[4] = { "game thread", "render thread, synchronous", "render thread, overlapped",
                                          "own core, overlapped (the render thread draws behind)" };
void dpl_offload_set_mode(int want)
{
    int m = want < 0 ? 0 : want > 3 ? 3 : want;
    if (m && !dpl_offload_available()) m = 0;
    if (m >= 2 && !overlap_available()) m = 1;
    if (m && !ctx_create()) m = 0;
    if (m == 3 && !rg_start()) m = 2;
    if (m == g_mode) return;
    if (g_mode >= 2 && dpl_offload_publish && dpl_rt_ctx) {   /* leaving the overlap: the last region's results */
        wait_last();
        dpl_offload_publish(xk_cur ? &xk_cur->ctx : dpl_rt_ctx);
    }
    OLOG("draw passes: %s -> %s\n", k_mode_nm[g_mode], k_mode_nm[m]);
    g_mode = m;
    if (&dpl_offload_on) dpl_offload_on = m != 0;
}
int dpl_offload_mode(void) { return g_mode; }

uint32_t dpl_offload_galloc(uint32_t bytes, uint32_t align)
{
    uint32_t a = xk_mem_alloc_high(bytes, align ? align : 16u);
    if (!a) OLOG("[fail] no guest memory for %u bytes (align %u)\n", bytes, align);
    return a;
}

/* R450 (port, 11-17): N14 MATRICES ON RENDER THREAD's pass counter (decomp dpl_material_n14_hle.c dpl_n14_pass; spec v2
 * section 5), bumped at every pass start the port runs: region_rt - the region thread (mode 3, rg_entry) and the render
 * thread's exec_region (modes 1 / 2, region_rt_ptr) - and run_inline_x (core 0: off, menus, the hold, a failed prepare, no
 * render thread). One writer at a time, ordered by the joins: a relaxed load and store. N14's detectors read it only
 * (late / foreign); mode 0's later frames run the lift's passes (dpl_lod_offload_hle.c xv_hle_DplFrameDraw, offload off) on
 * core 0's one context, where a mark's writer is the committer (no detector runs). */
static void n14_pass_start(void) { __atomic_store_n(&dpl_n14_pass, __atomic_load_n(&dpl_n14_pass, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED); }
void dpl_offload_freeze_state(uint32_t out[6])    /* FREEZE REPORT (port, 12-24; dpl_freeze.inc), the log thread: counters only */
{
    out[0] = __atomic_load_n(&g_rg_posted, __ATOMIC_RELAXED); out[1] = __atomic_load_n(&g_rg_finished, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&g_es_req, __ATOMIC_RELAXED); out[3] = __atomic_load_n(&g_es_done, __ATOMIC_RELAXED);
    out[4] = __atomic_load_n(&g_ec_req, __ATOMIC_RELAXED); out[5] = __atomic_load_n(&g_ec_taken_req, __ATOMIC_RELAXED);
}
extern volatile int dpl_freeze_test __attribute__((weak)); void dpl_freeze_hold(int who) __attribute__((weak));   /* dpl_freeze.inc: FREEZE TEST */
static void region_rt(void *arg)                 /* the render thread, inside exec_region */
{
    xctx *c = dpl_rt_ctx;
    dpl_rt_packet = (const dpl_rt_packet_t *)arg;    /* g_pk[slot] itself: the address prepare recorded (above) */
    c->r[4] = g_rt_esp0;
    c->preempt = 20000;
    if (&dpl_freeze_test && __builtin_expect(dpl_freeze_test == 2, 0)) dpl_freeze_hold(2);
    uint64_t t0 = sceKernelGetProcessTimeWide();
    n14_pass_start();                            /* R450 N14 */
    dpl_region_run(c);
    uint32_t dt = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    __atomic_store_n(&g_rg_end_lo, (uint32_t)t0 + dt, __ATOMIC_RELAXED);   /* REGION SLACK probe: this region's end (above) */
    __atomic_add_fetch(&g_cum_region_us, dt, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_region_us_period, dt, __ATOMIC_RELAXED);
    if (c->r[4] != g_rt_esp0 && g_stack_bad++ < 4)
        OLOG("[fail] the region left esp %08X (it started at %08X)\n", c->r[4], g_rt_esp0);
}

static void region_rt_ptr(void *arg) { region_rt(*(void *const *)arg); }   /* the render ring's record: the packet's address */

/* P2 (11-10): FRAMES WITHOUT A PREPARE (dpl_lod_offload_hle.c): a frame whose traversal built in the live arena block without a
 * prepare - these inline frames (off, menus, the hold, a failed prepare) and mode 1 below - tells the decomp how much of it it
 * used, after its passes; the next prepare copies that much */
extern void dpl_offload_noprep(xctx *c) __attribute__((weak));
static void run_inline_x(xctx *c, int record)   /* the passes here after all, as the frame driver would have run them;
                                                 * record 0: the frame already prepared or recorded (R419) */
{
    uint32_t on = &dpl_offload_on ? dpl_offload_on : 0;
    if (&dpl_offload_on) dpl_offload_on = 0;
    es_wait();                                   /* M4-14: an early sort of this list ends first (a failed prepare) */
    if (dpl_offload_copy_stop) dpl_offload_copy_stop();   /* M4-14: and an early copy is dropped */
    n14_pass_start();                            /* R450 N14 */
    dpl_region_run(c);
    if (record && dpl_offload_noprep) dpl_offload_noprep(c);
    if (&dpl_offload_on) dpl_offload_on = on && g_mode != 0;
    g_inline++;
}
static void run_inline(xctx *c) { run_inline_x(c, 1); }

static uint64_t g_prep_us;                       /* publish + prepare on the game thread (the staging copies' cost) */
static uint64_t g_pub_us;                        /* r360: its publish half (the rest is the prepare) */
extern uint32_t dpl_offload_staging __attribute__((weak)), dpl_offload_up_full __attribute__((weak)),
                dpl_offload_up_bytes __attribute__((weak));   /* the decomp's UP staging copies (dpl_lod_offload_hle.c) */
static unsigned g_views_hi;                      /* the most views 4-15 set at a hand-off since the last line (V) */
/* The order test (the menu's DEBUG 'OFFLOAD: DRAW AFTER THE FRAME', mode 3 only): the hand-off prepares as usual but the
 * region is posted only at DplRenderFire's join, after the rest of the render frame (traversal N+1), and waited for
 * there - the two then run one after the other in the overlap's order, as the harness's early mode runs them. The car
 * drawn against a newer camera then: the order (something the rest of the frame writes); not then: the two running at
 * the same time. */
int dpl_offload_after_frame = 0;
static const dpl_rt_packet_t *g_after_pp;        /* the held packet (g_pk[slot]: not copied, see g_pk) */
static int g_after_pending;
static int g_after_pending_any(void) { return g_after_pending; }
/* With the order test, the coordinator's check (2): what prepare made for the region - the four view snapshots and the
 * used part of the record arena block - copied at the hand-off and compared just before the region is posted. A
 * difference is a device-side writer between prepare and the region (the harness has none): logged as [fail] with
 * the first changed dwords. */
#define AF_SNAP 0x520u
#define AF_ARENA_MAX 0x100000u
static uint32_t *g_af_copy, g_af_base, g_af_used, g_af_snap[4];
static unsigned g_af_frames, g_af_diff_frames;
static void af_capture(const dpl_rt_packet_t *p, uint32_t base, uint32_t used)
{
    if (!g_af_copy) g_af_copy = (uint32_t *)malloc(4u * AF_SNAP + AF_ARENA_MAX);
    if (!g_af_copy) return;
    if (used > AF_ARENA_MAX) used = AF_ARENA_MAX;
    g_af_base = base; g_af_used = used & ~3u;
    for (unsigned k = 0; k < 4; ++k) {
        g_af_snap[k] = p->view_snap[k];
        for (uint32_t o = 0; o < AF_SNAP; o += 4u) g_af_copy[(k * AF_SNAP + o) / 4u] = g_af_snap[k] ? X_M32(g_af_snap[k] + o) : 0u;
    }
    for (uint32_t o = 0; o < g_af_used; o += 4u) g_af_copy[(4u * AF_SNAP + o) / 4u] = X_M32(base + o);
}
static void af_compare(void)
{
    if (!g_af_copy) return;
    unsigned nd = 0; g_af_frames++;
    for (unsigned k = 0; k < 4; ++k)
        for (uint32_t o = 0; g_af_snap[k] && o < AF_SNAP; o += 4u) {
            uint32_t was = g_af_copy[(k * AF_SNAP + o) / 4u], now = X_M32(g_af_snap[k] + o);
            if (was != now && nd++ < 12 && g_af_diff_frames < 6)
                OLOG("[fail] order test frame %u: view snapshot %u +%03X changed %08X -> %08X between prepare and the region\n",
                     g_af_frames, k, o, was, now);
        }
    for (uint32_t o = 0; o < g_af_used; o += 4u) {
        uint32_t was = g_af_copy[(4u * AF_SNAP + o) / 4u], now = X_M32(g_af_base + o);
        if (was != now && nd++ < 24 && g_af_diff_frames < 6)
            OLOG("[fail] order test frame %u: record arena %08X (+%05X) changed %08X -> %08X between prepare and the region\n",
                 g_af_frames, g_af_base + o, o, was, now);
    }
    if (nd) { g_af_diff_frames++; if (g_af_diff_frames <= 20) OLOG("order test frame %u: %u dwords changed between prepare and the region\n", g_af_frames, nd); }
    else if (g_af_frames <= 3 || (g_af_frames & 63u) == 0)
        OLOG("order test frame %u: snapshots and %u bytes of records unchanged between prepare and the region (%u frames with changes so far)\n",
             g_af_frames, g_af_used, g_af_diff_frames);
}
static void post_after_now(void) { af_compare(); g_after_pending = 0; g_last_rg_seq = rg_post(g_after_pp); }
/* The position bisect (the coordinator's hook in DplRenderFrameTimed, 0x248EE0: dpl_offload_post_pos = 0 after 0x24C390,
 * K = after the slot loop's K-th iteration): with the order test, the deferred region is posted there and waited for,
 * so the rest of the render frame after that point runs after it - the first position where the car comes closer
 * names the slot whose traversal changes what the region draws. The join (dpl_offload_join) then has nothing pending. */
static void join_at(unsigned k);
#define join_now() join_at(4u)          /* r285: the order test's joins (kind 4) */
/* r211: the post points inside slot 3's traversal (200..224, dpl_slot3split_hle.c) are scene functions that may also run
 * for other views, so each post records the slot whose vcall +0xC4 was running (dpl_offload_cur_slot, -1 none): counted
 * per slot for the 5 s line and the last one shown on the frame-rate line (@slot) - a post in slot 0..2 is misleading */
extern int dpl_offload_cur_slot __attribute__((weak));
extern int dpl_offload_post_pos __attribute__((weak));       /* dpl_frame_hle.c: the position (the menu's choice) */
static unsigned g_post_by_slot[17];               /* [slot + 1], slot -1..15, since the last 5 s line */
static int g_post_slot_last = -2;                 /* -2: no post yet */
void dpl_offload_post_now(xctx *c)
{
    (void)c;
    if (!g_after_pending) return;
    {
        int s = &dpl_offload_cur_slot ? dpl_offload_cur_slot : -1;
        if (s < -1 || s > 15) s = -1;
        ++g_post_by_slot[s + 1]; g_post_slot_last = s;
    }
    post_after_now();
    join_now();
}
extern uint32_t dpl_offload_snap_fail __attribute__((weak));   /* dpl_lod_offload_hle.c: views 4-15 left live (F) */
void dpl_offload_handoff(xctx *c)                /* the game thread, from the frame driver after the sort */
{
    if (!dpl_region_run) return;
    if (g_mode >= 2) {                           /* the region before this one: done before its buffers are reused */
        uint64_t w0 = sceKernelGetProcessTimeWide();
        const int s_was = g_s_open;                  /* B3: S ran beside region N-1; this wait is the join */
        if (s_was) g_s_us += (uint32_t)(w0 - g_s_t0);
        wait_last_x(S_C_HANDOFF);                    /* (replays S's SetViewport / Clear before the game side) */
        { uint64_t d = sceKernelGetProcessTimeWide() - w0; g_wait_us += d; g_cum_wait_us += d; if (s_was) g_s_wait_us += (uint32_t)d; }
    }
    dpl_present_game_side();                     /* the frame boundary's game-thread part (menu, rtrig, pokes) */
    {   /* for the frame-rate line (V): how many of the renderer's views 4-15 ([0x39FC34 + 0x44 + 4k]; prepare snapshots
         * 0-3, and 4-15 only with OFFLOAD: SAVE ALL 16 VIEWS) are set this frame - the most in the last second */
        unsigned nv = 0;
        for (uint32_t k = 4; k < 16; ++k) nv += X_M32(0x39FC78u + 4u * k) != 0u;
        if (nv > g_views_hi) g_views_hi = nv;
        g_views_last = nv;                           /* B3's VIEWS refusal */
    }
    if (!g_mode || !dpl_rt_ctx) { SNAP_HPRE(3u); run_inline(c); return; }   /* switched off just now */
    /* menus (the menu's DRAW PASSES IN MENUS = GAME CORE; the default is AS SET ABOVE since 12-18, BA295): a front-end or
     * pause-menu frame - the renderer's class for this frame, decided at the last present (the region before is done: waited
     * above) - runs its passes here. Once the hand-off's copies (publish + prepare) cost ~39 ms a frame on the device and the
     * pause menu fell from ~26 to ~20 fps with the passes off core 0; on R469 (12-18) the copies cost ~0.2 ms a frame, the pause
     * menu stays at its 30 cap with the passes on the region core, and the auto shop (a menu frame, state 0x97) goes from 12.0
     * to ~20 fps with a car on show. Leaving the overlap for such a frame publishes the last region's results, as the menu's
     * switch does (dpl_offload_set_mode). */
    /* the hold (dpl_offload_hold_inline): a level change the port's menu started (ERA, MISSION JUMP) runs its next frames'
     * passes here too - with FRAME AND TICKS the region overlaps the ticks, and the ticks that process "levelswitch" unload
     * the level the region still draws (r222 on the device: MISSION JUMP, the region in DplDrawPrimitive reading through a
     * freed pointer; FRAME ONLY, which joins before the ticks, never showed it) */
    const int held = g_hold_inline > 0;
    if (held) g_hold_inline--;
    if (held || (dpl_offload_menus_inline && dpl_render_get(DPL_RS_FRAME) != 0)) {
        SNAP_HPRE(held ? 1u : 2u);
        if (g_mode >= 2 && !g_menu_inline && dpl_offload_publish) dpl_offload_publish(c);
        g_menu_inline = 1; g_menu_frames++;
        run_inline(c);
        return;
    }
    g_menu_inline = 0;
    SNAP_HPRE(g_mode >= 2 ? 0u : 3u);            /* r418: before publish + prepare (mode 1: neither) */
    dpl_rt_ctx->fcw = c->fcw; dpl_rt_ctx->fsw = c->fsw;       /* the game thread's x87 control state (nothing runs on it now) */
    /* this slot's packet (g_pk: the region gets this very packet; the last region is done, waited above) */
    dpl_rt_packet_t *const pp = g_mode >= 2 ? &g_pk[g_slot & 1] : &g_pk_sync;
    memset(pp, 0, sizeof *pp);
    pp->frame = ++g_frames;
    const uint32_t af_base = X_M32(0x3E5080u), af_used = X_M32(0x3E5088u);   /* the order test: this frame's record block */
    if (g_mode >= 2) {
        uint64_t q0 = sceKernelGetProcessTimeWide();
        const int es = g_mode == 3 && !dpl_offload_after_frame && es_post();   /* M4-14 SORT EARLY: after the frame boundary's part (the
                                                  * menu, a snapshot), region N-1 done (waited above); not for the order test */
        dpl_offload_publish(c);                  /* the region before: its results, before this frame's traversal */
        g_pub_us += sceKernelGetProcessTimeWide() - q0;
        dpl_offload_prepare(c, pp, g_slot);      /* this frame's inputs (with the staging copies); the next traversal builds into the other slot */
        { uint64_t d = sceKernelGetProcessTimeWide() - q0; g_prep_us += d; g_cum_prep_us += d;
          g_es_prep_lo = es ? (uint32_t)(q0 + d) | 1u : 0u; }   /* M4-14: read by the region after its post */
        if (&dpl_offload_ec_bad && &dpl_offload_ec_bad_at && &dpl_offload_ec_bad_was && &dpl_offload_ec_bad_is) {   /* M4-14 EARLY COPY: VERIFY */
            static uint32_t last; static unsigned told;
            if (dpl_offload_ec_bad != last && told++ < 20u)
                OLOG("[fail] EARLY COPY VERIFY: %u words written below the noted count since the copy, the first at %08X: copied %08X, now %08X; the part was copied again\n",
                     dpl_offload_ec_bad - last, dpl_offload_ec_bad_at, dpl_offload_ec_bad_was, dpl_offload_ec_bad_is);
            last = dpl_offload_ec_bad;
        }
        if (!dpl_offload_prepared_ok) { run_inline(c); return; }   /* it could not (the buffer tables not made yet, memory) */
        g_slot ^= 1;
    } else if (dpl_offload_noprep) dpl_offload_noprep(c);   /* (P2 11-10) mode 1: no prepare, the live block (above) */
    g_game_tid = sceKernelGetThreadId();
    if (g_mode == 3) {                           /* the region thread records; the render thread draws behind it */
        g_handoffs++; g_cum_frames++;
        if (dpl_offload_after_frame) {           /* the order test (below): posted after the rest of the frame */
            g_after_pp = pp; g_after_pending = 1;
            af_capture(pp, af_base, af_used);
            return;
        }
        g_last_rg_seq = rg_post(pp);
        xv_overlap_watch = 1;
        return;
    }
    /* the render ring carries the packet's address, not a copy (g_pk) */
    uint32_t seq = dpl_render_post_region(region_rt_ptr, &pp, (uint32_t)sizeof pp);
    if (!seq) { run_inline_x(c, 0); return; }   /* (R419: prepared in mode 2, recorded in mode 1 above) */
    g_last_seq = seq;
    g_handoffs++; g_cum_frames++;
    if (g_mode == 2) xv_overlap_watch = 1;
    if (g_mode == 1) {
        uint64_t w0 = sceKernelGetProcessTimeWide();
        dpl_render_wait_region(seq);
        { uint64_t d = sceKernelGetProcessTimeWide() - w0; g_sync_us += d; g_cum_wait_us += d; }
    }
}

/* The early join (the coordinator's row DplRenderFire 0x1DFEA0, after its call into the render frame 0x248EE0):
 * with dpl_offload_join_early (the menu's OVERLAP WINDOW: FRAME ONLY) the game thread waits here for the region it
 * handed off in this frame, before the scheduler runs the next ticks - the region then overlaps only the rest of
 * the render frame (the traversal for the next frame, the present predicate), not the physics, vehicles, LOD and
 * time of day the ticks change (the r173 glitches). 0: the region may run on until the next frame's hand-off. */
int dpl_offload_join_early = 0;                  /* r218: FRAME AND TICKS by default (the menu's OVERLAP WINDOW) */
static uint64_t g_join_us;
/* r285: the same waits by where they happen - 0 the frame start (FRAME AND TICKS), 1 the early join (FRAME ONLY),
 * 2 a tick batch start (tick_pre_begin), 3 the tick guard, 4 the order test - for the 5 s line (the coordinator: when the
 * region starts to show at the frame start with the tick off) */
static uint64_t g_join_k_us[5];
static uint64_t g_cum_join_fs_us;                /* R443 (port, 11-15): kind 0 (the frame start) again, never reset (HITCH LOG) */
static int g_have_frame_start;                   /* the row calls dpl_offload_frame_start (below): FRAME AND TICKS can join there */
/* REGION SLACK probe (above): one frame start's reading, core 0 only. idle: region N-1 had ended before w0 (its end is stored
 * before g_rg_finished's release, read after join_at_x's acquire load, both before w0); else this start joined it */
static void slack_note(int idle, uint32_t s, uint32_t seq)
{
    g_sl_n++;
    if (!idle) { g_sl_joined++; g_sl_lt1++; g_sl_lt3++; return; }
    if (__atomic_load_n(&g_sl_bound_seq, __ATOMIC_RELAXED) == seq) { g_sl_early++; g_sl_lt1++; g_sl_lt3++; return; }   /* F7 */
    if (s > 200000u) { g_sl_stale++; return; }   /* no region in the last 200 ms (menus, the hold, a load): no frame's slack */
    g_sl_us += s;
    if (s < 1000u) g_sl_lt1++;
    if (s < 3000u) g_sl_lt3++;
}
static void join_at_x(unsigned k, unsigned why)
{
    uint32_t sl_seq = 0u, sl_end = 0u;           /* REGION SLACK probe: THREAD DETAIL only (off: the switch's test) */
    int sl_idle = 0;
    if (__builtin_expect(&dpl_thrinfo && dpl_thrinfo, 0) && g_mode == 3 && g_last_rg_seq && !g_s_open) {   /* (g_last_rg_seq outlives a mode change) */
        sl_idle = (int32_t)(__atomic_load_n(&g_rg_finished, __ATOMIC_ACQUIRE) - g_last_rg_seq) >= 0;
        if (k == 0u) { sl_seq = g_last_rg_seq; if (sl_idle) sl_end = __atomic_load_n(&g_rg_end_lo, __ATOMIC_RELAXED); }
        else if (!sl_idle) __atomic_store_n(&g_sl_bound_seq, g_last_rg_seq, __ATOMIC_RELAXED);   /* kinds 1-4 waited for it */
    }
    uint64_t w0 = sceKernelGetProcessTimeWide();
    const int s_in = __builtin_expect(g_s_open != 0, 0) && s_mine();   /* B3: a join inside S, named by where (LC-3) */
    if (s_in) {
        static const char *const kn[5] = { "join_at(0) the frame start", "join_at(1) the early join", "join_at(2) a tick batch start",
                                           "join_at(3) the tick guard", "join_at(4) the order test" };
        s_early(why, why == S_C_FRAMEEND ? "the early join point (a frame with no hand-off)" : kn[k < 5u ? k : 4u], xk_cur ? X_M32(xk_cur->ctx.r[4]) : k);
    }
    wait_last_x(why);
    if (s_in) g_s_early_us += (uint32_t)(sceKernelGetProcessTimeWide() - w0);   /* (also in g_join_k_us, as today) */
    { uint64_t d = sceKernelGetProcessTimeWide() - w0; g_join_us += d; g_cum_join_us += d; g_join_k_us[k < 5u ? k : 4u] += d;
      if (!k) g_cum_join_fs_us += d; }           /* R443 (port, 11-15): HITCH LOG */
    if (sl_seq) slack_note(sl_idle, (uint32_t)w0 - sl_end, sl_seq);   /* REGION SLACK probe */
}
static void join_at(unsigned k) { join_at_x(k, S_C_JOIN); }
/* R443 (port, 11-15): HITCH LOG (dpl_hitch.c), at each frame start on core 0: the running totals above, never reset - the
 * joins, the hand-off's waits and copies (core 0's), the region guard's waits (atomics: the tick thread may add) and the
 * regions' time on their thread (atomics). Read only: nothing here changes. */
void dpl_offload_hitch_totals(dpl_hitch_offload_t *o)
{
    o->fs_join_us = g_cum_join_fs_us; o->join_us = g_cum_join_us; o->handoff_wait_us = g_cum_wait_us; o->prep_us = g_cum_prep_us;
    o->rgj_us = __atomic_load_n(&g_rgj_cum_us, __ATOMIC_RELAXED);
    o->region_us = __atomic_load_n(&g_cum_region_us, __ATOMIC_RELAXED);
    o->mode = (uint32_t)g_mode;
}
void dpl_offload_join(xctx *c)
{
    (void)c;
    if (dpl_offload_copy_stop) dpl_offload_copy_stop();   /* M4-14 EARLY COPY: a frame with no hand-off (0xC03D0) leaves it open, and the
                                                  * ticks that follow may free the block it writes (a level change). After a hand-off: one load */
    if (__builtin_expect(g_s_open != 0, 0)) join_at_x(1u, S_C_FRAMEEND);   /* B3: no hand-off this frame (0xC03D0) */
    if (g_after_pending) {                       /* the order test: the region now, the rest of the frame done */
        post_after_now();
        join_now();
        return;
    }
    if (g_mode < 2) return;
    /* FRAME ONLY joins here; so does mode 3 with FRAME AND TICKS while there is no frame-start join (the next frame's
     * first D3D calls - SetViewport, Clear - must not run beside the region thread's records) */
    if (dpl_offload_join_early || (g_mode == 3 && !g_have_frame_start)) join_at(1u);
}
/* FRAME AND TICKS (the coordinator's DplRenderFire, before its call into the render frame 0x248EE0): the region
 * overlapped the scheduler's ticks; the next frame's start (its SetViewport / Clear, 0x248F4C / 0x24C1DA) waits for it */
/* The tick guard (r225; the coordinator's rows DplClockFire 0x1B01B0 / DplStateStep 0x1DBE80, dpl_tickguard_hle.c): with
 * the passes off core 0 the region can overlap the scheduler's ticks (FRAME AND TICKS), and a level change in them - the
 * levelswitch, the reload, a mission's load - frees what the region draws (r222: MISSION JUMP). The rows call this first,
 * when the game's state machines are not all in their race states or a transition is pending: the region in flight is
 * joined (and the order test's held one posted first). On the context running the tick - core 0, or the tick thread in
 * TICK THREAD SYNC TEST - so no guest memory and no c. Set at every frame start while a mode >= 2 is on. */
extern void (*dpl_tick_guard)(xctx *c, uint32_t why) __attribute__((weak));
extern uint32_t dpl_tick_guard_calls __attribute__((weak));
static unsigned g_tg_joins; static uint32_t g_tg_why;
extern volatile int dpl_tick_on_frame __attribute__((weak));   /* the coordinator's mode 2: core 0 is in a frame */
/* r311: another job beside the ticks to join at the same points (dpl_m7.c: the AI one tick late, while AI ONE TICK LATE
 * is on): set by its owner, called first, on core 0 */
void (*dpl_tick_guard_extra)(void);
/* r3xx (recchain tick2w): the second one - dpl/dpl_tick2w_port.c, the physics job one tick late, while PHYSICS ONE
 * TICK LATE is on: set by its owner, called after the first, on core 0 */
void (*dpl_tick_guard_extra2)(void);
static void tick_guard(xctx *c, uint32_t why)
{
    (void)c;
    if (dpl_tick_guard_extra) dpl_tick_guard_extra();
    if (dpl_tick_guard_extra2) dpl_tick_guard_extra2();
    g_tg_why |= why;
    /* TICK THREAD ON: called on the tick thread (a transition inside a batch) - the frame core 0 runs beside it reads
     * what the transition frees, so wait for that frame to end too */
    if (xk_on_aux() && &dpl_tick_on_frame)
        while (__atomic_load_n(&dpl_tick_on_frame, __ATOMIC_ACQUIRE)) sceKernelDelayThread(100);
    if (g_mode < 2) return;
    if (g_after_pending) post_after_now();
    join_at(3u);
    g_tg_joins++;
}
/* TICK THREAD ON's "DRAW PASSES FIRST" (r259): the scheduler calls dpl_tick_pre_begin (the coordinator's
 * dpl_ticksched_hle.c) on core 0 right before each batch's snapshot. With the passes off core 0 the region thread is
 * still drawing the last frame then, and its writes - the streamer's requests among them - landed in pages the batch
 * holds copies of: the merge kept the batch's copy (r257x / r258x: the world stopped streaming, conflicts climbing;
 * with the passes on core 0 it streamed, conflicts flat). Joining the region here puts the batch after the passes, the
 * original order. int dpl_tick_region_join = 1 (the menu's switch); dpl_tick_region_joins counts the joins. */
int dpl_tick_region_join = 1;
uint32_t dpl_tick_region_joins;
/* r260: the scheduler's on_join calls it first (before the batch's wait, merge and replays: the region on core 3 reads
 * the pinned vertex scratch and the arena they write), and again before dpl_snap_begin, where it finds nothing in
 * flight. Also reached from dpl_tick_on_finish: the menu's mode switch (core 0, dpl_menu_frame_ctx, after the frame
 * start's join), where nothing is in flight either. dpl_tick_region_waits counts the calls that found the region still
 * running (more than 20 us of waiting), dpl_tick_region_wait_us their time. */
uint32_t dpl_tick_region_waits;
uint64_t dpl_tick_region_wait_us;
extern void (*dpl_tick_pre_begin)(xctx *c) __attribute__((weak));
static void tick_pre_begin(xctx *c)
{
    (void)c;
    if (g_mode < 2) return;
    uint64_t w0 = sceKernelGetProcessTimeWide();
    if (g_after_pending) post_after_now();
    join_at(2u);
    dpl_tick_region_joins++;
    { uint64_t d = sceKernelGetProcessTimeWide() - w0; if (d > 20u) { dpl_tick_region_waits++; dpl_tick_region_wait_us += d; } }
}
/* r311: dpl_tick_guard_extra just set or cleared (dpl_m7.c): the guard follows now, not at the next frame start */
void dpl_offload_guard_refresh(void) { if (&dpl_tick_guard) dpl_tick_guard = g_mode >= 2 || dpl_tick_guard_extra || dpl_tick_guard_extra2 ? tick_guard : NULL; }
/* B3: why this frame start must join as today (bits S_R_*; 0: the window may open). The order is the cheap tests first. */
static unsigned s_refuse(void)
{
    unsigned r = 0;
    if (g_mode != 3 || !&xd3d_s_hot || !xd3d_s_replay) r |= S_R_MODE;
    if (!&dpl_render_s_watch) r |= S_R_WATCH;
    if (!g_last_rg_seq || (int32_t)(__atomic_load_n(&g_rg_finished, __ATOMIC_ACQUIRE) - g_last_rg_seq) >= 0) r |= S_R_IDLE;
    if (g_after_pending) r |= S_R_ORDER;
    if (&dpl_tick_mode && dpl_tick_mode != 0) r |= S_R_TICK;
    if (&dpl_m7_ai_lag && dpl_m7_ai_lag) r |= S_R_M7;
    if (&dpl_vehjob_late_open && dpl_vehjob_late_open) r |= S_R_VEHLATE;
    if (dpl_menu_frame_calls_game && dpl_menu_frame_calls_game()) r |= S_R_MENUREQ;
    if (g_hold_inline > 0 || (dpl_offload_menus_inline && dpl_render_get(DPL_RS_FRAME) != 0)) r |= S_R_MENUFRAME;   /* (racy: a heuristic) */
    if (g_views_last) r |= S_R_VIEWS;               /* views 4-15 in use at the last hand-off (cutscenes: not screened) */
    {   /* BBSCALE: S reads 0x3127B0 / B4, which region N-1's first call 0x24A1A0 stores (1.0, (float)(int32)[0x3E58FC] x
         * [0x2FCC18]); the window opens only when they already hold those values, so S reads today's pair in any order */
        float f = (float)(int32_t)X_M32(0x3E58FCu), k;
        uint32_t kb = X_M32(0x2FCC18u), fb;
        memcpy(&k, &kb, 4); f = f * k; memcpy(&fb, &f, 4);
        if (X_M32(0x3127B0u) != 0x3F800000u || X_M32(0x3127B4u) != fb) r |= S_R_BBSCALE;
    }
    return r;
}
static void s_count(unsigned why)
{
    g_s_starts++;
    if (!why) return;
    g_s_refused++;
    for (unsigned i = 0; i < S_R_KINDS; ++i) if (why & (1u << i)) g_s_why_n[i]++;
}
void dpl_offload_frame_start(xctx *c)
{
    (void)c;
    if (&dpl_tick_guard) dpl_tick_guard = g_mode >= 2 || dpl_tick_guard_extra || dpl_tick_guard_extra2 ? tick_guard : NULL;
    if (&dpl_tick_pre_begin) dpl_tick_pre_begin = g_mode >= 2 && dpl_tick_region_join ? tick_pre_begin : NULL;
    g_have_frame_start = 1;
    {   /* v2 (LC-1): each mode its own 8 early-close lines and its own "first" site. Port R432 (review 2 L3): compared at
         * every frame start (B3's mode as it applies: 0 under FRAME ONLY), so FRAME ONLY between two B3 legs resets too */
        static int last_b3;
        const int b3m = g_mode >= 2 && !dpl_offload_join_early ? dpl_offload_join_handoff : 0;
        if (b3m != last_b3) { g_s_logged = 0; g_s_first_nm = NULL; g_s_first_ret = 0; last_b3 = b3m; }
    }
    if (g_mode >= 2 && !dpl_offload_join_early) {
        const int b3 = dpl_offload_join_handoff;     /* B3 (above): 1 the window instead of the join, 2 VERIFY */
        const unsigned why = b3 ? s_refuse() : 0u;   /* VERIFY: what B3 would see, before the join */
        g_s_why_frame = why;
        if (b3) s_count(why);
        if (b3 == 1 && !why) s_open(1);
        else {
            join_at(0u);
            /* v2 (CONC-1): VERIFY opens only in frames B3 would open, or would open but for region N-1 being idle (VERIFY
             * joined it anyway) - with TICK THREAD ON, a request, a menu frame, ... it is today's frame, no window */
            if (b3 == 2 && !(why & ~(S_R_IDLE | S_R_WATCH))) {
                static int told;
                if ((why & S_R_WATCH) && !told) { told = 1; OLOG("B3 VERIFY: the renderer has no dpl_render_s_watch (the GPU line): a ring "
                                                                  "record from S cannot be seen, so VERIFY's ring count is 0 by construction; B3 refuses (watch)\n"); }
                s_open(2);
            }
        }
    }
    extern void dpl_menu_frame_start(void) __attribute__((weak));   /* dpl_menu.c: the environment options, after the ticks */
    if (dpl_menu_frame_start) dpl_menu_frame_start();
    const int calls_game = dpl_menu_frame_calls_game && dpl_menu_frame_calls_game();   /* M4-14: before the request is taken */
    extern void dpl_menu_frame_ctx(xctx *c) __attribute__((weak));  /* dpl_menu.c: requests that call the game (ERA) */
    if (dpl_menu_frame_ctx) dpl_menu_frame_ctx(c);
    extern void dpl_m7_frame_join(void) __attribute__((weak));     /* r312 (M7 v3): the AI's window ends before the frame */
    if (dpl_m7_frame_join) dpl_m7_frame_join();
    /* M4-14 EARLY COPY, last: everything above that can write the records has run. Only in a frame that will hand off as FRAME AND
     * TICKS does, with region N-1 joined above and nothing of the ticks still running on another thread */
    if (&dpl_offload_copy_early && dpl_offload_copy_early && dpl_offload_copy_early_begin && dpl_offload_copy_step) {
        extern void (*dpl_tick2_begin)(xctx *c) __attribute__((weak));   /* dpl_frame_hle.c: group G / PHYSICS ONE TICK LATE */
        extern void (*dpl_m7_tick_hook)(xctx *c) __attribute__((weak));  /* AI ONE TICK LATE */
        const int no = g_mode != 3 || dpl_offload_join_early || dpl_offload_join_handoff || g_s_open || dpl_offload_after_frame || g_after_pending || calls_game
                       || g_hold_inline > 0 || (dpl_offload_menus_inline && g_menu_inline) || (&dpl_tick_mode && dpl_tick_mode != 0)
                       || (&dpl_m7_ai_lag && dpl_m7_ai_lag) || (&dpl_tick2_begin && dpl_tick2_begin) || (&dpl_m7_tick_hook && dpl_m7_tick_hook)
                       || (int32_t)(__atomic_load_n(&g_rg_finished, __ATOMIC_ACQUIRE) - g_last_rg_seq) < 0;
        if (no) g_ec_not++;
        else if (dpl_offload_copy_early_begin(c)) {
            __atomic_add_fetch(&g_ec_req, 1u, __ATOMIC_RELEASE);
            sceKernelSignalSema(g_rg_go, 1);
        }
    }
}

/* The render thread's HLE calls (the generated XV_HLE_CALL, and xv_call's HLE tables for vtables) */
static int watched_addr(uint32_t a)              /* XAPILIB / DSOUND (dpl_offload_ok.h): not for the render thread */
{
    unsigned lo = 0, hi = sizeof k_offload_watch / sizeof k_offload_watch[0];
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (k_offload_watch[mid].addr < a) lo = mid + 1;
        else if (k_offload_watch[mid].addr > a) hi = mid;
        else return 1;
    }
    return 0;
}
static void report_once(const char *what, uint32_t a, uint32_t from)
{
    static uint32_t told[64]; static unsigned nt;
    g_guard_hits++;
    for (unsigned i = 0; i < nt; ++i) if (told[i] == a) return;
    if (nt < 64) told[nt++] = a;
    OLOG("[fail] the render thread's region called %s %08X (from %08X): not D3D - run anyway; with the overlap the "
         "game thread may be in the same kernel state\n", what, a, from);
}
/* H on the frame-rate line: the region's time in HLE calls that make none of their own (D3D, XGRAPHICS, the small
 * rows - not the rows that run game code with HLE calls in it), every 16th call timed and the sum scaled by 16 */
static uint32_t g_cum_hle_leaf_us;                 /* r297: nothing adds to it any more (xv_aux_hle) */
extern xctx *volatile xv_aux_ctx2;               /* xv_x86rt.c: the tick thread's context (dpl_tick.c) */
extern void dpl_tick_note(uint32_t addr, int kernel) __attribute__((weak));
#include "xv_prof_threads.h"   /* r288: the profiler's mark per thread (XV_PROF_THREADS builds) */
#ifndef xv_cur_fn
extern volatile uint32_t xv_cur_fn;
#endif
/* r288: the region's and the tick's HLE / row calls set the mark as the generated XV_HLE_CALL does on core 0, so a
 * row on those threads gets its own H bucket (before, the time stayed on the last lifted mark: 0x2A0350's 42%)
 * R449: release builds set the thread's own line instead (xv_mark_slot.h: k = XV_MARK_REGION / XV_MARK_TICK), so the
 * shared xv_cur_fn stays core 0's; the profiling build keeps its per-thread slot (xv_cur_fn is that macro there) */
#include "xv_mark_slot.h"
#ifdef xv_cur_fn
#define AUX_CALL(addr, fn, c, k) do { const uint32_t xvfn_ = xv_cur_fn; xv_cur_fn = 0x80000000u | (addr); (fn)(c); xv_cur_fn = xvfn_; } while (0)
#else
#define AUX_CALL(addr, fn, c, k) do { volatile uint32_t *const xvm_ = &xv_mark_slot[k].fn; const uint32_t xvfn_ = *xvm_; \
    *xvm_ = 0x80000000u | (addr); (fn)(c); *xvm_ = xvfn_; } while (0)
#endif
static uint32_t s_cur_fn(void) { return xv_cur_fn; }   /* port R432: B3's fiber close (dpl_offload_s_leave): core 0's global */
void dpl_par_hle(xctx *c, uint32_t addr, void (*fn)(xctx *));   /* dpl_par.c: a typed part's HLE call (r284) */
void dpl_par_kernel(xctx *c, uint32_t target);
/* r308: the region's HLE calls on core 2 ran ~20% slower per draw function than the same calls inline on core 0
 * (the GPU session's split timers, 2026-10-23). In release builds the mark xv_cur_fn is one plain global, written
 * around every HLE call by core 0 (the generated XV_HLE_CALL) and by core 2 (here): a cache line moving between the
 * two cores on every call. 0 (the default): the region's calls leave the mark alone in release builds (the profiling
 * builds keep it: their mark is per thread). 1: as before r308. Exported switch, menu REGION MARKS.
 * R449: with 1 the region marks its own line (xv_mark_slot[XV_MARK_REGION]), no longer core 0's global. */
int dpl_aux_mark = 0;
void xv_aux_hle(xctx *c, uint32_t addr, void (*fn)(xctx *))
{
    if (c->par) { dpl_par_hle(c, addr, fn); return; }   /* r284: a dpl_par typed part (its own guard) */
    if (c == xv_aux_ctx2) { if (dpl_tick_note) dpl_tick_note(addr, 0); AUX_CALL(addr, fn, c, XV_MARK_TICK); return; }   /* the tick: counted, not reported */
    {   /* r308: the addresses already found not watched, kept by the region thread only (no binary search per call) */
        static uint32_t unwatched[512];
        const unsigned h = (addr >> 2) & 511u;
        if (unwatched[h] != addr) {
            if (watched_addr(addr)) report_once("the XAPI / DirectSound function", addr, X_M32(c->r[4]));
            else unwatched[h] = addr;
        }
    }
    /* r297: no longer times 1 call in 16 (two clock reads each): the sum (H) was never shown, and the VM profiler
     * (r292) had this function at 3.9% of the region thread */
#if defined(XV_PROF_THREADS)
    AUX_CALL(addr, fn, c, XV_MARK_REGION);
#else
    if (dpl_aux_mark) AUX_CALL(addr, fn, c, XV_MARK_REGION); else fn(c);
#endif
}
void xv_aux_kernel(xctx *c, uint32_t target)
{
    if (c->par) { dpl_par_kernel(c, target); return; }  /* r284: a dpl_par typed part */
    if (c == xv_aux_ctx2) { if (dpl_tick_note) dpl_tick_note(target, 1); return; }   /* the tick: counted */
    report_once("the kernel import", target, X_M32(c->r[4]));
}

/* For the frame-rate line (dpl_menu.c, game thread, every frame): with the passes not on the game thread, the last
 * second's milliseconds a frame - R the render thread in the passes, J the early join's wait, W the waits at the
 * hand-off (the region before, or SYNC TEST's), C publish + prepare (the copies) - recomputed once a second. */
extern uint32_t dpl_offload_arena_bytes __attribute__((weak)), dpl_offload_arena_skipped __attribute__((weak));   /* r377 */
extern uint32_t dpl_offload_us_publish __attribute__((weak)), dpl_offload_us_arena __attribute__((weak)),
                dpl_offload_us_staging __attribute__((weak)), dpl_offload_us_rebase __attribute__((weak));   /* the decomp's C parts */
int dpl_offload_osd(char *out, unsigned cap)
{
    static char line[80]; static uint64_t t_last, w_last, j_last, p_last; static uint32_t r_last, h_last; static unsigned f_last;
    if (!g_mode) { line[0] = 0; t_last = 0; if (cap) out[0] = 0; return 0; }
    uint64_t now = sceKernelGetProcessTimeWide();
    if (!t_last) { t_last = now; w_last = g_cum_wait_us; j_last = g_cum_join_us; p_last = g_cum_prep_us;
                   r_last = __atomic_load_n(&g_cum_region_us, __ATOMIC_RELAXED); h_last = __atomic_load_n(&g_cum_hle_leaf_us, __ATOMIC_RELAXED);
                   f_last = g_cum_frames; }
    else if (now - t_last >= 1000000u) {
        uint32_t r = __atomic_load_n(&g_cum_region_us, __ATOMIC_RELAXED), h = __atomic_load_n(&g_cum_hle_leaf_us, __ATOMIC_RELAXED);
        unsigned nf = g_cum_frames - f_last;
        double k = nf ? 1.0 / (1000.0 * nf) : 0.0;
        /* mode 3 with FRAME AND TICKS but no frame-start join in this build joins after the frame (OWN-F) */
        int ticks = !dpl_offload_join_early && (g_mode == 2 || g_have_frame_start);
        /* C's parts, from the decomp's counters (the last call, ms): P publish, A the arena copy, S the staging copies,
         * B the records' rebase (views + list, small, are in C only); H (sampled HLE time) left off the line: its
         * samples land on the present's and the ring's waits */
        (void)h;
        /* V: views 4-15 in use (the most at a hand-off this second), F: the snapshot's [fail] count (SAVE ALL 16 VIEWS) */
        snprintf(line, sizeof line, "%s R%.0f J%.0f W%.0f C%.0f(P%.0f A%.0f S%.0f B%.0f) V%u F%u",
                 g_mode == 1 ? "SYNC" : g_mode == 3 ? (dpl_offload_join_handoff == 1 ? "OWN-H" : dpl_offload_join_handoff == 2 ? "OWN-HV" : ticks ? "OWN-T" : "OWN-F") : ticks ? "ON-T" : "ON-F",
                 (double)(r - r_last) * k, (double)(g_cum_join_us - j_last) * k,
                 (double)(g_cum_wait_us - w_last) * k, (double)(g_cum_prep_us - p_last) * k,
                 &dpl_offload_us_publish ? dpl_offload_us_publish / 1000.0 : 0.0, &dpl_offload_us_arena ? dpl_offload_us_arena / 1000.0 : 0.0,
                 &dpl_offload_us_staging ? dpl_offload_us_staging / 1000.0 : 0.0, &dpl_offload_us_rebase ? dpl_offload_us_rebase / 1000.0 : 0.0,
                 g_views_hi, &dpl_offload_snap_fail ? dpl_offload_snap_fail : 0u);
        /* @slot: the slot running at the last DRAW AFTER POSITION post (- outside the slots; nothing before the first) */
        if (g_post_slot_last >= -1) {
            size_t n = strlen(line);
            if (g_post_slot_last < 0) snprintf(line + n, sizeof line - n, " @-");
            else snprintf(line + n, sizeof line - n, " @%d", g_post_slot_last);
        }
        g_views_hi = 0;
        t_last = now; w_last = g_cum_wait_us; j_last = g_cum_join_us; p_last = g_cum_prep_us; r_last = r; h_last = h; f_last = g_cum_frames;
    }
    if (g_menu_inline) snprintf(out, cap, "PASSES ON CORE 0 (MENU)");   /* DRAW PASSES IN MENUS: GAME CORE */
    else snprintf(out, cap, "%s", line);
    return out[0] != 0;
}

/* the renderer's 5 s stats block */
void dpl_offload_report(double fr)
{
    { extern void dpl_tick_report(double) __attribute__((weak)); if (dpl_tick_report) dpl_tick_report(fr); }   /* dpl_tick.c */
    { extern void xd3d_rgx_report(void) __attribute__((weak)); if (xd3d_rgx_report) xd3d_rgx_report(); }   /* r266: xd3d.c */
    if (!g_mode && !g_inline && !g_guard_hits) return;
    (void)dpl_render_region_us(1);              /* (the renderer's own count, modes 1 and 2 only) */
    double region = __atomic_exchange_n(&g_region_us_period, 0u, __ATOMIC_ACQ_REL) / 1000.0;
    xk_os_log("[render]   draw passes (%s): %.1f hand-overs a frame, %.1f ms a frame in them; the game thread "
              "waited %.1f ms a frame (sync %.1f); %u run here instead, %u non-D3D calls on the render thread so far; "
              "%u ring records held for the region thread; %u menu frames on the game thread\n",
              k_mode_nm[g_mode], fr > 0 ? g_handoffs / fr : 0.0, fr > 0 ? region / fr : 0.0, fr > 0 ? g_wait_us / 1000.0 / fr : 0.0,
              fr > 0 ? g_sync_us / 1000.0 / fr : 0.0, g_inline, g_guard_hits, g_rg_guard_joins, g_menu_frames);
    g_menu_frames = 0;
    if (g_mode >= 2)
        xk_os_log("[render]   overlap watch: the game thread read the clock %.1f times a frame while the passes ran (%u so far), "
                  "%u kernel imports so far\n", fr > 0 ? g_ov_clock_period / fr : 0.0, g_ov_clock, g_ov_kernel);
    g_ov_clock_period = 0;
    if (g_join_us) xk_os_log("[render]   draw passes: the early join waited %.1f ms a frame\n", fr > 0 ? g_join_us / 1000.0 / fr : 0.0);
    if (g_join_us) xk_os_log("[render]   draw passes: region joins, ms a frame: frame start %.1f, early %.1f, tick batch start %.1f, "
                             "tick guard %.1f, other %.1f\n", fr > 0 ? g_join_k_us[0] / 1000.0 / fr : 0.0,
                             fr > 0 ? g_join_k_us[1] / 1000.0 / fr : 0.0, fr > 0 ? g_join_k_us[2] / 1000.0 / fr : 0.0,
                             fr > 0 ? g_join_k_us[3] / 1000.0 / fr : 0.0, fr > 0 ? g_join_k_us[4] / 1000.0 / fr : 0.0);
    g_join_us = 0; memset(g_join_k_us, 0, sizeof g_join_k_us);
    {   /* REGION SLACK probe (ideas 11-29 PO-5e rev 2): core 0's running totals as deltas over this 5 s; THREAD DETAIL, mode 3 */
        static uint32_t l_n, l_us, l_j, l_e, l_1, l_3, l_st;
        const uint32_t n = __atomic_load_n(&g_sl_n, __ATOMIC_RELAXED), us = __atomic_load_n(&g_sl_us, __ATOMIC_RELAXED),
                       j = __atomic_load_n(&g_sl_joined, __ATOMIC_RELAXED), e = __atomic_load_n(&g_sl_early, __ATOMIC_RELAXED),
                       a1 = __atomic_load_n(&g_sl_lt1, __ATOMIC_RELAXED), a3 = __atomic_load_n(&g_sl_lt3, __ATOMIC_RELAXED),
                       stl = __atomic_load_n(&g_sl_stale, __ATOMIC_RELAXED);
        const uint32_t dn = n - l_n, dst = stl - l_st, dv = dn - dst;
        if (dn)
            xk_os_log("[render]   region slack at the frame start: %.2f ms on average over %u frame starts (joined %u, joined earlier %u, "
                      "under 1 ms %u, under 3 ms %u; %u with no region in 200 ms)\n", dv ? (us - l_us) / 1000.0 / dv : 0.0, dv, j - l_j,
                      e - l_e, a1 - l_1, a3 - l_3, dst);
        l_n = n; l_us = us; l_j = j; l_e = e; l_1 = a1; l_3 = a3; l_st = stl;
    }
    {   /* B3: the hand-off join (dpl_offload_join_handoff), counts in this 5 s */
        static uint32_t l_st, l_win, l_ref, l_why[S_R_KINDS], l_cl[S_C_KINDS], l_us, l_wus, l_eus, l_def0, l_def1, l_ex, l_qf;
        const uint32_t st = g_s_starts, win = g_s_windows, ref = g_s_refused, us = g_s_us, wus = g_s_wait_us, eus = g_s_early_us;
        const uint32_t d0 = &xd3d_s_deferred ? xd3d_s_deferred[0] : 0u, d1 = &xd3d_s_deferred ? xd3d_s_deferred[1] : 0u,
                       ex = &xd3d_s_exempt ? xd3d_s_exempt : 0u, qf = &xd3d_s_qfull ? xd3d_s_qfull : 0u;
        uint32_t why[S_R_KINDS], cl[S_C_KINDS], early = 0;
        for (unsigned i = 0; i < S_R_KINDS; ++i) { why[i] = g_s_why_n[i] - l_why[i]; l_why[i] = g_s_why_n[i]; }
        for (unsigned i = 0; i < S_C_KINDS; ++i) { cl[i] = g_s_close_n[i] - l_cl[i]; l_cl[i] = g_s_close_n[i]; if (i != S_C_HANDOFF) early += cl[i]; }
        const uint32_t nst = st - l_st, nwin = win - l_win;
        if (dpl_offload_join_handoff || nwin) {
            const double kf = fr > 0 ? 1.0 / (1000.0 * fr) : 0.0;
            xk_os_log("[render]   hand-off join (B3 %s): %u frame starts, region N-1 in flight at %u%%; S windows %u; joined at the "
                      "frame start %u (mode %u idle %u order %u tick %u m7 %u vehlate %u menureq %u menuframe %u bbscale %u views %u "
                      "watch %u); S closed early %u (d3d %u ring %u join %u frame end %u fiber %u other %u, queue full %u; first %s@%08X); "
                      "closed at the hand-off %u; deferred %u viewports + %u clears, %u back-buffer reads exempt; S %.2f ms a frame, "
                      "hand-off wait %.2f ms a frame, early joins %.2f ms a frame\n",
                      dpl_offload_join_handoff == 1 ? "on" : dpl_offload_join_handoff == 2 ? "VERIFY" : "off", nst,
                      nst ? (unsigned)(100u * (nst - why[1]) / nst) : 0u, nwin, ref - l_ref,
                      why[0], why[1], why[2], why[3], why[4], why[5], why[6], why[7], why[8], why[9], why[10],
                      early, cl[S_C_D3D], cl[S_C_RING], cl[S_C_JOIN], cl[S_C_FRAMEEND], cl[S_C_FIBER], cl[S_C_OTHER], qf - l_qf,
                      g_s_first_nm ? g_s_first_nm : "-", g_s_first_ret,
                      cl[S_C_HANDOFF], d0 - l_def0, d1 - l_def1, ex - l_ex, (us - l_us) * kf, (wus - l_wus) * kf, (eus - l_eus) * kf);
        }
        l_st = st; l_win = win; l_ref = ref; l_us = us; l_wus = wus; l_eus = eus; l_def0 = d0; l_def1 = d1; l_ex = ex; l_qf = qf;
    }
    if (g_tg_joins) {                            /* r225: the tick guard's joins (a level change in the ticks) */
        xk_os_log("[render]   tick guard: %u joins before the ticks (reasons %02X; %u guard calls so far)\n", g_tg_joins, g_tg_why,
                  &dpl_tick_guard_calls ? dpl_tick_guard_calls : 0u);
        g_tg_joins = 0; g_tg_why = 0;
    }
    {   /* r211: DRAW AFTER POSITION posts by the slot running at each (dpl_offload_cur_slot) */
        char sl[160]; size_t n = 0; unsigned tot = 0; sl[0] = 0;
        for (int i = 0; i < 17; ++i) {
            if (!g_post_by_slot[i]) continue;
            tot += g_post_by_slot[i];
            if (n < sizeof sl) n += (size_t)snprintf(sl + n, sizeof sl - n, i ? " slot %d: %u" : " outside the slots: %u",
                                                     i - 1, g_post_by_slot[i]);
            g_post_by_slot[i] = 0;
        }
        if (tot && &dpl_offload_post_pos)
            xk_os_log("[render]   draw after position %d: %.2f posts a frame;%s\n", dpl_offload_post_pos,
                      fr > 0 ? tot / fr : 0.0, sl);
    }
    {   /* r213: the view swap test (dpl_lod_offload_hle.c), regions run with the saved view objects swapped in */
        extern uint32_t dpl_offload_viewswap_test __attribute__((weak)), dpl_offload_viewswaps __attribute__((weak));
        static uint32_t last;
        if (&dpl_offload_viewswap_test && &dpl_offload_viewswaps && dpl_offload_viewswap_test) {
            xk_os_log("[render]   view swap test bits %X: %.2f regions a frame swapped (%u so far)\n", dpl_offload_viewswap_test,
                      fr > 0 ? (dpl_offload_viewswaps - last) / fr : 0.0, dpl_offload_viewswaps);
        }
        if (&dpl_offload_viewswaps) last = dpl_offload_viewswaps;
    }
    {   /* r220: the decomp's content match (dpl_offload_ho_of): a region's packet found by its list object, not its
         * address - a copy on the way, which r217's pointer path should never make: [fail] when it moves */
        extern uint32_t dpl_offload_packet_copied __attribute__((weak));
        static uint32_t last_copied;
        if (&dpl_offload_packet_copied && dpl_offload_packet_copied != last_copied) {
            xk_os_log("[fail] draw passes: %u regions' packets matched their slot by content, not address (%u so far)\n",
                      dpl_offload_packet_copied - last_copied, dpl_offload_packet_copied);
            last_copied = dpl_offload_packet_copied;
        }
    }
    if (&dpl_offload_prepare_fail) {            /* the decomp side's counters (INTEGRATION 51), so far */
        /* R428 (B1): the records' rebase at the region's start (REBASE ON CORE 2: dpl_region_run's rebase_scan), ms a frame
         * in this 5 s from the decomp's running sum dpl_offload_us_rebase_rt_sum (us, never reset; weak: "n/a" without it),
         * and the last region's (dpl_offload_us_rebase_rt). Read only. */
        extern uint32_t dpl_offload_us_rebase_rt __attribute__((weak)), dpl_offload_us_rebase_rt_sum __attribute__((weak));
        static uint32_t rb_last;
        char rb[80];
        if (&dpl_offload_us_rebase_rt_sum) {
            const uint32_t s = __atomic_load_n(&dpl_offload_us_rebase_rt_sum, __ATOMIC_RELAXED);
            snprintf(rb, sizeof rb, "region rebase %.2f ms a frame", fr > 0 ? (s >= rb_last ? s - rb_last : s) / 1000.0 / fr : 0.0);
            rb_last = s;
        } else snprintf(rb, sizeof rb, "region rebase n/a");
        if (&dpl_offload_us_rebase_rt) {
            const size_t n = strlen(rb);
            snprintf(rb + n, sizeof rb - n, " (last %u us)", __atomic_load_n(&dpl_offload_us_rebase_rt, __ATOMIC_RELAXED));
        }
        xk_os_log("[render]   offload rows: prepare failed %u, present drift %u, packets not prepared %u, shadow full %u "
                  "(peak %u materials), view pointers rebased %u (last prepare); %s\n", dpl_offload_prepare_fail,
                  &dpl_offload_present_drift ? dpl_offload_present_drift : 0u, &dpl_offload_unknown_packet ? dpl_offload_unknown_packet : 0u,
                  &dpl_offload_shadow_full ? dpl_offload_shadow_full : 0u, &dpl_offload_shadow_peak ? dpl_offload_shadow_peak : 0u,
                  &dpl_offload_rebased ? dpl_offload_rebased : 0u, rb);
    }
    {   /* R428 (E4): the region guard's waits in this 5 s (rgj_note), by caller; in mode 3 (OWN CORE, the only mode with a
         * region thread to wait for) or after any join */
        uint32_t n[RGJ_KINDS], us[RGJ_KINDS], wst[RGJ_KINDS], nt = 0, ut = 0, wt = 0;
        for (unsigned k = 0; k < RGJ_KINDS; ++k) {
            n[k] = __atomic_exchange_n(&g_rgj_n[k], 0u, __ATOMIC_RELAXED);
            us[k] = __atomic_exchange_n(&g_rgj_us[k], 0u, __ATOMIC_RELAXED);
            wst[k] = __atomic_exchange_n(&g_rgj_worst[k], 0u, __ATOMIC_RELAXED);
            nt += n[k]; ut += us[k]; if (wst[k] > wt) wt = wst[k];
        }
        const uint32_t aux = __atomic_exchange_n(&g_rgj_aux, 0u, __ATOMIC_RELAXED);
        if (nt || g_mode == 3) {
            const double kf = fr > 0 ? 1.0 / (1000.0 * fr) : 0.0;
            xk_os_log("[render]   region guard: %u joins in 5 s (%.2f a frame), waited %.2f ms a frame, worst %u us; D3D state "
                      "calls %u (%.2f ms a frame, worst %u us), ring records %u (%.2f ms a frame, worst %u us), other %u (%.2f ms "
                      "a frame, worst %u us); %u on the tick thread\n", nt, fr > 0 ? nt / fr : 0.0, ut * kf, wt,
                      n[RGJ_D3D], us[RGJ_D3D] * kf, wst[RGJ_D3D], n[RGJ_RING], us[RGJ_RING] * kf, wst[RGJ_RING],
                      n[RGJ_OTHER], us[RGJ_OTHER] * kf, wst[RGJ_OTHER], aux);
        }
    }
    {   /* R419 (P2 task 1, dpl_lod_offload_hle.c): the frames that built into the live arena block without a prepare
         * (run_inline, mode 1, R420: mode 0's lift frames) and how far they raised the arena copy's mark - a nonzero raise is the r135-class case the
         * fix covers (bytes the copy would have left stale in the other block before R419); counts since the boot */
        extern uint32_t dpl_offload_noprep_frames __attribute__((weak)), dpl_offload_noprep_raised __attribute__((weak));
        static uint32_t last_frames, last_raised;
        if (&dpl_offload_noprep_frames && &dpl_offload_noprep_raised) {
            const uint32_t f = dpl_offload_noprep_frames, r = dpl_offload_noprep_raised;
            xk_os_log("[render]   arena: %u frames without a prepare (%u in 5 s); they raised the copy's mark by %u bytes "
                      "(%u in 5 s)\n", f, f >= last_frames ? f - last_frames : f, r, r >= last_raised ? r - last_raised : r);
            last_frames = f; last_raised = r;
        }
    }
    {   /* M4 sort package: the draw list sort, ms a frame where it ran (SORT ON DRAW CORE: on the draw core; else core 0) */
        extern uint32_t dpl_offload_sort_region __attribute__((weak)), dpl_offload_sort_rg_n __attribute__((weak)),
                        dpl_offload_us_sort_rg_sum __attribute__((weak)), dpl_offload_us_sort_c0_sum __attribute__((weak));
        if (&dpl_offload_sort_rg_n && &dpl_offload_us_sort_rg_sum && &dpl_offload_us_sort_c0_sum) {
            const uint32_t rg = __atomic_exchange_n(&dpl_offload_us_sort_rg_sum, 0u, __ATOMIC_ACQ_REL);
            const uint32_t c0 = __atomic_exchange_n(&dpl_offload_us_sort_c0_sum, 0u, __ATOMIC_ACQ_REL);
            const uint32_t n = __atomic_exchange_n(&dpl_offload_sort_rg_n, 0u, __ATOMIC_ACQ_REL);
            xk_os_log("[render]   draw list sort (%s): %.2f ms a frame in the region (%u sorts; inline regions count here), %.2f ms a frame at core 0's place\n",
                      &dpl_offload_sort_region && dpl_offload_sort_region ? "SORT ON DRAW CORE" : "core 0",
                      fr > 0 ? rg / 1000.0 / fr : 0.0, n, fr > 0 ? c0 / 1000.0 / fr : 0.0);
            /* M4-14 SORT EARLY: sorted early, left to the region (refused), and who waited */
            extern uint32_t dpl_offload_sort_early __attribute__((weak)), dpl_offload_us_sort_es_sum __attribute__((weak)),
                            dpl_offload_sort_es_n __attribute__((weak)), dpl_offload_sort_es_refused __attribute__((weak)),
                            dpl_offload_sort_es_taken __attribute__((weak));
            if (&dpl_offload_sort_early && &dpl_offload_us_sort_es_sum && &dpl_offload_sort_es_n && &dpl_offload_sort_es_refused && &dpl_offload_sort_es_taken) {
                const uint32_t eu = __atomic_exchange_n(&dpl_offload_us_sort_es_sum, 0u, __ATOMIC_ACQ_REL), en = __atomic_exchange_n(&dpl_offload_sort_es_n, 0u, __ATOMIC_ACQ_REL);
                const uint32_t er = __atomic_exchange_n(&dpl_offload_sort_es_refused, 0u, __ATOMIC_ACQ_REL), et = __atomic_exchange_n(&dpl_offload_sort_es_taken, 0u, __ATOMIC_ACQ_REL);
                const uint32_t ln = __atomic_exchange_n(&g_es_late_n, 0u, __ATOMIC_ACQ_REL), lu = __atomic_exchange_n(&g_es_late_us, 0u, __ATOMIC_ACQ_REL),
                               lw = __atomic_exchange_n(&g_es_late_worst, 0u, __ATOMIC_ACQ_REL), cn = g_es_c0_n, cu = g_es_c0_us;
                g_es_c0_n = g_es_c0_us = 0u;
                if (dpl_offload_sort_early || en || er)
                    xk_os_log("[render]   SORT EARLY %s: %u lists sorted during prepare, %.2f ms a frame; %u refused (sorted in the region); %u used; "
                              "the region waited for %u of them, %.2f ms a frame (worst %.2f ms); core 0 waited for %u (%.2f ms in all)\n",
                              dpl_offload_sort_early ? "on" : "OFF", en, fr > 0 ? eu / 1000.0 / fr : 0.0, er, et,
                              ln, fr > 0 ? lu / 1000.0 / fr : 0.0, lw / 1000.0, cn, cu / 1000.0);
            }
            extern uint32_t dpl_offload_rebase_list __attribute__((weak)), dpl_offload_rl_runs __attribute__((weak)),
                            dpl_offload_rl_recs __attribute__((weak)), dpl_offload_rl_odd __attribute__((weak));
            if (&dpl_offload_rebase_list && &dpl_offload_rl_runs && &dpl_offload_rl_recs && &dpl_offload_rl_odd) {   /* M4-14 REBASE BY LIST */
                static uint32_t last_runs;
                const uint32_t r = dpl_offload_rl_runs, d = r - last_runs;
                last_runs = r;
                if (dpl_offload_rebase_list || d)
                    xk_os_log("[render]   REBASE BY LIST %s: %u regions, the last one %u records; pointers in records off a multiple of 4 since the boot: %u\n",
                              dpl_offload_rebase_list ? "on" : "OFF", d, dpl_offload_rl_recs, dpl_offload_rl_odd);
            }
            extern uint32_t dpl_offload_copy_early __attribute__((weak)), dpl_offload_ec_bytes __attribute__((weak)), dpl_offload_ec_c0_bytes __attribute__((weak)),
                            dpl_offload_ec_jobs __attribute__((weak)), dpl_offload_ec_used __attribute__((weak)), dpl_offload_ec_dropped __attribute__((weak)),
                            dpl_offload_ec_open __attribute__((weak)), dpl_offload_ec_wait_n __attribute__((weak)), dpl_offload_ec_wait_us __attribute__((weak)),
                            dpl_offload_ec_wait_worst __attribute__((weak)), dpl_offload_ec_chk __attribute__((weak)), dpl_offload_ec_bad __attribute__((weak)), dpl_offload_ec_given __attribute__((weak));
            if (&dpl_offload_copy_early && &dpl_offload_ec_bytes && &dpl_offload_ec_c0_bytes && &dpl_offload_ec_jobs && &dpl_offload_ec_used && &dpl_offload_ec_dropped
                && &dpl_offload_ec_open && &dpl_offload_ec_wait_n && &dpl_offload_ec_wait_us && &dpl_offload_ec_wait_worst && &dpl_offload_ec_chk && &dpl_offload_ec_bad
                && (dpl_offload_copy_early || dpl_offload_ec_jobs)) {   /* M4-14 EARLY COPY (its counters are core 0's, but the copy's time) */
                const uint32_t cu = __atomic_exchange_n(&g_ec_us, 0u, __ATOMIC_ACQ_REL);
                xk_os_log("[render]   EARLY COPY %s: %u copies, %u used, %u dropped, %u frames with the vehicle job open (given up since the boot: %u), %u not asked for; KB a frame: %.1f early, %.1f by core 0; "
                          "%.2f ms a frame on the draw core; core 0 waited for a piece %u times (%.2f ms in all, worst %.2f ms)\n",
                          dpl_offload_copy_early == 2u ? "VERIFY" : dpl_offload_copy_early ? "on" : "OFF", dpl_offload_ec_jobs, dpl_offload_ec_used, dpl_offload_ec_dropped,
                          dpl_offload_ec_open, &dpl_offload_ec_given ? dpl_offload_ec_given : 0u, g_ec_not, fr > 0 ? dpl_offload_ec_bytes / 1024.0 / fr : 0.0, fr > 0 ? dpl_offload_ec_c0_bytes / 1024.0 / fr : 0.0, fr > 0 ? cu / 1000.0 / fr : 0.0,
                          dpl_offload_ec_wait_n, dpl_offload_ec_wait_us / 1000.0, dpl_offload_ec_wait_worst / 1000.0);
                if (dpl_offload_copy_early == 2u || dpl_offload_ec_bad)
                    xk_os_log("%s[render]   EARLY COPY VERIFY since the boot: %u KB compared, %u words differ\n", dpl_offload_ec_bad ? "[fail] " : "", dpl_offload_ec_chk, dpl_offload_ec_bad);
                dpl_offload_ec_jobs = dpl_offload_ec_used = dpl_offload_ec_dropped = dpl_offload_ec_open = dpl_offload_ec_bytes = dpl_offload_ec_c0_bytes = 0u;
                dpl_offload_ec_wait_n = dpl_offload_ec_wait_us = dpl_offload_ec_wait_worst = 0u; g_ec_not = 0u;
            }
        }
    }
    if (&dpl_offload_staging && g_mode >= 2)
        xk_os_log("[render]   offload staging copies %s: last prepare %u KB, slots that did not fit %u; publish + prepare %.1f ms a frame (publish %.1f)"
                  "; last call ms: P %.2f A %.2f S %.2f B %.2f; arena copy %u KB (skipped %u KB)\n",   /* r374: the OSD's C(P A S B) split, for K2's price; r377: ARENA COPY SKIP */
                  dpl_offload_staging ? "on" : "OFF", (&dpl_offload_up_bytes ? dpl_offload_up_bytes : 0u) >> 10,
                  &dpl_offload_up_full ? dpl_offload_up_full : 0u, fr > 0 ? g_prep_us / 1000.0 / fr : 0.0,
                  fr > 0 ? g_pub_us / 1000.0 / fr : 0.0,
                  &dpl_offload_us_publish ? dpl_offload_us_publish / 1000.0 : 0.0, &dpl_offload_us_arena ? dpl_offload_us_arena / 1000.0 : 0.0,
                  &dpl_offload_us_staging ? dpl_offload_us_staging / 1000.0 : 0.0, &dpl_offload_us_rebase ? dpl_offload_us_rebase / 1000.0 : 0.0,
                  (&dpl_offload_arena_bytes ? dpl_offload_arena_bytes : 0u) >> 10, (&dpl_offload_arena_skipped ? dpl_offload_arena_skipped : 0u) >> 10);
    g_prep_us = 0; g_pub_us = 0;
    g_handoffs = 0; g_wait_us = g_sync_us = 0;
}
