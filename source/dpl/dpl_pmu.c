/* dpl_pmu.c - the Cortex-A9 performance counters of every port thread (the coordinator 10-30: "libperf PMU: YES").
 *
 * bythos14's libperf (MIT, github.com/bythos14/libperf) re-implements Sony's ScePerf for retail firmware: a kernel
 * plugin (ur0:tai/libperf.skprx: the per-thread PMU syscalls, two dipsw checks in SceProcessmgr patched) and a user
 * module (ur0:tai/libperf.suprx: the ScePerf exports; its module_start turns the PMU on for this process). Neither is
 * in tai's config.txt: the port loads both itself, at boot, only when options.txt has PMU COUNTERS on - before any
 * port thread exists, since only threads made after the user module's start get the process's PMU setup. So the row
 * takes effect at the next boot. Linked against the SDK's ScePerf weak stub: without the modules the game is as before.
 *
 * Once a frame (dpl_pmu_frame, game thread, from dpl_menu_frame): every thread dpl_cores_list knows gets the set's six
 * events + the cycle counter selected and started the first time it is seen (by its id, from this thread: the
 * kernel keeps each thread's counters in its context); every 5 s each one's deltas go in the log. The 32-bit
 * counters wrap at 8.6 s of a thread's own run time at 500 MHz, so one 5 s delta never wraps twice. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/perf.h>
#include <taihen.h>
#include "dpl_safefile.h"   /* ideas_1129 SAFE SAVE (vita/): options.txt read as the menu reads it (.bak / .tmp) */

void xk_os_log(const char *fmt, ...);
int dpl_cores_list(int *thid, const char **name, int max) __attribute__((weak));   /* dpl_cores.c */
#define PLOG(...) xk_os_log("[pmu] " __VA_ARGS__)

#define PMU_KERNEL "ur0:tai/libperf.skprx"
#define PMU_USER   "ur0:tai/libperf.suprx"
#define PMU_OPTIONS "ux0:data/DPLVita/options.txt"
#define PMU_CCNT 0x1F

int dpl_pmu = 0;         /* menu PMU COUNTERS: 0 off, 1-3 the event set (applied at the next boot for the load) */
static int g_loaded;     /* the user module started: the ScePerf calls are live */
static int g_set;        /* the set the threads were started with (0: none yet) */

/* six events a set; [0] is always instructions so every set has an IPC */
static const uint8_t k_ev[3][6] = {
    { 0x68, 0x03, 0x01, 0x61, 0x62, 0x10 },   /* 1 CORE: instructions, L1D refill, L1I refill, D-side stall cyc, main TLB stall cyc, branch miss */
    { 0x68, 0x50, 0x51, 0x05, 0x02, 0x60 },   /* 2 MEMORY: coherent linefill miss / hit (other core's L1), data / instruction micro-TLB refill, I-side stall cyc */
    { 0x68, 0x73, 0x74, 0x81, 0x86, 0x64 },   /* 3 SYNC: VFP / NEON instructions, write-to-memory stall cyc, DMB stall cyc, failed STREX */
};

enum { PMU_THREADS = 24 };
typedef struct { int thid; int set; uint32_t c[7]; uint64_t t; } pmu_thread_t;   /* c[0..5] events, c[6] cycles */
static pmu_thread_t g_th[PMU_THREADS];
static int g_nth;

static int opt_saved_on(void)
{
    char buf[8192];
    if (dpl_safe_read(PMU_OPTIONS, buf, sizeof buf, NULL, NULL) <= 0) return 0;   /* ideas_1129 SAFE SAVE: as options_load */
    for (const char *p = buf; (p = strstr(p, "pmu=")); p += 4)
        if (p == buf || p[-1] == '\n') return p[4] >= '1' && p[4] <= '3' ? p[4] - '0' : 0;
    return 0;
}

/* main(), before the first port thread: load the two modules when the saved row is on */
void dpl_pmu_boot(void)
{
    const int want = opt_saved_on();
    if (!want) return;
    const SceUID k = taiLoadStartKernelModule(PMU_KERNEL, 0, NULL, 0);   /* a second run in the same boot: already loaded */
    int st = 0;
    const SceUID u = sceKernelLoadStartModule(PMU_USER, 0, NULL, 0, NULL, &st);
    g_loaded = u >= 0 && st >= 0;
    if (g_loaded) PLOG("libperf loaded: kernel %s 0x%08X, user module 0x%08X (set %d at boot)\n", PMU_KERNEL, (unsigned)k, (unsigned)u, want);
    else PLOG("[fail] libperf not loaded: kernel %s 0x%08X, user %s 0x%08X status 0x%08X - counters off this run\n",
              PMU_KERNEL, (unsigned)k, PMU_USER, (unsigned)u, (unsigned)st);
}

static int thread_start(pmu_thread_t *t, int set)
{
    const uint8_t *ev = k_ev[set - 1];
    int r = scePerfArmPmonStop(t->thid);
    for (int i = 0; i < 6 && r >= 0; ++i) r = scePerfArmPmonSelectEvent(t->thid, (SceUInt32)i, ev[i]);
    if (r >= 0) r = scePerfArmPmonReset(t->thid);
    if (r >= 0) r = scePerfArmPmonStart(t->thid);
    memset(t->c, 0, sizeof t->c);
    t->set = r >= 0 ? set : 0;
    t->t = sceKernelGetProcessTimeWide();
    return r;
}

