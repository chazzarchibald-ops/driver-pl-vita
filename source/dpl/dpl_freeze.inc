/* dpl_freeze.inc - FREEZE REPORT (port, 2026-12-24; included at the end of dpl_cores.c, which has the thread tables).
 *
 * R484 froze on the user's Vita (12-24 14:29) with the log and music threads still running, and nothing in dpl.log said what
 * the game or the render thread waited for. The log thread now calls dpl_freeze_tick() on each round. When the render
 * ring has not moved for FREEZE_S seconds (no present recorded or executed, no record finished) it writes, once a second later:
 * the ring's state with the record the render thread is inside, and each of our threads' state - its wait type and id, the
 * name of the semaphore / mutex / event flag it waits on, its core and the time it ran in that second. The port's own
 * menu keeps the ring moving (rq_call), so it is not a stop. When frames come again it says so.
 *
 * REV 2 (the coordinator's list): also the draw thread's region / sort / copy counts, each parallel worker's go and done counts, the
 * GPU's last scene (GPU TIME's notification), the display queue's flips and the display's vblanks over that second, and one line that
 * says who has not finished. The game's file reads count as movement (a load), and a gap in the log thread's own clock (sleep mode)
 * starts the count again. The light cache lock has no owner word a reader could see: a thread that waits for it SPINS, so it shows as
 * "ran ~1000000 us".
 *
 * It only reads, takes no lock and touches no guest memory. Cost while the game runs: a few loads and a compare a second, on the log
 * thread. Two reports a stop at most (FREEZE_S and FREEZE2_S: compare them - the same counts stand still, others crawl), six a boot.
 *
 * FREEZE TEST (menu row "freezetest", an action): 1 the render thread, 2 the draw thread stands still for 25 s, once. */
#include <psp2/display.h>
#include <psp2/kernel/threadmgr/semaphore.h>
#include <psp2/kernel/threadmgr/mutex.h>
#include <psp2/kernel/threadmgr/eventflag.h>

void dpl_render_progress(uint32_t out[8]) __attribute__((weak));   /* dpl_render_vgl.c: the ring's counters */
void xgl_freeze_state(uint32_t out[6]) __attribute__((weak));      /* gxm/xgl_core.c: frame, flips, scenes queued / done, the value waited for / there */
void dpl_offload_freeze_state(uint32_t out[6]) __attribute__((weak));   /* dpl_offload.c: regions posted / done, sorts posted / done, copies posted / taken */
int dpl_par_freeze_state(unsigned k, uint32_t out[7]) __attribute__((weak));   /* dpl_par.c: worker k's thread, go, go2, done (posted / taken); 0: no such worker */
uint32_t xk_io_game_reads(void) __attribute__((weak));             /* vita/xk_os_vita_dpl.c: the game thread's reads and opens so far */

#define FREEZE_S  8u
#define FREEZE2_S 20u
#define FREEZE_REPORTS 6

static uint64_t fz_at, fz_last, fz_snap;         /* the last movement; the last look; the run times' reading (0: none) */
static uint32_t fz_was[6], fz_flips0;
static int fz_vc0;
static int fz_reports, fz_this, fz_have;         /* reports this boot / this stop; fz_was is filled */
static uint64_t fz_run_w[MAX_WATCHED], fz_run_r[MAX_WRAPPED], fz_run_q;

static int fz_info(int thid, SceKernelThreadInfo *i) { memset(i, 0, sizeof *i); i->size = sizeof *i; return sceKernelGetThreadInfo(thid, i); }

