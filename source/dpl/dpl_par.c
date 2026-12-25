/* dpl_par.c - the worker pool behind dpl_par_run (dpl_par.h): parallel native sections of the decomp session's
 * handlers on a second core. One worker by default: core 3 when CoreUnlocker lets the port create a thread there,
 * else core 1 (the music decoder's core, which it leaves mostly idle); DPL_PAR_WORKERS=2 adds one on core 1 as
 * well. DPL_PAR=0 at launch / dpl_par_enabled = 0 (rtrig.txt par=0, the renderer) runs every part on the caller.
 * r284: typed parts (dpl_par_run_typed) - guest code on private guest contexts, on the same workers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include "xk.h"
#include "xv_prof_threads.h"   /* r284: the workers' own profiler slots (XV_PROF_THREADS builds) */
#include "dpl_par.h"
#include "dpl_jobs.h"                 /* r338: the handoffs (spin, then sleep), the priority rows */
#ifndef xv_cur_fn
extern volatile uint32_t xv_cur_fn;            /* xv_funchist.c: the profiler's mark (per thread in XV_PROF_THREADS builds) */
#endif
#include "xv_mark_slot.h"             /* R449: dpl_par_hle's own line per typed part (release; not the shared xv_cur_fn) */

void xk_os_log(const char *fmt, ...);

#define CPU_MASK_USER_3 0x80000                   /* refused unless CoreUnlocker is loaded (as dpl_wma.c) */

int dpl_par_enabled = 0;                          /* the renderer's rtrig.txt par= */
volatile int dpl_par_busy[DPL_PAR_MAX - 1];
static int g_init, g_nworkers;
static struct worker {
    SceUID thread;
    dpl_ho_t go, done;                           /* r338: were semaphores each way (dpl_jobs.h) */
    dpl_ho_t go2;                                /* F1 SPLIT WALKS (P2 2026-10-29): a running held job's second hold */
    void (*fn)(void *, unsigned, unsigned);
    void (*async_fn)(void *);                    /* dpl_par_start's job (fn unused then) */
    dpl_par_typed_fn tfn;                        /* r284: a typed part (fn and async_fn unused then) */
    xctx *twc;                                   /* its private context */
    void *ctx;
    unsigned part, parts, index;
    int busy;                                    /* an async job is in flight: dpl_par_run leaves this worker alone */
    int tasync;                                  /* r311: that job is dpl_par_start_typed's (one per worker) */
    int held;                                    /* F1 2b: started held - go not signalled until dpl_par_typed_release */
} g_w[DPL_PAR_MAX - 1];
static struct worker *g_async;                   /* the worker running dpl_par_start's job, until dpl_par_wait */

/* the guest threads' float controls: no flush-to-zero, no default NaN (xk_os_vita_dpl.c x86_float_mode) */
static void x86_float_mode(void)
{
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    fpscr &= ~0x03000000u;
    __asm__ volatile("vmsr fpscr, %0" :: "r"(fpscr));
}
/* r423 (port, 11-11): no hand-off wait here ends in silence. r416's dpl_ho_wait (dpl_jobs.h) retries every wait error itself
 * except UNKNOWN_SEMA_ID / WAIT_DELETE (DPL_HO_WAIT_FATAL), which it returns. Which code a waiter gets when a post lands while
 * it is VM-suspended (the r353 freeze: dpl_par2's worker_main returned on it unlogged, and core 0's next join slept forever)
 * was never logged, so a fatal code is believed here only when the semaphore is really gone: sceKernelGetSemaInfo refuses its
 * id, or the id now names another semaphore. Then a [fail] line, and the worker ends / the wait returns as before. Else a
 * [fail] line (the first 8 of the session, then one per 1000: ~1 s at the back-off), 1 ms asleep and the same wait again -
 * posted / taken decide (dpl_jobs.h), so the retry takes the post the error hid. No error: today's path (dpl_ho_wait gave 0,
 * nothing below runs). The workers' go and rehold waits and core 0's joins (dpl_par_run, dpl_par_wait, the typed waits, the
 * bench) all wait through par_wait. */
