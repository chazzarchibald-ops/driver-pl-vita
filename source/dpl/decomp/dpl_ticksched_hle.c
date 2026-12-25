/* dpl_ticksched_hle.c - the tick thread's scheduler split (Stage 2 of results/tick_thread_design.txt; SYNC TEST).
 *
 * The main loop (src/dpl_mainloop_hle.c, 0x1DBBA0) makes one call per iteration: the scheduler 0x1DB630 on the
 * (the game's instructions are left out here)
 * It loops:
 *   t = the next due timer (0x1DB3D0: the unpaused timer with the smallest due count, the first of equals);
 *   fire = t is unpaused and dt >= t.due;  step = fire ? t.due : dt
 * (the game's instructions are left out here)
 *   if fire: dt -= step; t.due = t.period; t->vtbl[+4]() and loop; else return   (the fire)
 * A timer: vtable +0, the list node +4 (next, prev), due +0x10 (64-bit), period +0x18 (64-bit), paused byte +0x20.
 * The list's timers (vita_2 / xemu): the render timer (fire 0x1E5310 -> DplRenderFire -> the frame), 3D audio
 * 0x1D2DC0, two sound streams 0x1D0D90 / 0x1D1FA0, the game clock (fire 0x1B01B0; its ADVANCE 0x1B0290 runs the
 * gameplay list through 0x1DB630 again: the simulation ticks), the deferred destruction 0x1CA3E0.
 *
 * dpl_tick_mode (the port's switch): 0 (default) = the main loop calls the lift, nothing here runs. 1 = SYNC TEST:
 * the main loop calls dpl_sched_outer below, a replica of the loop above; the steps BEFORE the one in which the
 * render timer fires (the tick batch: the simulation, the state machines, audio, streams, the destruction) run as
 * fn(tc, arg) through the port's dpl_tick_run on its second guest context (core 2; the game thread waits), then the
 * render step and everything after it on the caller's context, as the lift. The same calls with the same arguments in
 * the same order: only where they run differs (and the stack the batch's frames go to: the tick context's).
 * If dpl_tick_run is missing or returns 0, the batch runs inline (same order, same context). The inner (gameplay)
 * list keeps the lifted 0x1DB630. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

void xv_call(xctx *c, uint32_t target);

int dpl_tick_mode = 0;              /* the port's switch: 0 off (the lift), 1 SYNC TEST, 2 ON, 3 ORDER TEST (below) */
uint32_t dpl_tick_batches;          /* statistics: batches run through dpl_tick_run */
uint32_t dpl_tick_inline;           /* statistics: batches run inline (no hook, or it returned 0) */
uint32_t dpl_tick_steps;            /* statistics: scheduler steps run in batches */
/* the port's: run fn(tc, arg) on its tick context, return when done; 0 = could not (the caller runs it inline) */
int dpl_tick_run(xctx *c, void (*fn)(xctx *tc, void *arg), void *arg) __attribute__((weak));

enum { RENDER_FIRE = 0x001E5310u };
typedef struct { uint32_t list, dtlo, dthi, stopped, skip; } sched_arg;   /* skip: a timer left out (mode 2 / 3) */

/* the next due timer, as 0x1DB3D0 picks it: the node of the unpaused timer with the smallest due, the first of equals
 * (a paused best is replaced by any unpaused one); the list's first node when nothing is better */
static uint32_t sched_next(DPL_BASES_PARAMS, uint32_t list, uint32_t skip)
{
    DPL_BASES_USED();
    uint32_t best = X_M32(list);
    for (uint32_t n = X_M32(best); best != list && n != list; n = X_M32(n)) {
        const uint32_t cur = n - 4u, bt = best - 4u;
        if (X_M8(cur + 0x20u) || (skip && cur == skip)) continue;
        if (X_M8(bt + 0x20u) || (skip && bt == skip)) { best = n; continue; }
        const int32_t ch = (int32_t)X_M32(cur + 0x14u), bh = (int32_t)X_M32(bt + 0x14u);
        if (ch < bh || (ch == bh && X_M32(cur + 0x10u) < X_M32(bt + 0x10u))) best = n;
    }
    return best;
}