/* "sema xk_rq_frame 0", "mutex dpl_log 1 owner 40010003" ... or "" when the id is none of the three kinds */
static void fz_object(int id, char *out, unsigned cap)
{
    out[0] = 0;
    if (id <= 0) return;
    {   SceKernelSemaInfo s; memset(&s, 0, sizeof s); s.size = sizeof s;
        if (sceKernelGetSemaInfo(id, &s) >= 0) { snprintf(out, cap, " sema %.31s count %d", s.name, (int)s.currentCount); return; } }
    {   SceKernelMutexInfo m; memset(&m, 0, sizeof m); m.size = sizeof m;
        if (sceKernelGetMutexInfo(id, &m) >= 0) { snprintf(out, cap, " mutex %.31s count %d owner %X", m.name, (int)m.currentCount, (unsigned)m.currentOwnerId); return; } }
    {   SceKernelEventFlagInfo f; memset(&f, 0, sizeof f); f.size = sizeof f;
        if (sceKernelGetEventFlagInfo(id, &f) >= 0) snprintf(out, cap, " event flag %.31s %08X", f.name, (unsigned)f.currentPattern); }
}

static void fz_thread(const char *name, int thid, uint64_t run0)
{
    SceKernelThreadInfo i;
    const int r = fz_info(thid, &i);
    if (r < 0) { CLOG("  %.31s/%X: sceKernelGetThreadInfo 0x%08X\n", name, (unsigned)thid, (unsigned)r); return; }
    char o[96]; fz_object(i.waitId, o, sizeof o);
    CLOG("  %.31s/%X: status %X, wait type %X id %X%s, core %d, priority %d, ran %u us in the last second, %u ms in all\n", name, (unsigned)thid,
         (unsigned)i.status, (unsigned)i.waitType, (unsigned)i.waitId, o, (int)i.lastExecutedCpuId, (int)i.currentPriority,
         (unsigned)(i.runClocks - run0), (unsigned)(i.runClocks / 1000u));
}

/* print 0: read each thread's run time; 1: the lines */
static void fz_threads(int print)
{
    SceKernelThreadInfo i;
    const int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE);
    for (int k = 0; k < n && k < MAX_WATCHED; ++k) {
        if (!__atomic_load_n(&g_w[k].ready, __ATOMIC_ACQUIRE)) continue;
        if (print) fz_thread(g_w[k].name, g_w[k].thid, fz_run_w[k]);
        else fz_run_w[k] = fz_info(g_w[k].thid, &i) >= 0 ? i.runClocks : 0;
    }
    for (int k = 0; k < MAX_WRAPPED; ++k) {
        if (__atomic_load_n(&g_wr[k].state, __ATOMIC_ACQUIRE) != WR_LIVE) continue;
        int twice = 0;
        for (int j = 0; j < n && j < MAX_WATCHED; ++j) twice |= __atomic_load_n(&g_w[j].ready, __ATOMIC_ACQUIRE) && g_w[j].thid == g_wr[k].thid;
        if (twice) continue;
        if (!print) { fz_run_r[k] = fz_info(g_wr[k].thid, &i) >= 0 ? i.runClocks : 0; continue; }
        if (fz_info(g_wr[k].thid, &i) < 0) continue;   /* it ended: THREAD DETAIL drops such slots, only when it is on */
        fz_thread(g_wr[k].name, g_wr[k].thid, fz_run_r[k]);
    }
    if (&xgl_dq_thid) {
        const int t = __atomic_load_n(&xgl_dq_thid, __ATOMIC_RELAXED);
        if (t > 0) { if (print) fz_thread("display queue", t, fz_run_q); else fz_run_q = fz_info(t, &i) >= 0 ? i.runClocks : 0; }
    }
}