static int thread_read(const pmu_thread_t *t, uint32_t c[7])
{
    int r = 0;
    for (int i = 0; i < 6 && r >= 0; ++i) r = scePerfArmPmonGetCounterValue(t->thid, (SceUInt32)i, &c[i]);
    if (r >= 0) r = scePerfArmPmonGetCounterValue(t->thid, PMU_CCNT, &c[6]);
    return r;
}

static pmu_thread_t *thread_slot(int thid)
{
    for (int i = 0; i < g_nth; ++i) if (g_th[i].thid == thid) return &g_th[i];
    if (g_nth >= PMU_THREADS) return NULL;
    pmu_thread_t *t = &g_th[g_nth++];
    memset(t, 0, sizeof *t); t->thid = thid;
    return t;
}

static void report(int th, const char *name, pmu_thread_t *t)
{
    uint32_t c[7];
    const int r = thread_read(t, c);
    if (r < 0) { PLOG("[fail] %s (%08X): counters not read 0x%08X\n", name, (unsigned)th, (unsigned)r); t->set = 0; return; }
    uint32_t d[7];
    for (int i = 0; i < 7; ++i) d[i] = c[i] - t->c[i];   /* one wrap at most in 5 s */
    memcpy(t->c, c, sizeof t->c);
    const double cyc = d[6], ins = d[0], kins = ins > 0 ? ins / 1000.0 : 1.0, pc = cyc > 0 ? 100.0 / cyc : 0.0;
    const double ipc = cyc > 0 ? ins / cyc : 0.0;
    if (t->set == 1)
        PLOG("%s: %.0f Mcyc, IPC %.2f | per 1k ins: L1D miss %.1f, L1I miss %.1f, branch miss %.1f | stall: D-side %.1f %%, TLB walk %.1f %%\n",
             name, cyc / 1e6, ipc, d[1] / kins, d[2] / kins, d[5] / kins, d[3] * pc, d[4] * pc);
    else if (t->set == 2)
        PLOG("%s: %.0f Mcyc, IPC %.2f | per 1k ins: coherent linefill miss %.1f, hit %.1f, micro-TLB refill D %.1f, I %.1f | stall: I-side %.1f %%\n",
             name, cyc / 1e6, ipc, d[1] / kins, d[2] / kins, d[3] / kins, d[4] / kins, d[5] * pc);
    else
        PLOG("%s: %.0f Mcyc, IPC %.2f | VFP %.1f %%, NEON %.1f %% of ins | failed STREX %u | stall: write %.1f %%, DMB %.1f %%\n",
             name, cyc / 1e6, ipc, ins > 0 ? 100.0 * d[1] / ins : 0.0, ins > 0 ? 100.0 * d[2] / ins : 0.0, (unsigned)d[5], d[3] * pc, d[4] * pc);
}

/* once a frame, game thread (dpl_menu_frame) */
void dpl_pmu_frame(void)
{
    static uint64_t last; static int warned;
    if (!dpl_pmu && !g_set) return;
    if (!g_loaded) {
        if (dpl_pmu && !warned++) PLOG("PMU COUNTERS: the counters load at boot - restart the game (the row is saved)\n");
        return;
    }
    if (!dpl_pmu) {   /* turned off: stop them all */
        for (int i = 0; i < g_nth; ++i) if (g_th[i].set) { scePerfArmPmonStop(g_th[i].thid); g_th[i].set = 0; }
        g_set = 0; PLOG("counters stopped\n");
        return;
    }
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (g_set == dpl_pmu && now - last < 5000000u) return;
    const int fresh = g_set != dpl_pmu;
    last = now; g_set = dpl_pmu;
    if (!dpl_cores_list) { if (warned < 2) { warned = 2; PLOG("[fail] no dpl_cores_list in this build\n"); } return; }
    int th[PMU_THREADS]; const char *nm[PMU_THREADS];
    const int n = dpl_cores_list(th, nm, PMU_THREADS);
    for (int i = 0; i < n; ++i) {
        pmu_thread_t *t = thread_slot(th[i]);
        if (!t) continue;
        if (fresh || t->set != g_set) {
            const int r = thread_start(t, g_set);
            if (r < 0) PLOG("[fail] %s (%08X): counters not started 0x%08X\n", nm[i], (unsigned)th[i], (unsigned)r);
            continue;   /* its first deltas next time */
        }
        report(th[i], nm[i], t);
    }
    if (fresh) PLOG("set %d started on %d threads (events %02X %02X %02X %02X %02X %02X + cycles; 5 s lines)\n", g_set, n,
                    k_ev[g_set - 1][0], k_ev[g_set - 1][1], k_ev[g_set - 1][2], k_ev[g_set - 1][3], k_ev[g_set - 1][4], k_ev[g_set - 1][5]);
}