/* the loop; stop_render: return 1 before the step in which the render timer would fire (nothing of that step done).
 * Returns 0 when the scheduler is done (a step that fires nothing, or an empty list). */
static int sched_run(xctx *c, sched_arg *a, int stop_render)
{
    DPL_LOCAL_BASES(c);
    const uint32_t list = a->list;
    for (;;) {
        if (X_M32(list) == list && X_M32(list + 4u) == list) return 0;
        const uint32_t node = sched_next(DPL_BASES, list, a->skip);
        const uint32_t t = node ? node - 4u : 0u;
        const int32_t dh = (int32_t)a->dthi, th = (int32_t)X_M32(t + 0x14u);
        const int fire = !(dh < th || (dh == th && a->dtlo < X_M32(t + 0x10u))) && !X_M8(t + 0x20u) && (!a->skip || t != a->skip);
        if (stop_render && fire && X_M32(X_M32(t) + 4u) == RENDER_FIRE) { a->stopped = 1u; return 1; }
        const uint32_t slo = fire ? X_M32(t + 0x10u) : a->dtlo, shi = fire ? X_M32(t + 0x14u) : a->dthi;
        for (uint32_t n = X_M32(list); n != list; n = X_M32(n)) {
            const uint32_t s = n ? n - 4u : 0u;
            if (X_M8(s + 0x20u) || (a->skip && s == a->skip)) continue;
            const uint64_t due = (((uint64_t)X_M32(s + 0x14u) << 32) | X_M32(s + 0x10u)) - (((uint64_t)shi << 32) | slo);
            X_W32(s + 0x10u) = (uint32_t)due; X_W32(s + 0x14u) = (uint32_t)(due >> 32);
            const uint32_t vt = X_M32(s);
            c->r[0] = vt; c->r[1] = s; c->r[2] = (uint32_t)(due >> 32); c->r[3] = slo; c->r[6] = n; c->r[7] = shi;
            X_PUSH32(shi); X_PUSH32(slo); X_PUSH32(0x001DB6F5u);
            xv_call(c, X_M32(vt + 8u));                           /* the advance (it pops the step) */
            c->r[1] = t;                                           
            if (stop_render) ++dpl_tick_steps;
        }
        if (!fire) { c->r[0] &= ~0xFFu; return 0; }                
        const uint64_t dt = (((uint64_t)a->dthi << 32) | a->dtlo) - (((uint64_t)shi << 32) | slo);
        a->dtlo = (uint32_t)dt; a->dthi = (uint32_t)(dt >> 32);
        X_W32(t + 0x10u) = X_M32(t + 0x18u); X_W32(t + 0x14u) = X_M32(t + 0x1Cu);
        const uint32_t vt = X_M32(t);
        c->r[0] = X_M32(t + 0x1Cu); c->r[1] = t; c->r[2] = vt;
        X_PUSH32(0x001DB72Eu);
        xv_call(c, X_M32(vt + 4u));                               /* the fire */
    }
}

static void tick_batch(xctx *tc, void *arg) { (void)sched_run(tc, (sched_arg *)arg, 1); }

