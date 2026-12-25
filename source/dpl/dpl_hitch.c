/* dpl_hitch.c - R443 (port, 11-15): HITCH LOG (the menu's DEBUG row HITCH LOG, key "hitch", default OFF): what the slow
 * frames' time went to. Logging only: it reads counters and writes nothing the game reads.
 *
 * A frame here is one frame start to the next: dpl_hitch_frame runs first in dpl_menu_frame_start, which
 * dpl_offload_frame_start calls from the coordinator's DplRenderFire (0x1DFEA0, the render timer's listener: inside the
 * main loop's timer advance, after the ticks, after the frame start's join of region N-1, before the render frame), on
 * core 0's game thread, once per timed main-loop iteration. There the log samples running totals (never reset) and keeps
 * the differences as the frame's record: in a ring of the last 256 frames (RAM, never written to a file), and in this
 * 5 s block's counts and 3 slowest frames.
 * A record's frame number is PAD RECORD / PAD REPLAY's, one count for both tools: dpl_pad_frame (vita/xk_os_vita_dpl.c,
 * read weakly at the sample). dpl_menu_frame_start calls dpl_hitch_frame before dpl_pad_frame_start's add (keep that
 * order), so the count read at the frame start that ends a frame is still that frame's: a "[hitch] ... (frame N)" line
 * and the pad's "(abs N)" lines name the same frame (pad_rec.txt's frame = N less the recording's start abs). Without the
 * pad's counter: this file's frame starts since boot less 1 (the same count). Every 5 s (the frame start's timed-block
 * pattern, kept here):
 *   [hitch] 5 s: 287 frames, over 100 ms 3, over 150 ms 1, over 300 ms 1; worst 412.3 ms; ...
 *   [hitch] 412 ms (frame 18234): io 280 (2 opens, slowest DRIVER4.L02 140), off cpu 292, game 120, ticks 6 | present ...
 * one line for each of the block's 3 slowest frames, slowest first: its 3 largest parts on core 0 (1 ms or more), its
 * tick count, then every field in ms (n/a: no counter for it in this build). Frames the options menu held, and frames
 * with a framework pause in them (the main loop's paused count), are left out of the counts and counted on their own.
 * Switched off before a block's 5 s, the frames kept since the last lines are printed the same way ("[hitch] off, the
 * last 2.3 s: ..."). Switched on, one "[hitch] on at frame N ..." line (N: the first frame recorded, the pad's number)
 * names the fields that have no counter now.
 *
 * The fields, each the frame's share of a running total. A total another thread adds to is counted in the frame in which
 * core 0 sampled it (the region's time: the region that finished before this frame start; the GPU's: the scenes whose
 * fragment work ended before it).
 *   wall          this frame start's clock minus the last one's (sceKernelGetProcessTimeWide). Exact.
 *   game          the run time of the host thread running the frame start (sceKernelGetThreadInfo runClocks: the guest
 *                 fiber holding the baton). Exact; n/a when the frame start ran on another fiber's thread than the last.
 *   off cpu       wall - game: the game thread blocked (waits, sleeps) or preempted on core 0.
 *   ticks         the game's own tick count [[0x33999C]+4] (0x134E50 adds one each state tick it runs). Exact; n/a when
 *                 the pointer is 0 or moved (front end, a level load). dt: the main loop's last dt (dpl_frame_dt_s), with
 *                 loops (the main loop's timed iterations, dpl_main_frames: 1 normally) and capped (dpl_main_capped).
 *   region wait   dpl_offload.c join_at(0), the frame start's wait for region N-1 (core 0). Exact.
 *   hand-off wait the hand-off's wait for the region before, SYNC TEST's too (core 0). Exact.
 *   other joins   the other region joins (early join, tick batch start, tick guard, order test). Exact.
 *   copies        the hand-off's publish + prepare (core 0). Exact.
 *   rg_join       the region guard's waits (dpl_offload_rg_join: the game thread, or the tick thread in its test modes).
 *   region        the regions' time on their thread (core 2 in OWN CORE; the render thread in modes 1 / 2).
 *   veh job wait / veh job join   decomp dpl_vehjob_us[3] / [4]: the vehicle job's join, its wait and its work (core 0).
 *   render wait   the game thread's wait for the render thread's frame before (dpl_render_vgl.c, GPU session): n/a until
 *                 it exports a never-reset total (dpl_render_frame_wait_cum_us).
 *   io            the game thread's file time (vita/xk_os_vita_dpl.c): reads (xk_os_read, the I/O mutex wait included),
 *                 opens, stats and writes (timed only while this log is on), and its waits for ASYNC ARCHIVE READS in
 *                 flight (dpl_asyncrd.c). Exact; with the count of opens and the slowest open's file name.
 *   audio lock    the game thread's dpl_audio mutex waits (R428's counter). Exact.
 *   pad           the real pad reads' time (dpl_pad_read_us, the game thread). Exact.
 *   gpu           gxm28's GPU time (the xgl_gputime thread): n/a until gxm exports a never-reset total (xgl_gputime_cum_us).
 * Cost: off, the switch's load and a branch a frame (and the frame count's add). On: a clock read, a thread-info call
 * and a few calls a frame, about 10-20 us; the opens / stats / writes' two clock reads each; the 5 s lines' formatting
 * (its time is printed in the next block's first line, and lands in the frame after the report). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "xk.h"
#include "dpl_menu.h"
#include "dpl_hitch.h"

void xk_os_log(const char *fmt, ...);
void xk_os_log_batch(const char *text, unsigned length) __attribute__((weak));   /* vita/xk_os_vita_dpl.c: dpl_log_write as is */