static volatile uint32_t g_par_werr;              /* fatal-code wait returns seen here (all workers and joins) */
static int par_sema_gone(SceUID sema, const char *name, int *q, int *count)
{
    SceKernelSemaInfo info;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    *q = sceKernelGetSemaInfo(sema, &info);
    *count = info.currentCount;
    if (*q < 0)                                   /* UNKNOWN_SEMA_ID, UNKNOWN_UID, DIFFERENT_UID_CLASS: no such semaphore */
        return *q == (int)0x80028101 || *q == (int)0x80028001 || *q == (int)0x80028002;
    return strncmp(info.name, name, sizeof info.name) != 0;   /* (its id reused by another semaphore) */
}
static int __attribute__((noinline, cold)) par_wait_err(dpl_ho_t *h, int spin_us, int r, unsigned wi, const char *name,
                                                         const char *what, int worker_ends)
{
    for (unsigned streak = 1;; ++streak) {
        const uint32_t n = __atomic_add_fetch(&g_par_werr, 1u, __ATOMIC_RELAXED);
        int q, count;
        if (par_sema_gone(h->sema, name, &q, &count)) {
            if (worker_ends || n <= 8u || n % 1000u == 0)
                xk_os_log("[fail] [par] worker %u: %s wait failed (0x%08X) and its semaphore %s is gone (info 0x%08X): %s\n", wi,
                          what, (unsigned)r, name, (unsigned)q, worker_ends ? "the worker ends (joins on it will not return)"
                                                                           : "the wait returns without its post (as before r423)");
            return r;
        }
        if (n <= 8u || n % 1000u == 0)
            xk_os_log("[fail] [par] worker %u: %s wait failed (0x%08X; %u in a row, %u in the session; semaphore %s still there, "
                      "count %d): waiting again after 1 ms\n", wi, what, (unsigned)r, streak, (unsigned)n, name, count);
        sceKernelDelayThread(1000);
        r = dpl_ho_wait(h, spin_us);
        if (r >= 0) {
            if (n <= 8u) xk_os_log("[par] worker %u: %s wait taken after %u failed\n", wi, what, streak);
            return r;
        }
    }
}
static inline int par_wait(dpl_ho_t *h, int spin_us, unsigned wi, const char *name, const char *what, int worker_ends)
{
    const int r = dpl_ho_wait(h, spin_us);
    return r < 0 ? par_wait_err(h, spin_us, r, wi, name, what, worker_ends) : r;
}
int dpl_par_freeze_state(unsigned k, uint32_t out[7])   /* FREEZE REPORT (port, 12-24; dpl_freeze.inc), the log thread: counters only */
{
    if (k >= DPL_PAR_MAX - 1 || g_w[k].thread <= 0) return 0;
    const struct worker *w = &g_w[k];
    out[0] = (uint32_t)w->thread; out[1] = w->go.posted; out[2] = __atomic_load_n(&w->go.taken, __ATOMIC_RELAXED); out[3] = w->go2.posted;
    out[4] = __atomic_load_n(&w->go2.taken, __ATOMIC_RELAXED); out[5] = w->done.posted; out[6] = __atomic_load_n(&w->done.taken, __ATOMIC_RELAXED);
    return 1;
}
static int worker_main(SceSize args, void *argp)
{
    struct worker *w = *(struct worker **)argp;
    (void)args;
    x86_float_mode();
    xk_foreign_register();                       /* r284: guest code (typed parts) without fibers: xk_yield is a no-op here */
#ifdef xv_cur_fn
    if (w->index < 2) xv_prof_slots.tp[3 + w->index] = xk_host_tp();   /* the profiler's slot 3 / 4 for this worker */
#endif
    for (;;) {
        const int r = par_wait(&w->go, dpl_job_spin_go, w->index, "dpl_par_go", "go", 1);
        if (r < 0) return r;                     /* r423: only its go semaphore really gone, with a [fail] line (par_wait_err) */
        if (w->tfn) {
            dpl_par_busy[w->index] = 1;
            w->tfn((struct xctx *)w->twc, w->ctx, w->part, w->parts);
            dpl_par_busy[w->index] = 0;
        } else if (w->async_fn) w->async_fn(w->ctx);
        else w->fn(w->ctx, w->part, w->parts);
        dpl_ho_post(&w->done);
    }
    return 0;
}
static int start_worker(struct worker *w, int mask, const char *name)
{
    w->index = (unsigned)(w - g_w);
    if (dpl_ho_init(&w->go, "dpl_par_go") < 0 || dpl_ho_init(&w->done, "dpl_par_done") < 0) return -1;
    if (dpl_ho_init(&w->go2, "dpl_par_go2") < 0) return -1;
    dpl_jobs_count(&w->go, 0); dpl_jobs_count(&w->done, 1); dpl_jobs_count(&w->go2, 0);
    /* 256 KB: the async jobs run whole speculative vehicle updates (recursive typed walks) on this stack */
    {   /* r290: the VM attribute (dpl_vmprof.c), a plain retry when refused */
        extern int dpl_vmprof_attr(void) __attribute__((weak));
        const int attr = dpl_vmprof_attr ? dpl_vmprof_attr() : 0;
        /* r303: above the threads they share a core with (the render thread on core 1, dpl_wma at -10 on core 3): r302's
         * AGENTS PAR made the tick slower with the workers at the render thread's priority - core 0 waited at the joins
         * while the woken worker waited for its core. A worker's bursts are short (one fork-join part). */
        w->thread = sceKernelCreateThread(name, worker_main, 0x10000100 - 15, 256 * 1024, attr, mask, NULL);
        if (w->thread < 0 && attr) w->thread = sceKernelCreateThread(name, worker_main, 0x10000100 - 15, 256 * 1024, 0, mask, NULL);
    }
    if (w->thread < 0) return -1;
    struct worker *arg = w;
    if (sceKernelStartThread(w->thread, sizeof arg, &arg) < 0) return -1;
    dpl_jobs_thread(DPL_JOBP_WORKERS, w->thread, -15);
    { extern void dpl_cores_watch(const char *, int, int) __attribute__((weak));   /* dpl_cores.c: the worker's core */
      if (dpl_cores_watch) dpl_cores_watch(name, w->thread, w->index == 2 ? 6 /* r310: the third on the region's core 2 */
                                                          : w->index ? 7 /* DPL_ROLE_WORKER2, r287 */ : 4 /* DPL_ROLE_WORKER */); }
    return 0;
}
static void par_init(void)
{
    g_init = 1;
    const char *e = getenv("DPL_PAR");
    if (e && atoi(e) == 0) { dpl_par_enabled = 0; xk_os_log("[par] off (DPL_PAR=0)\n"); return; }
    e = getenv("DPL_PAR_WORKERS");
#if defined(DPL_LAYOUT_INLINE)
    int want = e ? atoi(e) : 3;                   /* r310 inline layout: three (cores 3, 1 and the freed core 2) */
#else
    int want = e ? atoi(e) : 2;                   /* r284: two by default (cores 2 and 1: the typed parts' workers) */
#endif
    if (want < 1) want = 1;
    if (want > DPL_PAR_MAX - 1) want = DPL_PAR_MAX - 1;
    /* the worker's core: the port's layout (dpl_cores.c: core 2 Halo-style, CPU 3 else core 1 classic), made there */
    extern int dpl_cores_mask(int role) __attribute__((weak));
    int m0 = dpl_cores_mask ? dpl_cores_mask(4 /* DPL_ROLE_WORKER */) : CPU_MASK_USER_3;
    int got = start_worker(&g_w[0], m0, "dpl_par") == 0 ? m0 : 0;
    if (!got && m0 == CPU_MASK_USER_3 && start_worker(&g_w[0], SCE_KERNEL_CPU_MASK_USER_1, "dpl_par") == 0) got = SCE_KERNEL_CPU_MASK_USER_1;
    if (got) g_nworkers = 1;
    int m1 = got == SCE_KERNEL_CPU_MASK_USER_1 ? SCE_KERNEL_CPU_MASK_USER_2 : SCE_KERNEL_CPU_MASK_USER_1;
    if (g_nworkers && want > 1 && start_worker(&g_w[1], m1, "dpl_par2") == 0) g_nworkers = 2;
    if (g_nworkers == 2 && want > 2 && DPL_PAR_MAX > 3) {   /* r310 inline layout: the third on core 2 (the region's role) */
        const int m2 = dpl_cores_mask ? dpl_cores_mask(6 /* DPL_ROLE_REGION */) : SCE_KERNEL_CPU_MASK_USER_2;
        if (start_worker(&g_w[2], m2, "dpl_par3") == 0) g_nworkers = 3;
    }
    int core = got == CPU_MASK_USER_3 ? 3 : got == SCE_KERNEL_CPU_MASK_USER_2 ? 2 : got == SCE_KERNEL_CPU_MASK_USER_1 ? 1 : 0;
    xk_os_log("[par] %d worker%s (%s core %d%s)\n", g_nworkers, g_nworkers == 1 ? "" : "s",
              !g_nworkers ? "none: serial," : "first on", core, g_nworkers > 1 ? ", the second on another" : "");
}