/* ---- mode 2 (ON) and mode 3 (ORDER TEST), 2026-10-20 (results/tick_on_snapshot.txt) --------------------------------
 * Halo's order. Each scheduler call: core 0 joins the batch of the previous call (the port's dpl_tick_wait, then the
 * snapshot's merge dpl_snap_join, src/dpl_snap_hle.c), starts this call's batch on the port's tick context
 * (dpl_tick_start: this call's ticks with the render timer left out, reading and writing through the snapshot's table T
 * from dpl_snap_begin), and fires the render timer itself (the frame) on the live state - the state after the previous
 * batch - while the batch runs. So a frame shows the state one batch older than in the original's order, and the
 * game's time is applied one frame later; none is lost. The render timer's fire and due / period bookkeeping happen on
 * (the game's instructions are left out here)
 * by identity (sched_arg.skip), not through its paused byte: the frame's present path writes that byte (0x24C36F).
 * Mode 3, ORDER TEST: the same order on core 0 alone, no thread, no snapshot - the frame, then the batch, in the same
 * call. Mode 2's result equals mode 3's but for what the batch reads of the frame's writes (the B set) and where W
 * missed a page: the harness's reference for mode 2.
 * A call runs as SYNC TEST (mode 1) when dpl_ticks_unsafe() is not 0 (loads, menus: results/tick_guard.txt), when the
 * render timer is not on the list or paused, when a hook or the snapshot is missing, or when dpl_tick_start refuses.
 * dpl_tick_on_frame is 1 while core 0 runs a mode-2 frame: the port's dpl_tick_guard, when the batch's rows call it on
 * the tick context (a state transition inside the batch), must also wait until it is 0 (the transition's callbacks
 * free what the frame reads; after the frame, nothing on core 0 reads game state until the next call's join). */
int dpl_tick_start(xctx *c, void (*fn)(xctx *tc, void *arg), void *arg) __attribute__((weak));
void dpl_tick_wait(xctx *c) __attribute__((weak));
const uint32_t *dpl_snap_begin(xctx *c);              /* src/dpl_snap_hle.c */
void dpl_snap_join(xctx *c);
void dpl_mesh_replay(xctx *c);                        /* src/dpl_meshsubmit_hle.c */
/* src/dpl_partsubmit_hle.c (the port builds it; weak here only for the harness builds without it - the port checks it
 * is defined) */
void dpl_part_replay(xctx *c) __attribute__((weak));
uint32_t dpl_ticks_unsafe(xctx *c);                   /* src/dpl_tickguard_hle.c */
volatile int dpl_tick_on_frame;                       /* 1 while core 0 runs a mode-2 frame (above) */
uint32_t dpl_tick_on_batches, dpl_tick_on_sync;       /* statistics: batches started in mode 2 / 3; calls that went SYNC */
static sched_arg g_on_arg;
static const uint32_t *g_on_xpt;
static uint32_t g_on_rt;                              /* the render timer the batch in flight leaves out */
static int g_on_inflight;
/* The overlap only once the snapshot has learned (2026-10-21: r238x's first ON batch overlapped the frame with W still
 * empty - the batch wrote nearly everything live while the frame ran - and both cores then called through an object
 * whose memory had been reused). A batch runs to its end before the frame (dpl_tick_start, the join, then the frame:
 * the harness model's order, no overlap) at the start of ON, after a call that went SYNC, and after any batch whose
 * writes W missed (dpl_snap_live_writes grew at its join) or wrote an image page W cannot hold (dpl_snap_img_refused
 * grew: those writes always go live - the cure is the port's image_live_pages), until dpl_tick_on_warm batches in a
 * row were learned (the
 * port's checked / XV_STAMP_WRITES build calls dpl_snap_note at each join: dpl_snap_notes grows) and missed nothing.
 * Without the learning the batches never overlap. */
uint32_t dpl_tick_on_warm = 30;                       /* exported switch: such batches in a row before the overlap (0: overlap at once) */
/* After the first warm-up of an ON period a miss costs only dpl_tick_on_rewarm such batches (2026-10-21, r255x: new
 * heap pages keep turning up as objects spawn, ~4 a batch, so 30 in a row were rarely reached): the missed page is in W
 * from the next batch on. A batch whose particle or mesh build ran inline in the batch (the queue full) counts as a
 * miss too: inline, it builds into the frame's arena while the frame runs. */
uint32_t dpl_tick_on_rewarm = 3;                      /* exported switch */
/* The first warm-up may also end with a few misses (2026-10-21, r259x: a miss every 7-15 batches after ~75 kept 30 in
 * a row away for ~250 batches): it ends once the last dpl_tick_on_warm batches (at most 64) were all learned and at
 * most dpl_tick_on_warm_misses of them missed; then a miss costs dpl_tick_on_rewarm as above. 0 = all quiet (as
 * before). */
