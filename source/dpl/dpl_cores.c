/* dpl_cores.c - the port's core layout, and each core's and thread's load in the 5 s stats.
 *
 * The Halo CE Vita port's arrangement (the plan of 2026-10-19): core 0 the game, core 1 the render thread,
 * core 2 the tick (planned; until then the decomp's parallel worker), core 3 the helpers - music, the
 * movies' audio, the logger, the power monitor - when the system gives it: a game's thread is refused CPU 3
 * (affinity 0x80000) unless a kernel plugin (CapUnlocker, CoreUnlocker) lifts the check, so each move is
 * read back and a refused one falls back to the next core in the role's list. The classic layout is the
 * port's earlier one (render and helpers on core 2, music and the worker on core 3 else core 1).
 *
 * Load: each core's busy share from the kernel's idle clocks (sceKernelGetSystemInfo) and each registered
 * thread's run time (sceKernelGetThreadInfo runClocks, microseconds) since the last report, with the core it
 * last ran on.
 * R428 (port, telemetry): busy is each core's idle clock (SceKernelSystemInfo.cpuInfo[c].idleClock: the microseconds the
 * core's idle thread ran) since the last report against the process clock (sceKernelGetProcessTimeWide) over the same
 * window - busy = window - idle: every thread of every process on that core, and the kernel's own time. "other" per core =
 * that busy time minus the run time of the threads here (the guest's included) whose last core it was, both in ms a frame
 * over the same window: the threads not watched (the system's, other processes', ours never registered, guest fibers past
 * the first 8, a thread that ended inside the window) and the kernel's time outside any thread. A thread counts on the core
 * it last ran on (each of ours has a one-core mask); one moved inside a window counts all of it on its new core, so its old
 * core's other can go below 0 for that window: printed as measured, not clamped. Not printed for a window whose start
 * snapshot is missing (the first report, or after a failed sceKernelGetSystemInfo - that failure is logged).
 * Threads timed only (dpl_cores_watch_timed: the audio mixer dpl_mix0) are in the line and the other sums, never placed.
 *
 * R443 (port, 11-15): THREAD DETAIL (menu row "thrinfo", DEBUG page; dpl_thrinfo below). R440's core 3 "other" was 3.2-8.9 ms
 * a frame and no watched thread explained it. vita/CMakeLists.txt links with -Wl,--wrap=sceKernelCreateThread: every
 * undefined reference to sceKernelCreateThread in every input (the port's objects, the whole xita_sys, dpl_guest,
 * libpthread's vita_osal.o - FFmpeg's and stdc++'s threads come through it, named "pthread")
 * goes to __wrap_sceKernelCreateThread, whose __real_sceKernelCreateThread is the SceLibKernel_stub import. The wrap
 * ALWAYS records a new thread (name, id, the creating thread's name, the entry, the caller's return address, the mask asked
 * for) in its own table g_wr (MAX_WRAPPED, never the MAX_WATCHED role slots): static memory only, no malloc, no log, so it is
 * safe before main and before dpl_log_open. dpl_cores_create's threads never reach it (create_vm calls __real_ directly):
 * they are watched already. A thread made outside and watched too (dpl_par, the guest and its fibers, dpl_mix0) is printed
 * and counted once, as watched. With dpl_thrinfo 1, dpl_cores_report adds "[cores] threads" lines over the cores line's own
 * window: each watched and each recorded thread's ms a frame, the core it last ran on, and in the window its core moves
 * (changeCpuCount), preempts by a thread / by an interrupt (threadPreemptCount / intrPreemptCount) and releases
 * (threadReleaseCount); "[cores] unwatched" a core = the cores line's other minus the recorded threads' time on it, with each
 * core's thread switches and wakes from idle a frame (the same sceKernelGetSystemInfo snapshots); the queries' cost. A thread that ended is reported once ("[cores] thread X ended") and dropped. The first report after the
 * row goes on is a baseline (no deltas). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include "dpl_cores.h"

void xk_os_log(const char *fmt, ...);
#define CLOG(...) xk_os_log("[cores] " __VA_ARGS__)

#define CPU3 0x80000
static const int k_mask[4] = { SCE_KERNEL_CPU_MASK_USER_0, SCE_KERNEL_CPU_MASK_USER_1, SCE_KERNEL_CPU_MASK_USER_2, CPU3 };

/* per layout and role: the cores to try, in order (-1 ends; the game's role is never placed) */
static const signed char k_place[2][DPL_ROLES][3] = {
    /* classic */ { { -1 }, { 2, -1 }, { 2, -1 }, { 3, 1, -1 }, { 3, 1, -1 }, { 2, -1 }, { 3, 1, -1 }, { 1, -1 } },
    /* Halo    */ { { -1 }, { 1, -1 }, { 3, 2, -1 }, { 3, 2, -1 }, { 3, 2, -1 }, { 2, -1 }, { 2, 3, -1 }, { 1, -1 } },   /* r287: worker 2 on core 1; r288 (the user): the region on core 2, core 3 (the system uses it too) keeps the light helpers; r301: worker 1 on core 3 (the user: "the ai traffic ... core 3 or core 1"; the agents' and vehicles' parts) */
};