unsigned dpl_par_workers(void)
{
    if (!g_init) par_init();
    return dpl_par_enabled ? (unsigned)g_nworkers : 0u;
}

void dpl_par_run(void (*fn)(void *ctx, unsigned part, unsigned parts), void *ctx, unsigned parts)
{
    if (!parts) return;
    unsigned avail = dpl_par_workers(), nw = 0;
    struct worker *use[DPL_PAR_MAX - 1];
    for (unsigned i = 0; i < avail && nw + 1 < parts; ++i)   /* idle workers only: one may run an async job */
        if (!g_w[i].busy) use[nw++] = &g_w[i];
    for (unsigned i = 0; i < nw; ++i) {               /* parts 1..nw on the workers */
        struct worker *w = use[i];
        w->tfn = 0; w->async_fn = 0; w->fn = fn; w->ctx = ctx; w->part = i + 1; w->parts = parts;
        dpl_ho_post(&w->go);
    }
    fn(ctx, 0, parts);                                /* part 0 here */
    for (unsigned p = nw + 1; p < parts; ++p) fn(ctx, p, parts);   /* any beyond the workers, here in order */
    for (unsigned i = 0; i < nw; ++i) par_wait(&use[i]->done, dpl_job_spin_join, use[i]->index, "dpl_par_done", "join", 0);
}