uint32_t dpl_tick_on_warm_misses = 0;                 /* exported switch */
static uint64_t g_on_hist;                            /* the last batches, newest in bit 0: 1 = not quiet */
static uint32_t g_on_seen;                            /* batches in g_on_hist (at most 64) */
/* builds a batch ran inline on the snapshot context (a queue full, or a build the queue does not take): the queues
 * add to it (src/dpl_meshsubmit_hle.c, src/dpl_partsubmit_hle.c) - a plain counter here, so no weak reference */
uint32_t dpl_tick_inline_builds;
uint32_t dpl_tick_on_serial;                          /* statistics: batches run to their end before the frame (mid: its tail) */
/* statistics (2026-10-21, the port's request): what the batches that overlapped the frame (not the serial ones above)
 * wrote live - W's misses (dpl_snap_miss_writes) and the image pages refused (dpl_snap_img_refused), each a write the
 * frame could race with - and how many such batches had any */
uint32_t dpl_tick_on_ovl_misses, dpl_tick_on_ovl_refused, dpl_tick_on_ovl_missed;
static int g_on_ser;                                  /* the batch in flight is a serial one (core 0 waited for it) */
/* (dpl_snap_miss_writes: the live writes that count as misses - all of them unless the snapshot's dpl_snap_fresh_ok) */
extern uint32_t dpl_snap_miss_writes, dpl_snap_notes, dpl_snap_img_refused;
static uint32_t g_on_quiet, g_on_lw, g_on_notes, g_on_ir, g_on_pi;
static int g_on_warmed;                               /* the first warm-up of this ON period done */
static void on_unwarm(void) { g_on_quiet = 0; g_on_warmed = 0; g_on_hist = 0; g_on_seen = 0; }   /* SYNC, a mode change */
int dpl_snap_stack_bias(uint32_t *bias);             /* src/dpl_snap_hle.c */
static uint32_t g_on_esp;                             /* core 0's esp where the original runs the batch */
uint32_t dpl_tick_on_gamestack;                       /* statistics: batches run at core 0's stack addresses (its copy) */
/* The port's (2026-10-21, r258x: streaming stopped under ON while every batch still ran before the frame): called in
 * mode 2 right before dpl_snap_begin, every batch - the region thread's join. The previous frame's draw passes run on
 * their own core and write live guest memory; in the original they end before the next call's ticks, so the snapshot's
 * copies must hold their writes (else the batch reads what was there before them - the renderer's requests to the
 * streamer - and where both write a dword the merge keeps the batch's). NULL = none. */
void (*dpl_tick_pre_begin)(xctx *c);
uint32_t dpl_tick_pre_begins;                         /* statistics: its calls */
uint32_t dpl_tick_pre_joins;                          /* statistics: its calls at a join (below) */
/* ---- mode 2 with the batch from the frame's middle (2026-10-21; results/tick_on_mid.txt) -----------------------------
 * The render frame is not read-only: its views run the frame update slots (0xBE6A0 -> 0x1C9C80: the game update
 * 0x135000 in slot 3, the effects, more) - game logic that needs the frame's view context (r274x: the update run out of
 * the frame left the LOD state wrong and the world undrawn) and that writes state the ticks write too (r260x: a list
 * unlinked by both cores). With dpl_tick_on_mid set, a mode-2 call starts its batch inside the frame once those slots
 * are done (post point 202 after 0xBE6A0's call of 0x1C9C80: dpl_tick_on_mid_point, from src/dpl_frame_hle.c): the
 * frame's game logic runs before the snapshot is taken, the batch overlaps the rest of the frame (the traversal, the
 * draws) and joins at the next call. The order: the frame's update k, then this call's ticks k - the original's
 * alternation of ticks and update, half a call later; the frame shows the ticks' state one batch older. A frame that
 * never reaches the point (menus, loads), or a start that fails, runs the batch after the frame on core 0 (as mode 3).
 * The warm-up: core 0 waits for the batch at the mid point (through the tick context, never inline there: core 0's
 * stack is in use deeper; the batch runs at the scheduler call's esp on its copy), and the join - the merge, the mesh
 * and particle replays - comes after the frame, as the batch's state would after mode 3's frame. (The first version
 * joined at the mid point: the replays then wrote the vertex scratch and the particle buffers before the frame's
 * draws did, and the model left 164 / 27 dwords of them different from mode 3 on vita_2 / vita_5; results/tick_on_mid.txt.)
 * A second render fire in the same call joins the batch first (its slots would run while the batch does). */