typedef struct { char name[24]; int thid, role, core; uint64_t run; volatile int ready; } watched_t;
#define MAX_WATCHED 24
#define ROLE_TIMED DPL_ROLES                     /* R428: watched_t.role of a thread timed only (dpl_cores_watch_timed): no role's */
static watched_t g_w[MAX_WATCHED];
static volatile int g_nw;
static int g_layout = DPL_LAYOUT_HALO;
static int g_cpu3 = -1;                          /* CPU 3 for our threads: 1 a thread runs there, 0 refused, -1 not asked */
static int g_cpu3_err;                           /* the last refusal's error code */
static int g_cpu3_moves_refused;                 /* moving a running thread there was refused (creating one there may not be) */

static int mask_core(int mask)                   /* the core a single-core mask names; -1 otherwise */
{
    for (int c = 0; c < 4; ++c) if (mask == k_mask[c]) return c;
    return -1;
}

static int move_to(int thid, int core)
{
    int before = sceKernelGetThreadCpuAffinityMask(thid);
    int r = sceKernelChangeThreadCpuAffinityMask(thid, k_mask[core]);
    int after = sceKernelGetThreadCpuAffinityMask(thid);
    if (r >= 0 && after == k_mask[core]) return 1;
    if (after != before && before > 0) sceKernelChangeThreadCpuAffinityMask(thid, before);
    return 0;
}

/* A running thread to its layout's core (the menu switched layouts). CapUnlocker lets a thread be CREATED on CPU 3
 * (dpl_cores_create - what the port did before r169, and what works on the user's Vita); moving a running one there
 * may still be refused, and then it takes the next core in its list and the log says why. */
static void place(watched_t *w)
{
    const signed char *list = k_place[g_layout][w->role];
    for (int i = 0; i < 3 && list[i] >= 0; ++i) {
        int core = list[i];
        if (core == w->core) return;
        if (core == 3 && (g_cpu3 == 0 || g_cpu3_moves_refused)) continue;
        if (move_to(w->thid, core)) {
            if (core == 3) g_cpu3 = 1;
            CLOG("%s -> core %d\n", w->name, core);
            w->core = core;
            return;
        }
        if (core == 3) {
            g_cpu3_moves_refused = 1;
            CLOG("moving %s to CPU 3 was refused: it goes to the next core (threads made there at start-up stay)\n", w->name);
        }
    }
}

/* the mask a role's thread is made with: its layout's first core (CPU 3 unless a creation there was refused) */
int dpl_cores_mask(int role)
{
    if (role < 0 || role >= DPL_ROLES || role == DPL_ROLE_GAME) return k_mask[0];
    const signed char *list = k_place[g_layout][role];
    for (int i = 0; i < 3 && list[i] >= 0; ++i)
        if (list[i] != 3 || g_cpu3 != 0) return k_mask[(int)list[i]];
    return k_mask[2];
}
static int fallback_mask(int role, int failed)   /* the next core after a failed creation */
{
    const signed char *list = k_place[g_layout][role];
    int seen = 0;
    for (int i = 0; i < 3 && list[i] >= 0; ++i) {
        if (seen && list[i] != 3) return k_mask[(int)list[i]];
        if (k_mask[(int)list[i]] == failed) seen = 1;
    }
    return k_mask[2];
}

/* sceKernelCreateThread on the role's core, registered (not started). A creation on CPU 3 that fails is made
 * again on the next core - the thread is needed either way - and the menu's CORE 3 row then says NOT AVAILABLE. */
/* r290: the VM profiler (dpl_vmprof.c) needs its targets made with the VM attribute; a refusal retries plainly */
int dpl_vmprof_attr(void) __attribute__((weak));
void dpl_vmprof_attr_failed(const char *name, int err) __attribute__((weak));
void dpl_vmprof_target(const char *name, int thid) __attribute__((weak));
/* R443 (port, 11-15): the import itself (the link's --wrap: see the header). dpl_cores_create's threads skip the wrap's table:
 * they are watched (g_w) from the start, so they are never counted twice and never take a wrapped slot. */
SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, SceSize stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option);
static SceUID create_vm(const char *name, SceKernelThreadEntry entry, int priority, int stack, int mask)
{
    const int attr = dpl_vmprof_attr ? dpl_vmprof_attr() : 0;
    SceUID t = __real_sceKernelCreateThread(name, entry, priority, stack, attr, mask, NULL);   /* R443 (port, 11-15): not through the wrap */
    if (t < 0 && attr) {
        if (dpl_vmprof_attr_failed) dpl_vmprof_attr_failed(name, t);
        t = __real_sceKernelCreateThread(name, entry, priority, stack, 0, mask, NULL);
    }
    return t;
}
int dpl_cores_create(const char *name, SceKernelThreadEntry entry, int priority, int stack, int role)
{
    int mask = dpl_cores_mask(role);
    SceUID t = create_vm(name, entry, priority, stack, mask);
    if (t < 0 && mask == CPU3) {
        g_cpu3 = 0; g_cpu3_err = t;
        int fb = fallback_mask(role, mask);
        CLOG("[fail] CPU 3 refused for %s (0x%08X: is CapUnlocker loaded?): made on core %d\n", name, (unsigned)t, mask_core(fb));
        mask = fb;
        t = create_vm(name, entry, priority, stack, mask);
    }
    if (t < 0) { CLOG("[fail] %s: sceKernelCreateThread 0x%08X\n", name, (unsigned)t); return t; }
    if (mask == CPU3 && g_cpu3 != 1) { g_cpu3 = 1; CLOG("CPU 3 is ours (CapUnlocker): %s made there\n", name); }
    dpl_cores_watch(name, t, role);
    return t;
}