/* one asynchronous job beside the game thread (dpl_par.h): an idle worker takes it now, or 0 comes back and the
 * caller does without. Only one at a time; dpl_par_wait joins it. Called on the game thread only (guest fibers all
 * run on that one OS thread, so a fiber switch in between neither moves nor stops the worker). */
int dpl_par_start(void (*fn)(void *ctx), void *ctx)
{
    if (!fn || g_async || !dpl_par_workers()) return 0;
    for (int i = 0; i < g_nworkers; ++i) {
        struct worker *w = &g_w[i];
        if (w->busy) continue;
        w->busy = 1; w->tfn = 0; w->async_fn = fn; w->ctx = ctx;
        g_async = w;
        dpl_ho_post(&w->go);
        return 1;
    }
    return 0;
}
void dpl_par_wait(void)
{
    struct worker *w = g_async;
    if (!w) return;
    par_wait(&w->done, dpl_job_spin_join, w->index, "dpl_par_done", "join", 0);
    w->async_fn = 0; w->busy = 0;
    g_async = 0;
}

/* ---- r284: typed parts (dpl_par.h) ---- */
static xk_thread *g_tp_thr[DPL_PAR_MAX];          /* the parts' guest threads: made once, suspended, never resumed */
static dpl_par_part_t g_tp_part[DPL_PAR_MAX];
static int g_tp_init, g_tp_ok;
/* R467 (port, 12-16, ADD96 BA98 / BA106): the guest block of Physics's LIGHT CACHE PRIVATE (PH-27, dpl_vehloop_par_hle.c
 * defines the global, 0 = none: its switch then does nothing and prints one [fail]). 0x4C00 bytes the game never allocates or
 * touches: xk_mem_alloc_high, the allocator dpl_offload_galloc uses for the port's own guest blocks (kernel-owned, top-down just
 * below the kernel area on the 64 KB grid, away from the game's low reuse-prone heap; page-aligned). Reserved once, with the
 * parts' guest threads in tp_init, so before any vehicle-job fork; unconditional (BA106 layout A) so the menu row can be
 * toggled at any time. One 64 KB VA slot, 5 committed pages. The snapshot's HOST chunk carries the address (dpl_render_vgl.c). */