int dpl_tick_on_mid = 0;                              /* exported switch, default off */
uint32_t dpl_tick_mid_started, dpl_tick_mid_after;    /* statistics: batches started at the mid point; run after the frame */
static int g_mid_armed;                               /* 1: this call's batch waits for the frame's mid point; 2: failed */
static int g_mid_serial;                              /* the warm-up's batch: waited for at the mid point, joined after the frame */
static void tick_batch_on(xctx *tc, void *arg)
{
#if defined(XV_CTX_XPT)
    const uint32_t *t0 = tc->xpt; tc->xpt = g_on_xpt;
#endif
    /* at core 0's own stack addresses, on the snapshot's private copy of them (dpl_snap_stack: the game reads its stack
     * through pointers it keeps in globals); else on the tick context's own stack as before */
    const uint32_t esp0 = tc->r[4], bias0 = tc->stk_bias;
    uint32_t bias;
    if (dpl_snap_stack_bias(&bias)) { tc->r[4] = g_on_esp; tc->stk_bias = bias; ++dpl_tick_on_gamestack; }
    (void)sched_run(tc, (sched_arg *)arg, 0);
    tc->r[4] = esp0; tc->stk_bias = bias0;
#if defined(XV_CTX_XPT)
    tc->xpt = t0;
#endif
}
/* the render timer (fire 0x1E5310) on the list, 0 if none */
static uint32_t render_timer(DPL_BASES_PARAMS, uint32_t list)
{
    DPL_BASES_USED();
    for (uint32_t n = X_M32(list), k = 0; n && n != list && k < 64u; n = X_M32(n), ++k)
        if (X_M32(X_M32(n - 4u) + 4u) == RENDER_FIRE) return n - 4u;
    return 0;
}
/* the render timer's part of a call, on core 0: fired as often as the scheduler would within dt (due = period, then
 * the fire, as sched_run does), the rest of dt off its due */