volatile int dpl_freeze_test;                    /* the menu's FREEZE TEST: 1 render thread, 2 draw thread; back to 0 when taken */
void dpl_freeze_hold(int who)                    /* on the thread that is to stand still (exec_present, region_rt) */
{
    if (!__atomic_compare_exchange_n(&dpl_freeze_test, &who, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    CLOG("FREEZE TEST: the %s thread stands still for 25 s now, on purpose\n", who == 1 ? "render" : "draw");
    sceKernelDelayThread(25u * 1000000u);
    CLOG("FREEZE TEST: over\n");
}

/* The other counters, and who has not finished: the GPU before the render thread before the draw thread before a job */
static void fz_state(const uint32_t *p)
{
    uint32_t g[6] = { 0 }, o[6] = { 0 }, w[7];
    char who[96]; snprintf(who, sizeof who, "nothing is owed to core 0: the game's own thread stands or loops");
    int found = 0;
    if (xgl_freeze_state) {
        xgl_freeze_state(g);
        const int gpu = g[2] != g[3] && (int32_t)(g[5] - g[4]) < 0;
        CLOG("  GPU: frame %u, scenes queued %u done %u, waits for value %u, there %u%s; display: %u flips, %d vblanks in the last second\n", g[0], g[2], g[3],
             g[4], g[5], gpu ? " (NOT DONE)" : g[2] != g[3] ? " (done, the timer thread has not run)" : "", g[1] - fz_flips0, sceDisplayGetVcount() - fz_vc0);
        if (gpu) { snprintf(who, sizeof who, "the GPU has not finished a scene"); found = 1; }
    }
    if (!found && p[3] != p[4]) { snprintf(who, sizeof who, "the render thread is inside a record"); found = 1; }
    if (dpl_offload_freeze_state) {
        dpl_offload_freeze_state(o);
        CLOG("  draw thread: regions posted %u done %u, early sorts posted %u done %u, early copies posted %u taken %u\n", o[0], o[1], o[2], o[3], o[4], o[5]);
        if (!found && (o[0] != o[1] || o[2] != o[3])) { snprintf(who, sizeof who, "the draw thread has not finished its %s", o[0] != o[1] ? "region" : "sort"); found = 1; }
    }
    for (unsigned k = 0; dpl_par_freeze_state && k < 8u && dpl_par_freeze_state(k, w); ++k) {
        CLOG("  worker %u (thread %X): go %u / %u, second go %u / %u, done %u / %u (posted / taken)\n", k, w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
        if (!found && w[1] != w[5]) { snprintf(who, sizeof who, "worker %u has not finished its job", k); found = 1; }
    }
    CLOG("  WHO: %s\n", who);
}

void dpl_freeze_tick(void)                       /* the log thread, outside its locks, up to a few times a second */
{
    if (!dpl_render_progress) return;
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (now - fz_last < 1000000u) return;
    if (fz_last && now - fz_last > 5000000u) fz_at = now;   /* this thread stood still too: sleep mode, not a stop of the game alone */
    fz_last = now;
    uint32_t p[8] = { 0 }, m[6];
    dpl_render_progress(p);
    if (!p[0]) return;                           /* no frame yet: the boot */
    memcpy(m, p, 5 * sizeof m[0]); m[5] = xk_io_game_reads ? xk_io_game_reads() : 0;
    if (!fz_have || memcmp(m, fz_was, sizeof fz_was)) {
        if (fz_this) CLOG("FREEZE REPORT: frames again after %u s (frame %u)\n", (unsigned)((now - fz_at) / 1000000u), p[0]);
        memcpy(fz_was, m, sizeof fz_was); fz_have = 1; fz_at = now; fz_this = 0; fz_snap = 0;
        return;
    }
    const unsigned s = (unsigned)((now - fz_at) / 1000000u);
    if (fz_reports >= FREEZE_REPORTS || fz_this >= 2 || s < (fz_this ? FREEZE2_S : FREEZE_S)) return;
    if (!fz_snap) {
        uint32_t g[6] = { 0 };
        if (xgl_freeze_state) xgl_freeze_state(g);
        fz_flips0 = g[1]; fz_vc0 = sceDisplayGetVcount();
        fz_threads(0); fz_snap = now; return;
    }   /* the lines a second later, with what each ran meanwhile */
    ++fz_reports; ++fz_this; fz_snap = 0;
    CLOG("FREEZE REPORT %d: no frame for %u s and no file read by the game: frame %u, presents recorded %u done %u, ring head %u tail %u%s, "
         "inside the record of function dpl_render_progress%+d, regions posted %u done %u\n", fz_reports, s, p[0], p[1], p[2], p[3], p[4],
         p[3] == p[4] ? " (empty: the render thread has nothing to do)" : "", (int)(int32_t)p[5], p[6], p[7]);
    fz_state(p);
    fz_threads(1);
}