extern uint32_t dpl_lcpriv_guest;
#define LCPRIV_BYTES 0x4C00u
static int tp_init(void)
{
    if (g_tp_init) return g_tp_ok;
    g_tp_init = 1;
    for (unsigned i = 0; i < DPL_PAR_MAX; ++i) {
        /* 256 KB of guest stack; its context and identity only. r301 gave 512 KB (recchain 23: every car's update fits
         * in a part) and the 3 x 256 KB more left the draw-pass offload no room for its 3.9 MB arena copy ("[offload]
         * [fail] no guest memory", 5.3 fps on the device): r302 is back to 256 KB, where the heaviest car of a frame
         * stays serial under VEH PAR */
        xk_thread *t = xk_thread_create(0x40000, 0, 0, 0, 0, 1);
        if (!t) { xk_os_log("[fail] [par] no guest thread for typed part %u: typed parts run serially on the caller\n", i); return 0; }
        xk_thread_tls_init(t);
        t->ctx.par = 1u + i;
        t->ctx.preempt = 0x7FFFFFFF;
        g_tp_thr[i] = t;
        g_tp_part[i].wc = &t->ctx; g_tp_part[i].stack_limit = t->stack_limit; g_tp_part[i].stack_base = t->stack_base;
        g_tp_part[i].esp0 = t->ctx.r[4];
    }
    g_tp_ok = 1;
    {
        const uint32_t lb = xk_mem_alloc_high(LCPRIV_BYTES, 16u);
        if (!lb || (lb & 15u)) xk_os_log("[fail] [par] no guest memory for the light cache private block (%u bytes; got %08X): "
                                         "LIGHT CACHE PRIVATE stays off\n", (unsigned)LCPRIV_BYTES, (unsigned)lb);
        else { __atomic_store_n(&dpl_lcpriv_guest, lb, __ATOMIC_RELEASE);
               xk_os_log("[par] light cache private block: %08X..%08X (%u bytes)\n", (unsigned)lb, (unsigned)(lb + LCPRIV_BYTES), (unsigned)LCPRIV_BYTES); }
    }
    xk_os_log("[par] typed parts: %u private contexts; guest stacks %08X..%08X, %08X..%08X, %08X..%08X\n", (unsigned)DPL_PAR_MAX,
              g_tp_part[0].stack_limit, g_tp_part[0].stack_base, g_tp_part[1].stack_limit, g_tp_part[1].stack_base,
              g_tp_part[2].stack_limit, g_tp_part[2].stack_base);
    return 1;
}
/* the typed parts use the workers whatever dpl_par_enabled says (that is the batch cull's switch): the driver's own
 * switch decides whether they run at all */
static unsigned tp_workers(void) { if (!g_init) par_init(); return (unsigned)g_nworkers; }
unsigned dpl_par_typed_workers(void) { return tp_init() ? tp_workers() : 0u; }
const dpl_par_part_t *dpl_par_part(unsigned part) { return part < DPL_PAR_MAX && g_tp_ok ? &g_tp_part[part] : NULL; }
/* a part's context at the start: c's registers and machine state; its own esp, stack bias, fs, mark and fiber */
static void tp_prepare(unsigned i, const xctx *c)
{
    xctx *const w = &g_tp_thr[i]->ctx;
    const uint32_t bias = w->stk_bias, fs = w->fs_base, par = w->par;
    void *const fiber = w->fiber;
    memcpy(w, c, sizeof *w);
    w->r[4] = g_tp_part[i].esp0; w->stk_bias = bias; w->fs_base = fs; w->par = par; w->fiber = fiber;
    w->xpt = g_xpt; w->cow = 0; w->preempt = 0x7FFFFFFF;
    w->fsp = 0; w->fsw = (uint16_t)(c->fsw & ~0x3800u);    /* x87 empty, TOP 0: the driver sets what the serial run would */
}
/* r309: an asynchronous typed job (M6's stage 1, decomp dpl_m6_ground.h): fn on worker `wi`'s part context
 * (part 1 + wi, made from c as dpl_par_run_typed makes its parts: its own guest stack, par = 2 + wi, the game
 * fiber's float mode on the worker, preemption off), started without waiting. 0 = that worker is busy: nothing run.
 * r311 (the batch: the physics job beside M6 / group G / the vehicle-loop job): one job per worker, each joined by
 * dpl_par_typed_wait_on(wi); dpl_par_typed_wait joins them all. The game thread only. */