static void on_join(xctx *c);
static void render_part(xctx *c, uint32_t rt, uint32_t dtlo, uint32_t dthi)
{
    DPL_LOCAL_BASES(c);
    uint64_t rem = ((uint64_t)dthi << 32) | dtlo;
    int fired = 0;
    for (;;) {
        const uint64_t due = ((uint64_t)X_M32(rt + 0x14u) << 32) | X_M32(rt + 0x10u);
        if ((int64_t)rem < (int64_t)due) break;
        rem -= due;
        X_W32(rt + 0x10u) = X_M32(rt + 0x18u); X_W32(rt + 0x14u) = X_M32(rt + 0x1Cu);
        const uint32_t vt = X_M32(rt);
        c->r[0] = X_M32(rt + 0x1Cu); c->r[1] = rt; c->r[2] = vt;
        if (fired++ && dpl_tick_on_mid && g_on_inflight) on_join(c);   /* a second frame: the mid batch joined first */
        X_PUSH32(0x001DB72Eu);
        xv_call(c, X_M32(vt + 4u));                               /* the fire: the frame */
    }
    const uint64_t due = (((uint64_t)X_M32(rt + 0x14u) << 32) | X_M32(rt + 0x10u)) - rem;
    X_W32(rt + 0x10u) = (uint32_t)due; X_W32(rt + 0x14u) = (uint32_t)(due >> 32);
}
static void on_join(xctx *c)
{
    DPL_LOCAL_BASES(c);
    if (!g_on_inflight) return;
    /* the region first (2026-10-21, r259x: once batches overlapped, the sky flickered, conflicts in the vertex scratch
     * ran at ~250 a second and the game froze): the merge and the replays below write the vertex scratch and the
     * frame's arena, which the previous frame's draw passes still read on their own core when the batch joined here
     * overlapped that frame. The same hook as before dpl_snap_begin (the port's region join; a no-op when joined). */
    if (dpl_tick_pre_begin) { dpl_tick_pre_begin(c); ++dpl_tick_pre_joins; }
    if (dpl_tick_wait) dpl_tick_wait(c);
    {   /* learned (a note came with this batch) and nothing missed: one more quiet batch */
        const int learned = dpl_snap_notes != g_on_notes;
        const int missed = dpl_snap_miss_writes != g_on_lw || dpl_snap_img_refused != g_on_ir ||
                           dpl_tick_inline_builds != g_on_pi;
        g_on_quiet = learned && !missed ? g_on_quiet + 1u : 0u;
        if (!g_on_ser && (dpl_snap_miss_writes != g_on_lw || dpl_snap_img_refused != g_on_ir)) {
            dpl_tick_on_ovl_misses += dpl_snap_miss_writes - g_on_lw; dpl_tick_on_ovl_refused += dpl_snap_img_refused - g_on_ir;
            ++dpl_tick_on_ovl_missed;
        }
        g_on_ser = 0;
        g_on_hist = (g_on_hist << 1) | (uint64_t)(!learned || missed);
        if (g_on_seen < 64u) ++g_on_seen;
        const uint32_t win = dpl_tick_on_warm < 64u ? dpl_tick_on_warm : 64u;
        const uint64_t wmask = win >= 64u ? ~(uint64_t)0 : (((uint64_t)1 << win) - 1u);
        if (g_on_quiet >= dpl_tick_on_warm ||
            (dpl_tick_on_warm_misses && g_on_seen >= win && learned &&
             (uint32_t)__builtin_popcountll(g_on_hist & wmask) <= dpl_tick_on_warm_misses)) g_on_warmed = 1;
        g_on_notes = dpl_snap_notes; g_on_lw = dpl_snap_miss_writes; g_on_ir = dpl_snap_img_refused;
        g_on_pi = dpl_tick_inline_builds;
    }
    dpl_snap_join(c);
    dpl_mesh_replay(c);                                           /* the batch's queued mesh builds, here */
    if (dpl_part_replay) dpl_part_replay(c);                      /* and its queued particle builds, in order */
    g_on_inflight = 0;
}
/* a mode-2 batch still in flight joined (the port: before it changes dpl_tick_mode away from 2 or shuts down) */
void dpl_tick_on_finish(xctx *c) { on_join(c); on_unwarm(); }
/* the frame's mid point (src/dpl_frame_hle.c, post point 202), core 0, deep in the frame: this call's batch starts */
void dpl_tick_on_mid_point(xctx *c)
{
    if (g_mid_armed != 1) return;
    if (dpl_tick_pre_begin) { dpl_tick_pre_begin(c); ++dpl_tick_pre_begins; }
    if (!(g_on_xpt = dpl_snap_begin(c))) { g_mid_armed = 2; return; }
    if (!dpl_tick_start(c, tick_batch_on, &g_on_arg)) { dpl_snap_join(c); g_mid_armed = 2; return; }
    g_mid_armed = 0;
    g_on_inflight = 1; ++dpl_tick_on_batches; ++dpl_tick_mid_started;
    if (g_on_quiet < (g_on_warmed ? dpl_tick_on_rewarm : dpl_tick_on_warm)) {   /* not learned yet: the batch first, the join after the frame */
        dpl_tick_wait(c); g_mid_serial = 1; g_on_ser = 1; ++dpl_tick_on_serial;
    }
}
/* mode 2 / 3's call; 0 = it did not run (the caller goes SYNC) */
static int sched_on(xctx *c, sched_arg *a)
{
    DPL_LOCAL_BASES(c);
    const uint32_t rt = render_timer(DPL_BASES, a->list);
    if (!rt || X_M8(rt + 0x20u) || dpl_ticks_unsafe(c)) { on_unwarm(); return 0; }
    if (dpl_tick_mode == 2 && dpl_tick_on_mid) {                 /* the batch from the frame's middle (above) */
        if (!dpl_tick_start || !dpl_tick_wait) { on_unwarm(); return 0; }
        g_on_arg = *a; g_on_arg.stopped = 0u; g_on_arg.skip = rt; g_on_rt = rt; g_on_esp = c->r[4];
        g_mid_armed = 1;
        dpl_tick_on_frame = 1;
        render_part(c, rt, a->dtlo, a->dthi);
        dpl_tick_on_frame = 0;
        if (g_mid_serial) { g_mid_serial = 0; on_join(c); }       /* the warm-up's batch: its join here */
        if (g_mid_armed) {                                        /* not reached, or not started: the batch here */
            g_mid_armed = 0; ++dpl_tick_mid_after; on_unwarm();
            a->skip = rt; (void)sched_run(c, a, 0); a->skip = 0u;
        }
        return 1;
    }
    if (dpl_tick_mode == 2) {
        if (!dpl_tick_start || !dpl_tick_wait) { on_unwarm(); return 0; }
        if (dpl_tick_pre_begin) { dpl_tick_pre_begin(c); ++dpl_tick_pre_begins; }
        if (!(g_on_xpt = dpl_snap_begin(c))) { on_unwarm(); return 0; }
        g_on_arg = *a; g_on_arg.stopped = 0u; g_on_arg.skip = rt; g_on_rt = rt; g_on_esp = c->r[4];
        if (!dpl_tick_start(c, tick_batch_on, &g_on_arg)) { dpl_snap_join(c); on_unwarm(); return 0; }
        g_on_inflight = 1; ++dpl_tick_on_batches;
        if (g_on_quiet < (g_on_warmed ? dpl_tick_on_rewarm : dpl_tick_on_warm)) { g_on_ser = 1; on_join(c); ++dpl_tick_on_serial; }   /* not learned yet: the batch first */
        dpl_tick_on_frame = 1;
        render_part(c, rt, a->dtlo, a->dthi);
        dpl_tick_on_frame = 0;
        return 1;
    }
    render_part(c, rt, a->dtlo, a->dthi);                         /* mode 3: the frame, then the batch, here */
    a->skip = rt;
    (void)sched_run(c, a, 0);
    a->skip = 0u;
    ++dpl_tick_on_batches;
    return 1;
}