void dpl_cores_watch(const char *name, int thid, int role)
{
    if (dpl_vmprof_target) dpl_vmprof_target(name, thid);   /* r290: the VM profiler's targets */
    if (thid < 0 || role < 0 || role >= DPL_ROLES) return;
    watched_t *w = NULL;
    if (role != DPL_ROLE_GAME) {                 /* a thread made again (the WMA worker, per track): its old entry */
        int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE);
        for (int j = 0; j < n && j < MAX_WATCHED; ++j)
            if (g_w[j].ready && g_w[j].role == role && !strncmp(g_w[j].name, name, sizeof g_w[j].name - 1)) {
                w = &g_w[j]; __atomic_store_n(&w->ready, 0, __ATOMIC_RELEASE); break;
            }
    }
    if (!w && role == DPL_ROLE_GAME) {           /* guest fibers: the first 8 timed (they come and go) */
        int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE), games = 0;
        for (int j = 0; j < n && j < MAX_WATCHED; ++j) games += g_w[j].role == DPL_ROLE_GAME;
        if (games >= 8) return;
    }
    if (!w) {
        int i = __atomic_fetch_add(&g_nw, 1, __ATOMIC_ACQ_REL);
        if (i >= MAX_WATCHED) { __atomic_store_n(&g_nw, MAX_WATCHED, __ATOMIC_RELEASE); return; }
        w = &g_w[i];
    }
    snprintf(w->name, sizeof w->name, "%s", name);
    w->thid = thid; w->role = role;
    w->core = mask_core(sceKernelGetThreadCpuAffinityMask(thid));   /* where it was made */
    if (w->core == 3) g_cpu3 = 1;
    {   SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        w->run = sceKernelGetThreadInfo(thid, &info) >= 0 ? info.runClocks : 0; }
    if (role != DPL_ROLE_GAME && w->core != k_place[g_layout][role][0]) place(w);   /* made elsewhere: move it */
    __atomic_store_n(&w->ready, 1, __ATOMIC_RELEASE);
}

/* R428 (port, telemetry): a thread to TIME only - in the 5 s cores line (its ms a frame, the core it last ran on, the
 * "other" sums) and in dpl_cores_list (STACK LOW WATER, the PMU lines), but never placed: ROLE_TIMED is no role, so neither
 * this nor a layout change moves it and dpl_cores_role_core never names it. For a thread whose core is set elsewhere: the
 * audio mixer dpl_mix0's is MIXER CORE's (vita/xk_os_vita_dpl.c dpl_mix_poll). Not made a VM profiler target (that is
 * dpl_cores_watch's; the profiler's list stays as it was). 1 timed; 0 not, with a [fail] line. */
int dpl_cores_watch_timed(const char *name, int thid)
{
    if (thid < 0) { CLOG("[fail] %s: not timed (thread id 0x%08X)\n", name, (unsigned)thid); return 0; }
    const int i = __atomic_fetch_add(&g_nw, 1, __ATOMIC_ACQ_REL);
    if (i >= MAX_WATCHED) {
        __atomic_store_n(&g_nw, MAX_WATCHED, __ATOMIC_RELEASE);
        CLOG("[fail] %s: not timed (the %d thread slots are all taken)\n", name, MAX_WATCHED);
        return 0;
    }
    watched_t *w = &g_w[i];
    snprintf(w->name, sizeof w->name, "%s", name);
    w->thid = thid; w->role = ROLE_TIMED;
    w->core = mask_core(sceKernelGetThreadCpuAffinityMask(thid));   /* where it was made (the line prints where it last ran) */
    {   SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        w->run = sceKernelGetThreadInfo(thid, &info) >= 0 ? info.runClocks : 0; }
    __atomic_store_n(&w->ready, 1, __ATOMIC_RELEASE);
    CLOG("%s timed (made on core %d; not placed: its core is set elsewhere)\n", name, w->core);
    return 1;
}

/* material (10-30, STACK LOW WATER - dpl_mmu_debug.c): the threads watched now, up to max ids and names; the count */
int dpl_cores_list(int *thid, const char **name, int max)
{
    int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE), k = 0;
    for (int j = 0; j < n && j < MAX_WATCHED && k < max; ++j)
        if (__atomic_load_n(&g_w[j].ready, __ATOMIC_ACQUIRE)) { thid[k] = g_w[j].thid; name[k] = g_w[j].name; ++k; }
    return k;
}