int dpl_hitch_log = 0;   /* menu HITCH LOG (dpl_menu.c, default 0): 0 off - one load a frame, nothing kept; 1 a record a frame
                          * in the ring and the [hitch] lines every 5 s. Logging only: nothing the game reads changes. */

/* the counters' owners (weak: a build without one prints n/a for its fields) */
extern uint32_t dpl_main_frames __attribute__((weak)), dpl_main_paused __attribute__((weak)), dpl_main_capped __attribute__((weak));
extern float dpl_frame_dt_s __attribute__((weak));               /* decomp dpl_mainloop_hle.c (the render's 5 s line zeroes the counts) */
extern uint64_t dpl_vehjob_us[6] __attribute__((weak));          /* decomp dpl_vehloop_par_hle.c: [3] the join's wait, [4] its work */
extern uint64_t dpl_pad_read_us __attribute__((weak));           /* vita/xk_os_vita_dpl.c */
extern uint32_t dpl_pad_frame __attribute__((weak));             /* vita/xk_os_vita_dpl.c: PAD RECORD's frame count (the records' numbers) */
extern uint64_t dpl_render_frame_wait_cum_us __attribute__((weak));   /* dpl_render_vgl.c (asked of the GPU session): never reset */
extern uint64_t xgl_gputime_cum_us __attribute__((weak));        /* gxm/xgl_core.c (asked of the GPU session): never reset */
extern int xgl_gputime_on(void) __attribute__((weak));
extern unsigned xd3d_frame(void) __attribute__((weak));          /* Xita xd3d.c: the Present count */
extern void dpl_offload_hitch_totals(dpl_hitch_offload_t *out) __attribute__((weak));
extern void xk_os_hitch_io(dpl_hitch_io_t *out) __attribute__((weak));
extern uint32_t xk_os_audio_lock_wait_us(void) __attribute__((weak));
extern uint64_t dpl_asyncrd_wait_us(void) __attribute__((weak));

#define HNA 0xFFFFFFFFu                  /* a field with no counter in this build, or not measurable this frame: n/a */
#define HT_NA 0xFFFFu                    /* ticks: n/a */
enum { HR_RING = 256 };
/* the timed fields, us; the first HV_TOP are core 0's parts a slow frame's line may name as its largest */
enum { HV_GAME, HV_OFFCPU, HV_FSJOIN, HV_HANDOFF, HV_JOINS, HV_PREP, HV_VJWAIT, HV_VJWORK, HV_RENDER, HV_IO, HV_AUDIO, HV_PAD,
       HV_RGJ, HV_TOP, HV_REGION = HV_TOP, HV_GPU, HV_READ, HV_OPEN, HV_STAT, HV_WRITE, HV_ASYNC, HV_SLOWOPEN, HV_N };