/* 0x1DB630 on the wall-clock list, with the tick batch split off (dpl_tick_mode 1; the main loop's call): thiscall
 * (the game's instructions are left out here)
 * them); eax / ecx / edx as the last call left them. */
void dpl_sched_outer(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4];
    const uint32_t ebx0 = c->r[3], esi0 = c->r[6], edi0 = c->r[7], ebp0 = c->r[5];
    sched_arg a = { c->r[1], DPL_SM32(E + 4u), DPL_SM32(E + 8u), 0u, 0u };
    c->r[4] = E - 0x24u;                                          /* the original's frame and saved registers */
    int more = 1;
    on_join(c);                                                   /* a mode-2 batch still in flight: join it first */
    if (dpl_tick_mode >= 2) {
        if (sched_on(c, &a)) more = 0;
        else ++dpl_tick_on_sync;
    }
    if (dpl_tick_mode >= 1 && more) {
        if (dpl_tick_run && dpl_tick_run(c, tick_batch, &a)) ++dpl_tick_batches;
        else { (void)sched_run(c, &a, 1); ++dpl_tick_inline; }
        more = a.stopped != 0u;                                   /* the batch ended the call: nothing left */
    }
    if (more) (void)sched_run(c, &a, 0);
    c->r[3] = ebx0; c->r[6] = esi0; c->r[7] = edi0; c->r[5] = ebp0;
    c->r[4] = E + 12u;                                            /* ret 8 */
}