void dpl_cores_set_layout(int layout)
{
    layout = layout == DPL_LAYOUT_CLASSIC ? DPL_LAYOUT_CLASSIC : DPL_LAYOUT_HALO;
    if (layout == g_layout) return;
    g_layout = layout;
    CLOG("layout: %s\n", layout == DPL_LAYOUT_HALO ? "Halo-style (game 0, render 1, worker/tick 2, helpers 3)" : "classic");
    int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n && i < MAX_WATCHED; ++i)
        if (__atomic_load_n(&g_w[i].ready, __ATOMIC_ACQUIRE) && g_w[i].role != DPL_ROLE_GAME && g_w[i].role < DPL_ROLES) place(&g_w[i]);   /* R428: not ROLE_TIMED */
}
int dpl_cores_layout(void) { return g_layout; }
int dpl_cores_cpu3(void) { return g_cpu3; }     /* CPU 3 for our threads: 1 given, 0 refused, -1 not asked yet */
int dpl_cores_role_core(int role)                /* where the role's (first) thread runs now; -1 not known */
{
    if (role < 0 || role >= DPL_ROLES) return -1;   /* R428: never a timed-only thread (ROLE_TIMED) */
    int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n && i < MAX_WATCHED; ++i)
        if (__atomic_load_n(&g_w[i].ready, __ATOMIC_ACQUIRE) && g_w[i].role == role) return role == DPL_ROLE_GAME ? 0 : g_w[i].core;
    return -1;
}
/* R443 (port, 11-15): the role a watched thread was made or watched with (DPL_ROLE_*; DPL_ROLES for a timed-only one), -1
 * not watched. GXM OWNER CHECK (dpl_gxmown.c) asks it once at boot: is the GXM context's maker the render thread? */
int dpl_cores_role_of(int thid)
{
    int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n && i < MAX_WATCHED; ++i)
        if (__atomic_load_n(&g_w[i].ready, __ATOMIC_ACQUIRE) && g_w[i].thid == thid) return g_w[i].role;
    return -1;
}

/* ---- R443 (port, 11-15): THREAD DETAIL (see the header) ------------------------------------------------------------ */
/* THREAD DETAIL, menu row "thrinfo" (default 0). 0: the wrap still records each new thread, but nothing is queried or printed
 * (dpl_cores_report: one load and a branch every 5 s). 1: the 5 s "[cores] threads" / "[cores] unwatched" lines. */
int dpl_thrinfo = 0;

enum { WR_FREE, WR_BUSY, WR_LIVE };              /* a slot: free; being filled by the wrap; recorded */
typedef struct {
    char name[32], by[32];                       /* the thread's name as made; the creating thread's name ("" unknown) */
    int thid, mask;                              /* mask: the affinity mask asked for (0 = the process default) */
    uint32_t ra, entry;                          /* the creator's return address (Thumb bit cleared), the entry */
    int state;                                   /* WR_*: the wrap claims a free slot, fills it, then publishes it LIVE */
    /* the report's own (the game thread's), zero from the wrap (a new thread has run nothing yet): */
    int seen;                                    /* its "[cores] thread made" line is out */
    uint64_t run; uint32_t ipre, tpre, rel, moves;   /* the last reading (runClocks, the counters) */
} wrapped_t;
#define MAX_WRAPPED 32
static wrapped_t g_wr[MAX_WRAPPED];
static uint32_t g_wr_made, g_wr_lost, g_wr_refused;   /* recorded since boot; not recorded (table full); creations refused */
static int g_wr_refused_err;
static char g_wr_lost_name[32], g_wr_refused_name[32];   /* the last of each (byte 31 is only ever written 0: always ended) */

static void name_copy(char *d, const char *s, unsigned cap)   /* no libc formatting: the wrap may run before main */
{
    unsigned i = 0;
    if (s) for (; i + 1 < cap && s[i]; ++i) d[i] = s[i];
    d[i] = 0;
}

/* Every sceKernelCreateThread of the process (the link's --wrap). Records the thread on success, counts a refusal; never
 * logs (the log may not be open), never allocates, never creates a thread itself. */
SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, SceSize stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option);
SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, SceSize stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option)
{
    const uint32_t ra = (uint32_t)(uintptr_t)__builtin_return_address(0) & ~1u;
    const SceUID t = __real_sceKernelCreateThread(name, entry, initPriority, stackSize, attr, cpuAffinityMask, option);
    if (t < 0) {
        __atomic_store_n(&g_wr_refused_err, (int)t, __ATOMIC_RELAXED);
        name_copy(g_wr_refused_name, name, sizeof g_wr_refused_name);
        __atomic_fetch_add(&g_wr_refused, 1u, __ATOMIC_RELEASE);
        return t;
    }
    wrapped_t *w = NULL;
    for (int i = 0; i < MAX_WRAPPED && !w; ++i) {
        int f = WR_FREE;
        if (__atomic_compare_exchange_n(&g_wr[i].state, &f, WR_BUSY, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) w = &g_wr[i];
    }
    if (!w) {                                    /* printed as [fail] by the next THREAD DETAIL report */
        name_copy(g_wr_lost_name, name, sizeof g_wr_lost_name);
        __atomic_fetch_add(&g_wr_lost, 1u, __ATOMIC_RELEASE);
        return t;
    }
    name_copy(w->name, name, sizeof w->name);
    w->by[0] = 0;
    {   SceKernelThreadInfo me; memset(&me, 0, sizeof me); me.size = sizeof me;   /* the creator: one call a creation */
        if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &me) >= 0) name_copy(w->by, me.name, sizeof w->by); }
    w->thid = t; w->mask = cpuAffinityMask; w->ra = ra; w->entry = (uint32_t)(uintptr_t)entry;
    w->seen = 0; w->run = 0; w->ipre = w->tpre = w->rel = w->moves = 0;
    __atomic_fetch_add(&g_wr_made, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&w->state, WR_LIVE, __ATOMIC_RELEASE);
    return t;
}