static const char *const k_hv[HV_TOP] = { "game", "off cpu", "region wait", "hand-off wait", "other joins", "copies", "veh job wait",
                                          "veh job join", "render wait", "io", "audio lock", "pad", "rg_join" };
enum { HF_MENU = 1, HF_PAUSED = 2, HF_CAPPED = 4, HF_FIBER = 8 };
typedef struct {
    uint32_t frame, present;             /* the frame it covers, PAD RECORD's number (hsamp.frame at its end); the Present count (xd3d_frame) */
    uint32_t wall_us, dt_us;             /* dt: dpl_frame_dt_s in us, HNA n/a */
    uint32_t v[HV_N];
    uint16_t ticks, opens, reads;        /* ticks HT_NA: n/a */
    uint8_t loops, flags, cls, mode;     /* cls: the renderer's frame class (0 game, 1 menu, 2 pause); mode: DRAW PASSES */
    char open_name[24];                  /* the slowest open's file */
} hrec;
typedef struct {
    uint64_t now, run, vjw, vjx, pad, rwait, gpu, async;
    uint32_t thid, mframes, mpaused, mcapped, tick_p, tick, audio, present;
    uint32_t frame;                      /* the frame this frame start ends: dpl_pad_frame (before its add), or g_frame_no - 1 */
    int run_ok;
    dpl_hitch_offload_t off;
    dpl_hitch_io_t io;
} hsamp;

static hrec g_ring[HR_RING];
static uint32_t g_ring_n, g_ring_first;  /* records written since boot; the first of this time on */
static uint32_t g_frame_no;              /* frame starts since boot (counted with the log off too): the frame number without dpl_pad_frame */
static int g_on;                         /* the last frame start had the log on: g_last is its sample */
static int g_menu_note;                  /* dpl_hitch_menu_ran since the last frame start */
static hsamp g_last;
static uint64_t g_next_us;
static uint32_t g_report_us;             /* the last report's own time */
static uint32_t g_info_fails, g_info_err;
static struct {
    uint32_t frames, menu, paused, over[3], worst_us, info_fails;
    hrec top[3];
    uint32_t top_at[3];                  /* each one's record number (its ring slot, while it lasts) */
    unsigned ntop;
} g_blk;

void dpl_hitch_menu_ran(void) { g_menu_note = 1; }