int dpl_par_start_typed(unsigned wi, dpl_par_typed_fn fn, const struct xctx *c, void *ctx)
{
    if (!fn || !tp_init() || wi >= tp_workers()) return 0;
    struct worker *w = &g_w[wi];
    if (w->busy) return 0;
    tp_prepare(1u + wi, (const xctx *)c);
    w->busy = 1; w->tasync = 1; w->fn = 0; w->async_fn = 0; w->tfn = fn; w->twc = &g_tp_thr[1u + wi]->ctx; w->ctx = ctx;
    w->part = 1u + wi; w->parts = 1u + wi + 1u;
    dpl_ho_post(&w->go);
    return 1;
}
/* F1 2b's helpers (decomp dpl_vehloop_par_hle.c, P2 2026-10-25): an async typed job started HELD - prepared and the
 * worker marked busy as dpl_par_start_typed does, but its go is not signalled, so the worker sleeps (no spin on the
 * core it shares) until dpl_par_typed_release(wi), which any thread may call: the vehicle job releases its helpers
 * from worker 0 once 2b's ranges are fixed. dpl_par_typed_wait_on releases a held job first, so a join never waits
 * on a job nobody released. The game thread only, as dpl_par_start_typed. */
int dpl_par_start_typed_held(unsigned wi, dpl_par_typed_fn fn, const struct xctx *c, void *ctx)
{
    if (!fn || !tp_init() || wi >= tp_workers()) return 0;
    struct worker *w = &g_w[wi];
    if (w->busy) return 0;
    tp_prepare(1u + wi, (const xctx *)c);
    w->busy = 1; w->tasync = 1; w->fn = 0; w->async_fn = 0; w->tfn = fn; w->twc = &g_tp_thr[1u + wi]->ctx; w->ctx = ctx;
    w->part = 1u + wi; w->parts = 1u + wi + 1u;
    __atomic_store_n(&w->held, 1, __ATOMIC_RELEASE);
    return 1;
}
void dpl_par_typed_release(unsigned wi)
{
    if (wi >= DPL_PAR_MAX - 1) return;
    struct worker *w = &g_w[wi];
    if (__atomic_exchange_n(&w->held, 0, __ATOMIC_ACQ_REL)) dpl_ho_post(&w->go);
}
int dpl_par_typed_busy(unsigned wi) { return wi < DPL_PAR_MAX - 1 && g_w[wi].tasync; }
/* F1 SPLIT WALKS (P2 2026-10-29, decomp dpl_vehloop_par_hle.c): a running async typed job holds itself a second time
 * - called on its own worker, it waits (JOB WORKER SPIN's spin, then asleep: dpl_job_spin_go) until
 * dpl_par_typed_rerelease(wi), which any thread may call. A counting handoff of its own (go2): each rehold takes one
 * rerelease, posted before or after it - the caller pairs them (one each a job). Returns 0 (the harness's model returns
 * 1: the job returns and is run again from its start once rereleased - the driver keeps its own stage). */