/* each watched slot's reading in this report (the cores loop's own sceKernelGetThreadInfo, no second call), and the last
 * report's counters for its deltas; the game thread's only (dpl_cores_report has one caller) */
typedef struct { int thid, err; uint32_t status, ipre, tpre, rel, moves; int cpu; uint64_t run; double ms; } thr_now_t;
typedef struct { int thid, ended; uint32_t ipre, tpre, rel, moves; } thr_last_t;
static thr_now_t g_tn[MAX_WATCHED];
static thr_last_t g_tl[MAX_WATCHED];
static void thr_note(int i, int thid, const SceKernelThreadInfo *info, double ms, int err)
{
    thr_now_t *r = &g_tn[i];
    r->thid = thid; r->err = err; r->ms = ms;
    if (!info) return;
    r->status = info->status; r->run = info->runClocks; r->cpu = info->lastExecutedCpuId;
    r->ipre = info->intrPreemptCount; r->tpre = info->threadPreemptCount; r->rel = info->threadReleaseCount;
    r->moves = (uint32_t)info->changeCpuCount;
}
static int thr_ended(uint32_t status, uint64_t run)   /* DORMANT / DELETED / DEAD - but DORMANT with no run is "not started" */
{
    const uint32_t e = status & (SCE_THREAD_DORMANT | SCE_THREAD_DELETED | SCE_THREAD_DEAD);
    return e && (e != SCE_THREAD_DORMANT || run != 0);
}
typedef struct { char b[480]; int k, items; } thr_line_t;   /* one log line (under xk_os_log's 512-byte buffer: no malloc) */
static void thr_add(thr_line_t *l, const char *s, int item)   /* item 1: a thread (", " after another); 0: a group's header */
{
    const int n = (int)strlen(s);
    if (l->k + n + 3 > (int)sizeof l->b) {       /* full: out, and the rest on a "threads (more):" line */
        CLOG("%s\n", l->b);
        l->k = snprintf(l->b, sizeof l->b, "threads (more):"); l->items = 0;
    }
    l->k += snprintf(l->b + l->k, sizeof l->b - l->k, "%s%s", !item ? "; " : l->items ? ", " : " ", s);
    l->items = item ? l->items + 1 : 0;
}

/* the watched slot holding thid (a thread made outside dpl_cores_create, then dpl_cores_watch: dpl_par, the guest and its
 * fibers, dpl_mix0); -1 none. Read at each use, so a slot published during the report is never half-handled. */
static int watched_slot(int thid, int n)
{
    for (int i = 0; i < n && i < MAX_WATCHED; ++i)
        if (__atomic_load_n(&g_w[i].ready, __ATOMIC_ACQUIRE) && g_w[i].thid == thid) return i;
    return -1;
}

/* the display queue thread: made inside the SceGxm module, so the wrap never sees it. Timed when the GPU layer exports its
 * id (xgl_dq_thid, from its display callback - R443 (port, 11-15): a request to the GPU session); "n/a" without the export. */
extern int xgl_dq_thid __attribute__((weak));

/* the 5 s report (dpl_cores_report, after the cores line; game thread). t0 = this window's start (the last report's clock):
 * the deltas are printed only when the last THREAD DETAIL reading was taken there. sw / wk: each core's thread switches and
 * wakes from idle a frame over the same window (sceKernelGetSystemInfo's cpuInfo; NULL when that window has none). */