static void sample(hsamp *s)
{
    memset(s, 0, sizeof *s);
    s->now = sceKernelGetProcessTimeWide();
    /* the ending frame's number, the pad tool's (its add comes after this call in dpl_menu_frame_start); else the same count here */
    s->frame = &dpl_pad_frame ? __atomic_load_n(&dpl_pad_frame, __ATOMIC_RELAXED) : g_frame_no - 1u;
    s->thid = (uint32_t)sceKernelGetThreadId();
    {   SceKernelThreadInfo ti;
        memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
        const int r = sceKernelGetThreadInfo((SceUID)s->thid, &ti);
        if (r >= 0) { s->run = ti.runClocks; s->run_ok = 1; }
        else {
            ++g_blk.info_fails; g_info_err = (uint32_t)r;
            if (g_info_fails++ < 3)
                xk_os_log("[fail] [hitch] sceKernelGetThreadInfo(0x%08X) 0x%08X: no game time for this frame and the next\n", s->thid, (unsigned)r);
        }
    }
    if (&dpl_main_frames) s->mframes = __atomic_load_n(&dpl_main_frames, __ATOMIC_RELAXED);
    if (&dpl_main_paused) s->mpaused = __atomic_load_n(&dpl_main_paused, __ATOMIC_RELAXED);
    if (&dpl_main_capped) s->mcapped = __atomic_load_n(&dpl_main_capped, __ATOMIC_RELAXED);
    {   const uint32_t tp = X_M32(0x0033999Cu);   /* the game's tick count's holder ([[0x33999C]+4], 0x134E50) */
        if (tp) { s->tick_p = tp; s->tick = X_M32(tp + 4u); } }
    if (dpl_offload_hitch_totals) dpl_offload_hitch_totals(&s->off);
    if (dpl_vehjob_us) { s->vjw = dpl_vehjob_us[3]; s->vjx = dpl_vehjob_us[4]; }
    if (&dpl_pad_read_us) s->pad = dpl_pad_read_us;
    if (&dpl_render_frame_wait_cum_us) s->rwait = __atomic_load_n(&dpl_render_frame_wait_cum_us, __ATOMIC_RELAXED);
    if (&xgl_gputime_cum_us) s->gpu = __atomic_load_n(&xgl_gputime_cum_us, __ATOMIC_RELAXED);
    if (xk_os_hitch_io) xk_os_hitch_io(&s->io);        /* (takes the slowest open: the next call starts again) */
    if (xk_os_audio_lock_wait_us) s->audio = xk_os_audio_lock_wait_us();
    if (dpl_asyncrd_wait_us) s->async = dpl_asyncrd_wait_us();
    if (xd3d_frame) s->present = xd3d_frame();
}
static uint32_t us32(uint64_t d) { return d >= HNA ? HNA - 1u : (uint32_t)d; }
static uint32_t count_d(uint32_t cur, uint32_t last) { return cur >= last ? cur - last : cur; }   /* (zeroed by the render's 5 s line) */
static void make(hrec *r, const hsamp *s, const hsamp *l)
{
    memset(r, 0, sizeof *r);
    for (unsigned i = 0; i < HV_N; ++i) r->v[i] = HNA;
    r->frame = s->frame; r->present = s->present;
    r->wall_us = us32(s->now - l->now);
    if (&dpl_frame_dt_s) { const float dt = dpl_frame_dt_s; r->dt_us = dt >= 0.0f && dt < 4000.0f ? (uint32_t)(dt * 1e6f) : HNA; }
    else r->dt_us = HNA;
    {   const uint32_t n = count_d(s->mframes, l->mframes);
        r->loops = (uint8_t)(n > 255u ? 255u : n); }
    if (count_d(s->mpaused, l->mpaused)) r->flags |= HF_PAUSED;
    if (count_d(s->mcapped, l->mcapped)) r->flags |= HF_CAPPED;
    r->ticks = s->tick_p && s->tick_p == l->tick_p && s->tick - l->tick < HT_NA ? (uint16_t)(s->tick - l->tick) : (uint16_t)HT_NA;
    if (s->run_ok && l->run_ok && s->thid == l->thid) {
        r->v[HV_GAME] = us32(s->run - l->run);
        r->v[HV_OFFCPU] = r->wall_us > r->v[HV_GAME] ? r->wall_us - r->v[HV_GAME] : 0u;
    } else if (s->thid != l->thid) r->flags |= HF_FIBER;
    if (dpl_offload_hitch_totals) {
        const dpl_hitch_offload_t *a = &s->off, *b = &l->off;
        r->v[HV_FSJOIN] = us32(a->fs_join_us - b->fs_join_us);
        r->v[HV_HANDOFF] = us32(a->handoff_wait_us - b->handoff_wait_us);
        {   const uint64_t j = a->join_us - b->join_us, f = a->fs_join_us - b->fs_join_us;
            r->v[HV_JOINS] = us32(j > f ? j - f : 0u); }
        r->v[HV_PREP] = us32(a->prep_us - b->prep_us);
        r->v[HV_RGJ] = us32(a->rgj_us - b->rgj_us);
        r->v[HV_REGION] = a->region_us - b->region_us;   /* (32-bit, wraps: the difference is right) */
        if (r->v[HV_REGION] == HNA) r->v[HV_REGION] = HNA - 1u;
        r->mode = (uint8_t)a->mode;
    }
    if (dpl_vehjob_us) { r->v[HV_VJWAIT] = us32(s->vjw - l->vjw); r->v[HV_VJWORK] = us32(s->vjx - l->vjx); }
    if (&dpl_render_frame_wait_cum_us) r->v[HV_RENDER] = us32(s->rwait - l->rwait);
    if (xk_os_hitch_io) {
        const dpl_hitch_io_t *a = &s->io, *b = &l->io;
        r->v[HV_READ] = us32(a->read_us - b->read_us); r->v[HV_OPEN] = us32(a->open_us - b->open_us);
        r->v[HV_STAT] = us32(a->stat_us - b->stat_us); r->v[HV_WRITE] = us32(a->write_us - b->write_us);
        r->v[HV_ASYNC] = dpl_asyncrd_wait_us ? us32(s->async - l->async) : 0u;
        r->v[HV_IO] = us32((uint64_t)r->v[HV_READ] + r->v[HV_OPEN] + r->v[HV_STAT] + r->v[HV_WRITE] + r->v[HV_ASYNC]);
        {   const uint32_t o = a->opens - b->opens, n = a->reads - b->reads;
            r->opens = (uint16_t)(o > 0xFFFFu ? 0xFFFFu : o); r->reads = (uint16_t)(n > 0xFFFFu ? 0xFFFFu : n); }
        if (a->slow_us) { r->v[HV_SLOWOPEN] = a->slow_us; snprintf(r->open_name, sizeof r->open_name, "%s", a->slow_name); }
    }
    if (xk_os_audio_lock_wait_us) r->v[HV_AUDIO] = s->audio - l->audio;   /* (32-bit, wraps) */
    if (r->v[HV_AUDIO] == HNA && xk_os_audio_lock_wait_us) r->v[HV_AUDIO] = HNA - 1u;
    if (&dpl_pad_read_us) r->v[HV_PAD] = us32(s->pad - l->pad);
    if (&xgl_gputime_cum_us && (!xgl_gputime_on || xgl_gputime_on())) r->v[HV_GPU] = us32(s->gpu - l->gpu);
    {   const int c = dpl_render_get(DPL_RS_FRAME);
        r->cls = (uint8_t)(c >= 0 && c <= 2 ? c : 3); }
    if (g_menu_note) { r->flags |= HF_MENU; g_menu_note = 0; }
}