int dpl_par_typed_rehold(unsigned wi)
{
    if (wi >= DPL_PAR_MAX - 1) return 0;
    par_wait(&g_w[wi].go2, dpl_job_spin_go, wi, "dpl_par_go2", "rehold", 0);
    return 0;
}
void dpl_par_typed_rerelease(unsigned wi)
{
    if (wi < DPL_PAR_MAX - 1) dpl_ho_post(&g_w[wi].go2);
}
/* a job's short wait for others on its own core (the harness's model: 1 - return now, run again later) */
int dpl_par_typed_yield(void)
{
    __asm__ volatile("yield" ::: "memory");
    return 0;
}
void dpl_par_typed_wait_on(unsigned wi)
{
    if (wi >= DPL_PAR_MAX - 1) return;
    struct worker *w = &g_w[wi];
    if (!w->tasync) return;
    dpl_par_typed_release(wi);                    /* (a held job nobody released: it runs now, then the wait) */
    par_wait(&w->done, dpl_job_spin_join, wi, "dpl_par_done", "join", 0);
    w->tfn = 0; w->busy = 0; w->tasync = 0;
}
void dpl_par_typed_wait(void) { for (unsigned i = 0; i < DPL_PAR_MAX - 1; ++i) dpl_par_typed_wait_on(i); }
void dpl_par_run_typed(dpl_par_typed_fn fn, const struct xctx *c, void *ctx, unsigned parts)
{
    if (!parts) return;
    /* r309: an async job's part context (1 + wi) must not be prepared over: those below `parts` are joined first (r311:
     * the others run on - their workers are busy, so no part goes to them) */
    for (unsigned i = 0; i < DPL_PAR_MAX - 1 && i + 1u < parts; ++i) dpl_par_typed_wait_on(i);
    if (parts > DPL_PAR_MAX || !tp_init()) {
        static int told;
        if (!told++) xk_os_log("[fail] [par] typed parts: %u asked (at most %u), contexts %s: nothing run\n", parts,
                               (unsigned)DPL_PAR_MAX, g_tp_ok ? "made" : "missing");
        return;
    }
    unsigned avail = tp_workers(), nw = 0;
    struct worker *use[DPL_PAR_MAX - 1];
    for (unsigned i = 0; i < avail && nw + 1 < parts; ++i) if (!g_w[i].busy) use[nw++] = &g_w[i];
    for (unsigned p = 0; p < parts; ++p) tp_prepare(p, (const xctx *)c);
    for (unsigned i = 0; i < nw; ++i) {               /* parts 1..nw on the workers */
        struct worker *w = use[i];
        w->fn = 0; w->async_fn = 0; w->tfn = fn; w->twc = &g_tp_thr[i + 1]->ctx; w->ctx = ctx; w->part = i + 1; w->parts = parts;
        dpl_ho_post(&w->go);
    }
    fn((struct xctx *)&g_tp_thr[0]->ctx, ctx, 0, parts);                          /* part 0 here, on its own context */
    for (unsigned p = nw + 1; p < parts; ++p) fn((struct xctx *)&g_tp_thr[p]->ctx, ctx, p, parts);
    for (unsigned i = 0; i < nw; ++i) { par_wait(&use[i]->done, dpl_job_spin_join, use[i]->index, "dpl_par_done", "join", 0); use[i]->tfn = 0; }
}

/* the typed parts' HLE guard (the generated XV_HLE_CALL sends a context with par set through xv_aux_hle, dpl_offload.c,
 * which calls this): the profile's own rows run (xv_row_addrs, xv_fn_table.c); anything else is reported once per
 * address and runs anyway - a stray D3D / kernel / sound call on a worker is a bug the driver must see, not a hang */