static void thr_report(double frames, uint64_t now, uint64_t t0, int other_ok, double window_ms, const double *busy_ms,
                       const double *ours_ms, const double *sw, const double *wk, int n)
{
    static uint64_t at;                          /* the last report with THREAD DETAIL on */
    static uint32_t lost0, refused0;
    static int anchored;
    static struct { int thid, have, failed; uint64_t run; uint32_t ipre, tpre, rel, moves; } dq;   /* the display queue thread */
    const uint64_t c0 = sceKernelGetProcessTimeWide();
    const int ok = at && at == t0;
    at = now;
    if (!anchored) {
        anchored = 1;
        CLOG("threads: THREAD DETAIL on; return addresses below map to the ELF by __wrap_sceKernelCreateThread, here at 0x%08X\n",
             (unsigned)((uint32_t)(uintptr_t)&__wrap_sceKernelCreateThread & ~1u));
    }
    const uint32_t lost = __atomic_load_n(&g_wr_lost, __ATOMIC_ACQUIRE), refused = __atomic_load_n(&g_wr_refused, __ATOMIC_ACQUIRE);
    if (lost != lost0)
        CLOG("[fail] threads: %u made outside dpl_cores_create not recorded (the %d slots were full; the last: %s): not in THREAD DETAIL\n",
             lost - lost0, MAX_WRAPPED, g_wr_lost_name);
    if (refused != refused0)
        CLOG("[fail] threads: sceKernelCreateThread refused %u time(s) since the last report (the last: %s, 0x%08X)\n",
             refused - refused0, g_wr_refused_name, (unsigned)__atomic_load_n(&g_wr_refused_err, __ATOMIC_RELAXED));
    lost0 = lost; refused0 = refused;

    for (int j = 0; j < MAX_WRAPPED; ++j) {      /* each new one once: what it is and who made it */
        wrapped_t *w = &g_wr[j];
        if (w->seen || __atomic_load_n(&w->state, __ATOMIC_ACQUIRE) != WR_LIVE) continue;
        w->seen = 1;
        const int d = watched_slot(w->thid, n);
        CLOG("thread made: %s (id 0x%08X, by %s, entry 0x%08X, return address 0x%08X, mask 0x%X)%s%s\n", w->name, (unsigned)w->thid,
             w->by[0] ? w->by : "?", (unsigned)w->entry, (unsigned)w->ra, (unsigned)w->mask,
             d >= 0 ? " - watched too, as " : "", d >= 0 ? g_w[d].name : "");
    }

    thr_line_t l; l.items = 0;
    l.k = snprintf(l.b, sizeof l.b, "threads in %.1f s (ms a frame @ the core it last ran on; in the window: core moves, "
                   "preempts by a thread / an interrupt, releases): watched:", ok ? (double)(now - t0) / 1e6 : 0.0);
    char it[160];
    int nwatched = 0, nwr = 0;
    for (int i = 0; i < n && i < MAX_WATCHED; ++i) {   /* the watched slots, from the cores loop's readings */
        const thr_now_t *r = &g_tn[i];
        thr_last_t *p = &g_tl[i];
        if (!r->thid) continue;
        if (p->thid != r->thid) { memset(p, 0, sizeof *p); p->thid = r->thid; }   /* a new thread in the slot: from zero */
        if (p->ended) continue;
        if (r->err < 0 || thr_ended(r->status, r->run)) {
            if (r->err < 0) CLOG("thread %s ended (0x%08X: no such thread now): dropped from THREAD DETAIL\n", g_w[i].name, (unsigned)r->err);
            else CLOG("thread %s ended (status 0x%X, %.1f ms run in all): dropped from THREAD DETAIL\n", g_w[i].name, (unsigned)r->status,
                      (double)r->run / 1000.0);
            p->ended = 1;
            continue;
        }
        ++nwatched;
        if (ok) {                                /* the guest's threads share a name: with their id */
            if (g_w[i].role == DPL_ROLE_GAME) snprintf(it, sizeof it, "%.23s/%X %.2f@%d mv %u pre %u/%u rel %u", g_w[i].name, (unsigned)r->thid,
                                                       r->ms, r->cpu, r->moves - p->moves, r->tpre - p->tpre, r->ipre - p->ipre, r->rel - p->rel);
            else snprintf(it, sizeof it, "%.23s %.2f@%d mv %u pre %u/%u rel %u", g_w[i].name, r->ms, r->cpu, r->moves - p->moves,
                          r->tpre - p->tpre, r->ipre - p->ipre, r->rel - p->rel);
            thr_add(&l, it, 1);
        }
        p->ipre = r->ipre; p->tpre = r->tpre; p->rel = r->rel; p->moves = r->moves;
    }
    if (ok) thr_add(&l, "made outside dpl_cores:", 0);
    double wr_ms[4] = { 0, 0, 0, 0 };            /* the recorded (not watched) threads' time, by the core each last ran on */
    unsigned queries = 0;
    const uint64_t q0 = sceKernelGetProcessTimeWide();
    for (int j = 0; j < MAX_WRAPPED; ++j) {
        wrapped_t *w = &g_wr[j];
        if (__atomic_load_n(&w->state, __ATOMIC_ACQUIRE) != WR_LIVE || !w->seen) continue;   /* not announced yet: the next report */
        const int d = watched_slot(w->thid, n);
        if (d >= 0) {                            /* in the watched part; its slot goes when the watched thread's end is seen */
            if (g_tl[d].ended && g_tl[d].thid == w->thid) __atomic_store_n(&w->state, WR_FREE, __ATOMIC_RELEASE);
            continue;
        }
        SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        const int r = sceKernelGetThreadInfo(w->thid, &info);
        ++queries;
        if (r < 0) {
            CLOG("thread %s/%X ended (0x%08X: no such thread now): dropped from THREAD DETAIL\n", w->name, (unsigned)w->thid, (unsigned)r);
            __atomic_store_n(&w->state, WR_FREE, __ATOMIC_RELEASE);
            continue;
        }
        const double ms = (double)(info.runClocks - w->run) / 1000.0 / frames;
        const int cpu = info.lastExecutedCpuId;
        if (ok) {                                /* names repeat ("pthread", "xk_fiber"): with the id of the "thread made" line */
            if (cpu >= 0 && cpu < 4) wr_ms[cpu] += ms;
            snprintf(it, sizeof it, "%.31s/%X %.2f@%d mv %u pre %u/%u rel %u", w->name, (unsigned)w->thid, ms, cpu,
                     (uint32_t)info.changeCpuCount - w->moves, info.threadPreemptCount - w->tpre, info.intrPreemptCount - w->ipre,
                     info.threadReleaseCount - w->rel);
            thr_add(&l, it, 1);
        }
        if (thr_ended(info.status, info.runClocks)) {
            CLOG("thread %s/%X ended (status 0x%X, exit 0x%08X, %.1f ms run in all): dropped from THREAD DETAIL\n", w->name,
                 (unsigned)w->thid, (unsigned)info.status, (unsigned)info.exitStatus, (double)info.runClocks / 1000.0);
            __atomic_store_n(&w->state, WR_FREE, __ATOMIC_RELEASE);
            continue;
        }
        ++nwr;
        w->run = info.runClocks; w->ipre = info.intrPreemptCount; w->tpre = info.threadPreemptCount;
        w->rel = info.threadReleaseCount; w->moves = (uint32_t)info.changeCpuCount;
    }
    const char *dqs = "n/a (no xgl_dq_thid export in this build)";
    if (&xgl_dq_thid) {
        const int t = __atomic_load_n(&xgl_dq_thid, __ATOMIC_RELAXED);
        dqs = "not seen yet (no display callback so far)";
        if (t > 0) {
            if (t != dq.thid) { memset(&dq, 0, sizeof dq); dq.thid = t; }   /* first seen: its counters from the next report */
            SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
            const int r = sceKernelGetThreadInfo(t, &info);
            ++queries;
            if (r >= 0) {
                dqs = "timed (in the made-outside part, explained)";
                const int cpu = info.lastExecutedCpuId;
                if (ok && dq.have) {
                    const double ms = (double)(info.runClocks - dq.run) / 1000.0 / frames;
                    if (cpu >= 0 && cpu < 4) wr_ms[cpu] += ms;
                    snprintf(it, sizeof it, "%.31s/%X %.2f@%d mv %u pre %u/%u rel %u", info.name, (unsigned)t, ms, cpu,
                             (uint32_t)info.changeCpuCount - dq.moves, info.threadPreemptCount - dq.tpre,
                             info.intrPreemptCount - dq.ipre, info.threadReleaseCount - dq.rel);
                    thr_add(&l, it, 1);
                }
                dq.have = 1; dq.run = info.runClocks; dq.ipre = info.intrPreemptCount; dq.tpre = info.threadPreemptCount;
                dq.rel = info.threadReleaseCount; dq.moves = (uint32_t)info.changeCpuCount;
            } else {
                dqs = "not readable";
                if (!dq.failed) CLOG("[fail] threads: the display queue thread 0x%08X: sceKernelGetThreadInfo 0x%08X: not timed\n", (unsigned)t, (unsigned)r);
                dq.failed = 1; dq.have = 0;
            }
        }
    }
    const uint64_t q1 = sceKernelGetProcessTimeWide();
    if (ok) CLOG("%s\n", l.b);
    else CLOG("threads: first reading (%d watched, %d made outside dpl_cores_create): the deltas from the next report\n", nwatched, nwr);
    if (ok && other_ok && window_ms > 0) {       /* the cores line's other, less what the recorded threads explain */
        char u[440]; int ku = snprintf(u, sizeof u, "unwatched (other minus the threads made outside dpl_cores) ms a frame:");
        for (int c = 0; c < 4; ++c) {
            const double un = busy_ms[c] - ours_ms[c] - wr_ms[c];
            ku += snprintf(u + ku, sizeof u - ku, " %d:%.1f (%.0f%%)", c, un, 100.0 * un / window_ms);
        }
        ku += snprintf(u + ku, sizeof u - ku, "; those threads: 0:%.2f 1:%.2f 2:%.2f 3:%.2f", wr_ms[0], wr_ms[1], wr_ms[2], wr_ms[3]);
        if (sw && ku < (int)sizeof u - 1)        /* many switches and wakes: many short threads (another process's, the kernel's) */
            snprintf(u + ku, sizeof u - ku, "; thread switches a frame: 0:%.1f 1:%.1f 2:%.1f 3:%.1f, wakes from idle a frame: 0:%.1f 1:%.1f 2:%.1f 3:%.1f",
                     sw[0], sw[1], sw[2], sw[3], wk[0], wk[1], wk[2], wk[3]);
        CLOG("%s\n", u);
    } else if (ok) CLOG("unwatched: n/a this report (no other in the cores line)\n");
    int used = 0;
    for (int j = 0; j < MAX_WRAPPED; ++j) used += __atomic_load_n(&g_wr[j].state, __ATOMIC_RELAXED) != WR_FREE;
    CLOG("thread detail: %u sceKernelGetThreadInfo calls in %llu us (their loop, ~1 us of clock read in), the report %llu us; "
         "outside slots %d of %d used (%d not watched), %u recorded since boot; display queue thread %s\n", queries,
         (unsigned long long)(q1 - q0), (unsigned long long)(sceKernelGetProcessTimeWide() - c0), used, MAX_WRAPPED, nwr,
         (unsigned)__atomic_load_n(&g_wr_made, __ATOMIC_RELAXED), dqs);
}