static void block_reset(void) { memset(&g_blk, 0, sizeof g_blk); }
static void block_add(const hrec *r, uint32_t at)
{
    if (r->flags & HF_MENU) { ++g_blk.menu; return; }
    if (r->flags & HF_PAUSED) { ++g_blk.paused; return; }
    ++g_blk.frames;
    if (r->wall_us > 100000u) ++g_blk.over[0];
    if (r->wall_us > 150000u) ++g_blk.over[1];
    if (r->wall_us > 300000u) ++g_blk.over[2];
    if (r->wall_us > g_blk.worst_us) g_blk.worst_us = r->wall_us;
    unsigned k = g_blk.ntop < 3u ? g_blk.ntop : 3u;   /* the 3 slowest, slowest first */
    while (k > 0 && g_blk.top[k - 1].wall_us < r->wall_us) {
        if (k < 3u) { g_blk.top[k] = g_blk.top[k - 1]; g_blk.top_at[k] = g_blk.top_at[k - 1]; }
        --k;
    }
    if (k < 3u) {
        g_blk.top[k] = *r; g_blk.top_at[k] = at;
        if (g_blk.ntop < 3u) ++g_blk.ntop;
    }
}

static unsigned put(char *b, unsigned at, unsigned cap, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static unsigned put(char *b, unsigned at, unsigned cap, const char *fmt, ...)
{
    if (at >= cap) return at;
    va_list ap; va_start(ap, fmt);
    const int n = vsnprintf(b + at, cap - at, fmt, ap);
    va_end(ap);
    return n < 0 ? at : at + (unsigned)n >= cap ? cap - 1u : at + (unsigned)n;
}
static const char *ms(char *t, unsigned cap, uint32_t us)
{
    if (us == HNA) snprintf(t, cap, "n/a");
    else snprintf(t, cap, "%.1f", (double)us / 1000.0);
    return t;
}
static __attribute__((noinline)) void frame_line(const hrec *r, uint32_t at)   /* (its 1 KB line only while it prints) */
{
    char b[1024]; unsigned o = 0; const unsigned cap = sizeof b;
    char t[HV_N][16];
    o = put(b, o, cap, "[xk] [hitch] %u ms (frame %u):", (r->wall_us + 500u) / 1000u, r->frame);   /* ("[xk] ": as xk_os_log's) */
    {   /* its 3 largest parts on core 0, 1 ms or more */
        unsigned pick[3], np = 0;
        for (unsigned n = 0; n < 3u; ++n) {
            unsigned best = HV_TOP;
            for (unsigned i = 0; i < HV_TOP; ++i) {
                if (r->v[i] == HNA || r->v[i] < 1000u) continue;
                int taken = 0;
                for (unsigned j = 0; j < np; ++j) taken |= pick[j] == i;
                if (!taken && (best == HV_TOP || r->v[i] > r->v[best])) best = i;
            }
            if (best == HV_TOP) break;
            pick[np++] = best;
        }
        for (unsigned j = 0; j < np; ++j) {
            const unsigned i = pick[j];
            o = put(b, o, cap, "%s %s %u", j ? "," : "", k_hv[i], (r->v[i] + 500u) / 1000u);
            if (i == HV_IO && r->opens && r->open_name[0])
                o = put(b, o, cap, " (%u open%s, slowest %s %u)", r->opens, r->opens == 1 ? "" : "s", r->open_name, (r->v[HV_SLOWOPEN] + 500u) / 1000u);
            else if (i == HV_IO) o = put(b, o, cap, " (%u reads)", r->reads);
        }
        o = put(b, o, cap, "%s ticks ", np ? "," : "");
        if (r->ticks == HT_NA) o = put(b, o, cap, "n/a"); else o = put(b, o, cap, "%u", r->ticks);
        if (r->flags & HF_CAPPED) o = put(b, o, cap, " (capped)");
    }
    o = put(b, o, cap, " | present %u, dt %s ms, loops %u, %s, passes mode %u%s", r->present, ms(t[0], sizeof t[0], r->dt_us), r->loops,
            r->cls == 0 ? "in game" : r->cls == 1 ? "game menu" : r->cls == 2 ? "pause menu" : "class ?", r->mode,
            r->flags & HF_FIBER ? ", another fiber (no game time)" : "");
    {   /* the two frames before it, while the ring holds them (this time on) */
        unsigned shown = 0;
        for (uint32_t k = 2; k >= 1u; --k) {
            if (at < g_ring_first + k || g_ring_n - (at - k) > HR_RING) continue;
            const hrec *p = &g_ring[(at - k) % HR_RING];
            o = put(b, o, cap, "%s %u%s", shown++ ? "" : ", before:", (p->wall_us + 500u) / 1000u,
                    p->flags & HF_MENU ? " (options menu)" : p->flags & HF_PAUSED ? " (framework pause)" : "");
        }
        if (shown) o = put(b, o, cap, " ms");
    }
    for (unsigned i = 0; i < HV_N; ++i) ms(t[i], sizeof t[i], r->v[i]);
    o = put(b, o, cap, "; game %s, off cpu %s, region wait %s, region %s, hand-off wait %s, other joins %s, copies %s, veh job wait %s, "
            "veh job join %s, render wait %s, io %s (reads %u in %s, opens %u in %s", t[HV_GAME], t[HV_OFFCPU], t[HV_FSJOIN], t[HV_REGION],
            t[HV_HANDOFF], t[HV_JOINS], t[HV_PREP], t[HV_VJWAIT], t[HV_VJWORK], t[HV_RENDER], t[HV_IO], r->reads, t[HV_READ], r->opens, t[HV_OPEN]);
    if (r->open_name[0]) o = put(b, o, cap, ", slowest %s %s", r->open_name, t[HV_SLOWOPEN]);
    o = put(b, o, cap, ", stats %s, writes %s, async waits %s), audio lock %s, pad %s, rg_join %s, gpu %s\n", t[HV_STAT], t[HV_WRITE],
            t[HV_ASYNC], t[HV_AUDIO], t[HV_PAD], t[HV_RGJ], t[HV_GPU]);
    if (o >= cap - 1u) { static const char k_cut[] = " [TRUNC]\n"; memcpy(b + cap - sizeof k_cut, k_cut, sizeof k_cut); o = cap - 1u; }   /* (never cut silently) */
    /* the line is longer than xk_os_log's 512-byte buffer (its second format goes to the heap): one copy into the log ring */
    if (xk_os_log_batch) xk_os_log_batch(b, o);
    else xk_os_log("%s", b + 5);
}
/* the block's lines: every 5 s ("5 s"), or what was kept when the log is switched off before its 5 s ("off, the last N s") */
static __attribute__((noinline)) void report(const char *what)
{
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    xk_os_log("[hitch] %s: %u frames, over 100 ms %u, over 150 ms %u, over 300 ms %u; worst %.1f ms; left out: %u held by the options "
              "menu, %u with a framework pause; ring %u frames; last report %u us\n", what, g_blk.frames, g_blk.over[0], g_blk.over[1],
              g_blk.over[2], g_blk.worst_us / 1000.0, g_blk.menu, g_blk.paused, (unsigned)HR_RING, g_report_us);
    if (g_blk.info_fails)
        xk_os_log("[fail] [hitch] sceKernelGetThreadInfo failed %u times in 5 s (last 0x%08X): those frames have no game time\n",
                  g_blk.info_fails, g_info_err);
    for (unsigned i = 0; i < g_blk.ntop; ++i) frame_line(&g_blk.top[i], g_blk.top_at[i]);
    g_report_us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
}
/* the log switched on: this frame start's sample is the baseline (no record), the block starts */
static void start(const hsamp *s)
{
    g_last = *s; g_on = 1; g_menu_note = 0;
    g_ring_first = g_ring_n;
    block_reset();
    g_next_us = s->now + 5000000u;
    char na[240]; unsigned o = 0; na[0] = 0;
#define NA(text) (o = put(na, o, sizeof na, "%s%s", o ? "; " : " ", (text)))
    if (!dpl_offload_hitch_totals) NA("region wait, region, hand-off wait, other joins, copies, rg_join (dpl_offload_hitch_totals)");
    if (!dpl_vehjob_us) NA("veh job (dpl_vehjob_us)");
    if (!&dpl_render_frame_wait_cum_us) NA("render wait (dpl_render_frame_wait_cum_us)");
    if (!xk_os_hitch_io) NA("io (xk_os_hitch_io)");
    if (!xk_os_audio_lock_wait_us) NA("audio lock (xk_os_audio_lock_wait_us)");
    if (!&dpl_pad_read_us) NA("pad (dpl_pad_read_us)");
    if (!&xgl_gputime_cum_us) NA("gpu (xgl_gputime_cum_us)");
    else if (xgl_gputime_on && !xgl_gputime_on()) NA("gpu (GPU TIME off)");
    if (!s->tick_p) NA("ticks (no tick count yet)");
#undef NA
    /* the first record covers the frame starting now: the pad tool's number for it is this sample's + 1 */
    xk_os_log("[hitch] on at frame %u (present %u; frames numbered as PAD RECORD's abs): a record a frame (ring %u), the [hitch] "
              "lines every 5 s; n/a now:%s\n", s->frame + 1u, s->present, (unsigned)HR_RING, o ? na : " none");
}
/* the log switched off: the block kept since the last 5 s lines, printed now (nothing else; the next on starts afresh) */
static __attribute__((noinline)) void stop(void)
{
    g_on = 0;
    const uint64_t now = sceKernelGetProcessTimeWide(), from = g_next_us - 5000000u;
    char what[48];
    snprintf(what, sizeof what, "off, the last %.1f s", now > from ? (double)(now - from) / 1e6 : 0.0);
    if (g_blk.frames || g_blk.menu || g_blk.paused) report(what);
}

/* the log on: this frame's record (out of line, so the frame start's off path stays a load and a branch) */
static __attribute__((noinline)) void frame_on(void)
{
    hsamp s;
    sample(&s);
    if (!g_on) { start(&s); return; }
    const uint32_t at = g_ring_n++;
    hrec *r = &g_ring[at % HR_RING];
    make(r, &s, &g_last);
    block_add(r, at);
    g_last = s;
    if (s.now >= g_next_us) {                    /* the 5 s block (the frame start's timed-block pattern) */
        report("5 s");
        block_reset();
        g_next_us = s.now + 5000000u;
    }
}
void dpl_hitch_frame(void)
{
    ++g_frame_no;
    if (__builtin_expect(!dpl_hitch_log, 1)) { if (__builtin_expect(g_on, 0)) stop(); return; }
    frame_on();
}