extern const uint32_t xv_row_addrs[] __attribute__((weak));
extern const unsigned xv_row_count __attribute__((weak));
static int is_row(uint32_t a)
{
    if (!xv_row_addrs || !&xv_row_count) return 1;      /* no table in this build: let it run unreported */
    unsigned lo = 0, hi = xv_row_count;
    while (lo < hi) { const unsigned m = (lo + hi) >> 1; if (xv_row_addrs[m] < a) lo = m + 1; else hi = m; }
    return lo < xv_row_count && xv_row_addrs[lo] == a;
}
static void report_once(const char *what, uint32_t a, const xctx *c)
{
    static volatile uint32_t seen[64];
    static volatile unsigned n;
    for (unsigned i = 0; i < 64u && i < n; ++i) if (seen[i] == a) return;
    const unsigned k = __atomic_fetch_add(&n, 1u, __ATOMIC_RELAXED);
    if (k < 64u) seen[k] = a;
    if (k < 64u) xk_os_log("[fail] [par] %s %08X on typed part %u (return %08X): not a decomp row - run anyway\n", what, a,
                           c->par, X_M32(c->r[4]));
}
void dpl_par_hle(xctx *c, uint32_t addr, void (*fn)(xctx *))
{
    if (!is_row(addr)) report_once("HLE", addr, c);
#ifdef xv_cur_fn   /* the profiling build: xv_cur_fn is this worker's own profiler slot (xv_prof_threads.h), as before */
    const uint32_t xvfn_ = xv_cur_fn;
    xv_cur_fn = 0x80000000u | addr;
    fn(c);
    xv_cur_fn = xvfn_;
#else   /* R449: the part's own line (xv_mark_slot.h), not the global core 0 marks around every lifted HLE call */
    volatile uint32_t *const mark = &xv_mark_slot[xv_mark_par_slot(c->par)].fn;
    const uint32_t xvfn_ = *mark;
    *mark = 0x80000000u | addr;
    fn(c);
    *mark = xvfn_;
#endif
}
void dpl_par_kernel(xctx *c, uint32_t target) { report_once("the kernel import", target, c); }

/* r338: JOB BENCH (dpl_jobs.c): us a start + join round trip of an empty job on worker wi, at the current spin settings
 * (the game thread, no job in flight on that worker) */
static void bench_job(void *ctx) { (void)ctx; }
unsigned dpl_par_bench_workers(void) { return tp_workers(); }
double dpl_par_bench(unsigned wi, unsigned n)
{
    if (wi >= tp_workers() || !n) return 0;
    struct worker *w = &g_w[wi];
    if (w->busy) return -1;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    for (unsigned i = 0; i < n; ++i) {
        w->busy = 1; w->tfn = 0; w->fn = 0; w->async_fn = bench_job; w->ctx = NULL;
        dpl_ho_post(&w->go);
        par_wait(&w->done, dpl_job_spin_join, wi, "dpl_par_done", "bench join", 0);
        w->async_fn = 0; w->busy = 0;
    }
    return (double)(sceKernelGetProcessTimeWide() - t0) / n;
}

/* r284: a one-time self test at the first gameplay frame (dpl_menu.c): three typed parts, each reporting its host thread
 * and core, its context (par, esp, stack bias) and a write / read-back below its esp through the stack fast path and
 * the page table - the typed parts' machinery on the device before any driver uses it */
static struct { uint32_t tid, mask, par, esp, bias, ok; } g_st[DPL_PAR_MAX];
static void selftest_part(struct xctx *wc_, void *ctx, unsigned part, unsigned parts)
{
    xctx *const wc = (xctx *)wc_;
    (void)ctx; (void)parts;
    const uint32_t a = wc->r[4] - 16u, v = 0xA5000000u | (part << 16) | 0x5A5Au;
    memcpy(g_xram + wc->stk_bias + a, &v, 4);                        /* as X_SW32 writes it (the stack fast path) */
    g_st[part].ok = X_M32(a) == v;                                    /* read back through the table */
    g_st[part].tid = (uint32_t)sceKernelGetThreadId(); g_st[part].mask = (uint32_t)sceKernelGetThreadCpuAffinityMask(0);
    g_st[part].par = wc->par; g_st[part].esp = wc->r[4]; g_st[part].bias = wc->stk_bias;
}
void dpl_par_selftest(xctx *c)
{
    const unsigned nw = dpl_par_typed_workers();
    memset(g_st, 0, sizeof g_st);
    dpl_par_run_typed(selftest_part, (const struct xctx *)c, NULL, DPL_PAR_MAX);
    for (unsigned p = 0; p < DPL_PAR_MAX; ++p)
        xk_os_log("[par] typed self test part %u: thread %08X mask %08X, par %u, esp %08X, stack bias %08X, write / read back %s\n",
                  p, g_st[p].tid, g_st[p].mask, g_st[p].par, g_st[p].esp, g_st[p].bias, g_st[p].ok ? "OK" : "FAILED");
    xk_os_log("[par] typed self test: %u workers; the caller's context untouched: esp %08X\n", nw, c->r[4]);
}