void dpl_cores_report(double frames)
{
    static SceKernelSystemInfo prev; static uint64_t prev_t; static int have;
    static uint64_t last_t;                      /* R428: the last report's clock (the threads' window starts there) */
    if (frames <= 0) return;
    const int thr = dpl_thrinfo != 0;            /* R443 (port, 11-15): THREAD DETAIL (off: one load and a branch) */
    double sw_pf[4] = { 0, 0, 0, 0 }, wk_pf[4] = { 0, 0, 0, 0 }; int sw_ok = 0;   /* R443 (port, 11-15): each core's switches / wakes a frame */
    char line[1200]; int k = 0;
    double busy_ms[4] = { 0, 0, 0, 0 }, ours_ms[4] = { 0, 0, 0, 0 }, window_ms = 0;   /* R428: per core, ms a frame */
    int other_ok = 0;                            /* R428: busy's window is the threads' (its start snapshot is the last report's) */
    uint64_t now = sceKernelGetProcessTimeWide();
    SceKernelSystemInfo si; memset(&si, 0, sizeof si); si.size = sizeof si;
    const int sr = sceKernelGetSystemInfo(&si);
    if (sr >= 0) {
        if (have && now > prev_t) {
            double dt = (double)(now - prev_t);
            k += snprintf(line + k, sizeof line - k, "busy");
            for (int c = 0; c < 4; ++c) {
                double idle = (double)(si.cpuInfo[c].idleClock - prev.cpuInfo[c].idleClock);
                double b = 100.0 * (1.0 - idle / dt);
                busy_ms[c] = (dt - idle) / 1000.0 / frames;   /* R428: the same busy, unclamped, in ms a frame */
                k += snprintf(line + k, sizeof line - k, " %d:%.0f%%", c, b < 0 ? 0.0 : b > 100 ? 100.0 : b);
            }
            window_ms = dt / 1000.0 / frames;
            other_ok = prev_t == last_t;
            k += snprintf(line + k, sizeof line - k, ";");
            if (thr) {                           /* R443 (port, 11-15): the same snapshots' switch and wake counts, a frame */
                for (int c = 0; c < 4; ++c) {
                    sw_pf[c] = (double)(uint32_t)(si.cpuInfo[c].threadSwitchCount - prev.cpuInfo[c].threadSwitchCount) / frames;
                    wk_pf[c] = (double)(uint32_t)(si.cpuInfo[c].comesOutOfIdleCount - prev.cpuInfo[c].comesOutOfIdleCount) / frames;
                }
                sw_ok = 1;
            }
        }
        prev = si; prev_t = now; have = 1;
    } else xk_os_log("[render]   [fail] cores: sceKernelGetSystemInfo 0x%08X: no busy this report, no other in the next\n", (unsigned)sr);
    const uint64_t t0 = last_t;                  /* R443 (port, 11-15): this window's start (THREAD DETAIL's deltas) */
    last_t = now;
    k += snprintf(line + k, sizeof line - k, " threads ms a frame:");
    int n = __atomic_load_n(&g_nw, __ATOMIC_ACQUIRE);
    double game = 0;
    if (thr) memset(g_tn, 0, sizeof g_tn);       /* R443 (port, 11-15): this report's readings (thr_note) */
    for (int i = 0; i < n && i < MAX_WATCHED; ++i) {   /* R428: every thread read (the other sums); printed while the line has room */
        watched_t *w = &g_w[i];
        if (!__atomic_load_n(&w->ready, __ATOMIC_ACQUIRE)) continue;
        SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        const int ir = sceKernelGetThreadInfo(w->thid, &info);   /* R443 (port, 11-15): kept for THREAD DETAIL */
        if (ir < 0) { if (thr) thr_note(i, w->thid, NULL, 0.0, ir); continue; }
        double ms = (double)(info.runClocks - w->run) / 1000.0 / frames;
        w->run = info.runClocks;
        if (thr) thr_note(i, w->thid, &info, ms, 0);   /* R443 (port, 11-15): the same reading, no second call */
        if (info.lastExecutedCpuId >= 0 && info.lastExecutedCpuId < 4) ours_ms[info.lastExecutedCpuId] += ms;   /* R428 */
        if (w->role == DPL_ROLE_GAME) { game += ms; continue; }
        if (k < (int)sizeof line - 48) k += snprintf(line + k, sizeof line - k, " %s %.1f (cpu %d)", w->name, ms, (int)info.lastExecutedCpuId);
    }
    char oth[200]; oth[0] = 0;                   /* R428: each core's busy time not in the threads above (the header) */
    if (other_ok && window_ms > 0) {
        int ko = snprintf(oth, sizeof oth, "; other (busy minus these threads) ms a frame:");
        for (int c = 0; c < 4 && ko < (int)sizeof oth - 24; ++c)
            ko += snprintf(oth + ko, sizeof oth - ko, " %d:%.1f (%.0f%%)", c, busy_ms[c] - ours_ms[c], 100.0 * (busy_ms[c] - ours_ms[c]) / window_ms);
    }
    xk_os_log("[render]   cores (%s; CPU 3 %s): %s game %.1f%s\n", g_layout == DPL_LAYOUT_HALO ? "Halo-style" : "classic",
              g_cpu3 > 0 ? (g_cpu3_moves_refused ? "ours, moves there refused" : "ours") : g_cpu3 == 0 ? "refused" : "not asked",
              line, game, oth);
    if (g_cpu3 == 0 && g_cpu3_err) xk_os_log("[render]   CPU 3 refused at creation with 0x%08X\n", (unsigned)g_cpu3_err);
    if (thr) thr_report(frames, now, t0, other_ok, window_ms, busy_ms, ours_ms, sw_ok ? sw_pf : NULL, wk_pf, n);   /* R443 (port, 11-15): the same window */
}

#include "dpl_freeze.inc"                         /* FREEZE REPORT (port, 12-24): dpl_freeze_tick, the log thread's */
