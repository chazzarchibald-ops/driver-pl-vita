/* dpl_tick.c - the tick thread (the port's Phase 4, results/tick_thread_design.txt; the coordinator's DplScheduler row
 * 0x1DB630 with its switch dpl_tick_mode): the scheduler's events of one call before its render step - the 120 Hz
 * simulation ticks, the state machines and input poll, 3D audio, the sound streams, the deferred destruction - run on
 * core 2 (DPL_ROLE_TICK) on a guest context of their own.
 *
 * The context belongs to a guest thread made for it (never run as a fiber): its own KTHREAD, so the guest's critical
 * sections see a second owner (the CRT heap's lock is taken by both sides), its own KPCR (fs), its own TLS block
 * initialised from the image's template as for a new XAPI thread (found through its KPCR's StackBase), and a stack of
 * its own for the overlapped mode (SYNC TEST runs on the game thread's stack: dpl_tick_run). The kernel knows the host thread by its TLS base (xk_aux_register): there xk_cur is this
 * thread, waits and yields poll on the host instead of switching core 0's fibers, critical sections take the atomic
 * path. Xita's runtime knows the context as xv_aux_ctx2: no fiber preemption, its own indirect-call cache, and the
 * HLEs reached by an indirect call are counted per import for the 5 s line (xv_aux_hle / xv_aux_kernel,
 * dpl_offload.c).
 *
 * dpl_tick_run(c, fn, arg) - SYNC TEST (dpl_tick_mode 1): fn(tc, arg) runs on core 2 while core 0 waits on a host
 * semaphore; nothing else of the game runs meanwhile, so it tests the plumbing (the context, the kthread, the HLEs on
 * another core), not concurrency. Returns 0 when it can't run fn (then the row runs it inline). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include "xk.h"
#include "dpl_cores.h"
#include "xv_prof_threads.h"   /* r281: XV_PROF_THREADS (the profiling build): xv_cur_fn per host thread */

#define TLOG(...) xk_os_log("[tick] " __VA_ARGS__)
extern xctx *volatile xv_aux_ctx2;                /* xv_x86rt.c */
enum { TICK_ROLE = DPL_ROLE_TICK };

static xk_thread *g_tk;                           /* the tick's guest thread: identity, context, stack */
static uint32_t g_tk_esp0;                        /* its context's stack top */
static uint32_t g_tk_bias0;                       /* its own stack bias (its stack's arena run; SYNC TEST overwrites tc's) */
static SceUID g_tk_go = -1, g_tk_done = -1, g_tk_tid = -1;
static int g_tk_failed;                           /* made once; a failure leaves the batches on core 0 */
static void (*volatile g_tk_fn)(xctx *tc, void *arg);
static void *volatile g_tk_arg;
static volatile uint64_t g_tk_us;                 /* time in the batches on core 2 (5 s period) */
static uint64_t g_tk_wait_us;                     /* core 0's waits for them (5 s period) */
static unsigned g_tk_runs, g_tk_bad_esp;
uint32_t dpl_tick_runs;                           /* statistics: batches run on core 2 */

static int tk_entry(SceSize args, void *argp)
{
    (void)args; (void)argp;
    uint32_t fpscr;                               /* as the guest's fibers: no flush-to-zero, no default NaN */
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    fpscr &= ~0x03000000u;
    __asm__ volatile("vmsr fpscr, %0" :: "r"(fpscr));
    xk_aux_register(g_tk);                        /* this host thread runs guest code as g_tk */
    for (;;) {
        {   const int wr = sceKernelWaitSema(g_tk_go, 1, NULL);   /* r423: the retry as before, now logged */
            if (wr < 0) {
                static unsigned nf;
                if (nf++ < 8u || nf % 1000u == 0)
                    TLOG("[fail] the tick thread's go wait failed (0x%08X, %u so far): waiting again after 1 ms\n", (unsigned)wr, nf);
                sceKernelDelayThread(1000); continue;
            }
        }
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        g_tk_fn(&g_tk->ctx, g_tk_arg);
        g_tk_us += sceKernelGetProcessTimeWide() - t0;
        sceKernelSignalSema(g_tk_done, 1);
    }
    return 0;
}

static int tk_start(void)
{
    if (g_tk_tid >= 0) return 1;
    if (g_tk_failed) return 0;
    g_tk_failed = 1;                              /* until made */
    g_tk = xk_thread_create(0x40000, 0, 0, 0, 0, 1);   /* suspended, never resumed: its context and identity only */
    if (!g_tk) { TLOG("[fail] no guest thread for the tick's context: the batches stay on core 0\n"); return 0; }
    xk_thread_tls_init(g_tk);
    g_tk_esp0 = g_tk->ctx.r[4];
    g_tk_bias0 = g_tk->ctx.stk_bias;
    g_tk_go = sceKernelCreateSema("dpl_tick_go", 0, 0, 1, NULL);
    g_tk_done = sceKernelCreateSema("dpl_tick_done", 0, 0, 1, NULL);
    /* priority as the region thread's; 256 KB of host stack (the generated code's host frames) */
    SceUID t = dpl_cores_create("dpl_tick", tk_entry, 0x10000100, 256 * 1024, TICK_ROLE);
    if (g_tk_go < 0 || g_tk_done < 0 || t < 0) {
        TLOG("[fail] the tick thread: semas %08X / %08X, thread %08X\n", (unsigned)g_tk_go, (unsigned)g_tk_done, (unsigned)t);
        return 0;
    }
    xv_aux_ctx2 = &g_tk->ctx;                     /* before it can run guest code */
    int r = sceKernelStartThread(t, 0, NULL);
    if (r < 0) { TLOG("[fail] the tick thread: start 0x%08X\n", (unsigned)r); xv_aux_ctx2 = NULL; return 0; }
    g_tk_tid = t; g_tk_failed = 0;
    TLOG("the tick thread %08X on core %d: guest thread %d (kthread %08X), stack %08X..%08X, fs %08X, esp %08X\n",
         (unsigned)t, dpl_cores_role_core(TICK_ROLE), g_tk->id, g_tk->kthread,
         g_tk->stack_limit, g_tk->stack_base, g_tk->ctx.fs_base, g_tk_esp0);
    return 1;
}

int dpl_tick_run(xctx *c, void (*fn)(xctx *tc, void *arg), void *arg)
{
    if (!fn || !tk_start()) return 0;
    xctx *const tc = &g_tk->ctx;
    /* SYNC TEST runs the batch ON THE GAME THREAD'S STACK (the coordinator, handoff_tick1): the batch dereferences
     * stack addresses earlier code left in globals (0x310CA4, 0x386078, ...), so on a stack of its own it reads other
     * dead-stack data through them (vehicle physics floats 2.95e19 for 30.79 in the harness). Core 0 waits for it, so
     * sharing is safe; the caller's registers come back unchanged (they are never written). */
    for (int i = 0; i < 8; ++i) tc->r[i] = c->r[i];
    tc->stk_bias = c->stk_bias;
    tc->df = c->df; tc->fcw = c->fcw; tc->fsw = c->fsw; tc->fsp = c->fsp;   /* x87 control as the caller's */
    tc->preempt = 20000;
    g_tk_fn = fn; g_tk_arg = arg;
    const uint64_t w0 = sceKernelGetProcessTimeWide();
    sceKernelSignalSema(g_tk_go, 1);
    for (unsigned k = 1;; ++k) {                  /* SYNC TEST: core 0 waits for the batch (r423: a failed wait logged and
                                                   * waited again; UNKNOWN_SEMA_ID / WAIT_DELETE return without it) */
        const int wr = sceKernelWaitSema(g_tk_done, 1, NULL);
        if (wr >= 0) break;
        static unsigned nf;
        const int gone = wr == (int)0x80028101 || wr == (int)0x80028006;
        if (nf++ < 8u || nf % 1000u == 0)
            TLOG("[fail] SYNC TEST: core 0's wait for the batch failed (0x%08X, %u in a row): %s\n", (unsigned)wr, k,
                 gone ? "returns without it" : "waiting again after 1 ms");
        if (gone) break;
        sceKernelDelayThread(1000);
    }
    g_tk_wait_us += sceKernelGetProcessTimeWide() - w0;
    if (tc->r[4] != c->r[4] && g_tk_bad_esp++ < 4)
        TLOG("[fail] a batch left esp at %08X (it started at %08X)\n", tc->r[4], c->r[4]);
    g_tk_runs++; dpl_tick_runs++;
    return 1;
}

/* TICK THREAD ON (mode 2, the coordinator's dpl_sched_outer with its snapshot dpl_snap_hle.c): the batch is started on
 * core 2 and runs while core 0 draws the frame; the next scheduler call waits for it (dpl_tick_wait) before the
 * snapshot's merge. Unlike SYNC TEST the batch runs on the tick context's OWN stack (core 0 keeps running on its own),
 * so the game's dangling stack pointers read other dead-stack data there - accepted (the coordinator: undefined in the
 * original too). One batch in flight at most. */
/* TICK THREAD ON's one-time set-up, on the game thread before the first batch: the menu calls it at the switch to ON
 * (dpl_menu.c tickmode_frame) - the scheduler takes the snapshot (dpl_snap_begin) before it starts a batch, so the
 * first batch must find the game stack set already; dpl_tick_start calls it too (a no-op after the first time). */
void dpl_tick_on_prepare(void)
{
    {   /* r264: page-table writes during a batch reach its T (the coordinator's dpl_snap_map_page; xk_mem.c map_page) */
        extern void dpl_snap_map_page(uint32_t vpage, uint32_t arena_off) __attribute__((weak));
        extern void (*xk_map_hook)(uint32_t vpage, uint32_t arena_off);
        if (dpl_snap_map_page && !xk_map_hook) { xk_map_hook = dpl_snap_map_page; TLOG("page-table writes during a batch go to its table too (map hook)\n"); }
    }
    {   /* the snapshot never shadows a stack (the coordinator's dpl_snap_exclude, 8 ranges; tk_learn drops every
         * thread's stack pages itself, threads made later included) */
        extern void dpl_snap_exclude(uint32_t lo, uint32_t hi) __attribute__((weak));
        extern void dpl_snap_stack(uint32_t lo, uint32_t hi) __attribute__((weak));
        static int gamestack;
        if (!gamestack && dpl_snap_stack && xk_cur && xk_cur->stack_base > xk_cur->stack_limit) {
            /* the batch runs at the game thread's own stack addresses, on a private copy (the coordinator's
             * dpl_snap_hle.c): the game keeps stack addresses in globals (0x310CA4, 0x386078, ...), which on the
             * tick's own stack read core 0's dead stack (r252x: a float called, the first ON batch). The game thread
             * is the one making this call (core 0). */
            dpl_snap_stack(xk_cur->stack_limit, xk_cur->stack_base);
            TLOG("the batches run at the game thread's stack %08X..%08X (a copy each batch)\n", xk_cur->stack_limit, xk_cur->stack_base);
            gamestack = 1;
        }
        static int excluded;
        if (!excluded && dpl_snap_exclude) {
            uint32_t st[8][2];
            const unsigned n = xk_thread_stacks(st, 8);
            for (unsigned i = 0; i < n; ++i) dpl_snap_exclude(st[i][0], st[i][1]);
            excluded = 1;
        }
    }
    {   /* the image pages this build's code reaches through the page table (the profile's image_live_pages, from the
         * generated xv_fn_table.c): the snapshot may shadow those and no others - its list and the code's can't differ */
        extern void dpl_snap_set_img_live(const uint32_t *pages, uint32_t n) __attribute__((weak));
        extern const uint32_t xv_image_live_pages[] __attribute__((weak));
        extern const unsigned xv_image_live_count __attribute__((weak));
        static int told;
        if (!told && dpl_snap_set_img_live && xv_image_live_pages && &xv_image_live_count) {
            dpl_snap_set_img_live(xv_image_live_pages, xv_image_live_count);
            TLOG("the snapshot's image pages: the build's %u live pages\n", xv_image_live_count);
            told = 1;
        }
    }
}
static volatile int g_tk_inflight;
uint32_t dpl_tick_async;                          /* statistics: batches started by dpl_tick_start */
int dpl_tick_start(xctx *c, void (*fn)(xctx *tc, void *arg), void *arg)
{
    if (!fn || g_tk_inflight || !tk_start()) return 0;
    xctx *const tc = &g_tk->ctx;
    for (int i = 0; i < 8; ++i) tc->r[i] = c->r[i];
    tc->r[4] = g_tk_esp0;                         /* its own stack (saved when it was made: SYNC TEST overwrites the bias) */
    tc->stk_bias = g_tk_bias0;
    tc->df = c->df; tc->fcw = c->fcw; tc->fsw = c->fsw; tc->fsp = c->fsp;
    tc->preempt = 20000;
    g_tk_fn = fn; g_tk_arg = arg;
    dpl_tick_on_prepare();                        /* once (the menu calls it first, at the switch to ON) */
    g_tk_inflight = 1;
    xk_aux_busy = 1;                              /* overlapped: DirectSound completes each side's own streams (xd3d.c) */
#if defined(XV_CTX_XPT)
    {   /* the batch's own write stamp (the checked build's learning, below): never 0 and never core 0's epoch */
        extern volatile uint32_t xv_aux_epoch;
        static uint32_t n;
        xv_aux_epoch = 0x80000000u | (++n & 0x7FFFFFFFu);
    }
#endif
    sceKernelSignalSema(g_tk_go, 1);
    dpl_tick_async++;
    return 1;
}
#if defined(XV_CTX_XPT) && (defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES))
/* The snapshot's learning (the checked build, or XV_STAMP_WRITES): the arena pages the batch stamped with its own
 * epoch (xv_page_epoch: X_GW and the host writes on this thread) mapped back to guest pages - a snapshot shadow by the
 * snapshot (dpl_snap_guest_page), else the kernel's reverse map - and handed to dpl_snap_note before the merge. Pages
 * core 0 wrote after the batch carry core 0's stamp and are missed this time; W learns over batches.
 * Never a stack page (any guest thread's, the tick's own included): the generated code reaches a stack through the
 * context's bias, not the page table, so a shadowed stack page would be two copies of one stack - the bias accesses
 * on the live page, the pointer accesses (X_G of a stack address) on the shadow. Those are counted, not noted. */
extern uint32_t dpl_snap_guest_page(uint32_t arena_off) __attribute__((weak));
extern void dpl_snap_note(const uint32_t *pages, uint32_t n) __attribute__((weak));
uint32_t dpl_tick_learned, dpl_tick_learn_calls, dpl_tick_learn_stack;   /* statistics: pages noted, batches, stack pages left out */
static void tk_learn(void)
{
    extern volatile uint32_t xv_aux_epoch;
    static uint32_t pages[4096], stk[64][2];
    const unsigned ns = xk_thread_stacks(stk, 64);
    const uint32_t ep = xv_aux_epoch, np = xv_page_count < XV_PAGE_EPOCH_ENTRIES ? xv_page_count : XV_PAGE_EPOCH_ENTRIES;
    uint32_t n = 0;
    for (uint32_t ap = 0; ap < np && n + 2 <= sizeof pages / sizeof pages[0]; ++ap) {
        if (xv_page_epoch[ap] != ep) continue;
        uint32_t vp[2]; unsigned k;
        const uint32_t sg = dpl_snap_guest_page ? dpl_snap_guest_page(ap << 12) : ~0u;
        if (sg != ~0u) { vp[0] = sg; k = 1; } else k = xk_mem_vpages_of(ap, vp);
        for (unsigned i = 0; i < k; ++i) {
            const uint32_t lo = vp[i] << 12;
            unsigned s = 0;
            while (s < ns && !(lo < stk[s][1] && lo + 0x1000u > stk[s][0])) ++s;
            if (s < ns) { dpl_tick_learn_stack++; continue; }
            pages[n++] = vp[i];
        }
    }
    if (dpl_snap_note) dpl_snap_note(pages, n);
    dpl_tick_learned += n; dpl_tick_learn_calls++;
}
#else
static void tk_learn(void) {}
#endif
#if defined(XV_CHECK_GUEST_ADDRESS)
/* The checked build's address policy (xv_x86rt.h calls it for an MMIO address, 0xFD000000 and up, or one that
 * translates to the trash page - the unmapped window). The port reads and writes the trash page there as the release
 * build does; this counts them and names the first pages (with the function, when the build tracks it). */
#ifndef xv_cur_fn
extern volatile uint32_t xv_cur_fn __attribute__((weak));
#endif
uint32_t dpl_checked_unmapped, dpl_checked_mmio;
void xv_check_guest_address(uint32_t address)
{
    static uint32_t told[16]; static unsigned nt;
    const int mmio = address >= 0xFD000000u;
    if (mmio) dpl_checked_mmio++; else dpl_checked_unmapped++;
    for (unsigned i = 0; i < nt; ++i) if (told[i] == address >> 12) return;
    if (nt >= 16) return;
    told[nt++] = address >> 12;
    xk_os_log("[checked] %s address %08X (fn %08X%s)\n", mmio ? "MMIO" : "unmapped", address,
              &xv_cur_fn ? xv_cur_fn : 0u, xk_on_aux() ? ", tick thread" : "");
}
#endif
void dpl_tick_wait(xctx *c)
{
    (void)c;
    if (!g_tk_inflight) return;
    const uint64_t w0 = sceKernelGetProcessTimeWide();
    /* r265 (the r264x freeze: core 0 waited here for good, no line said so): every 3 s of waiting, the batch's
     * registers as its thread last left them (racy, for the log only); its own preempt samples ("aux preempt") say
     * where it loops, none of them means it sits in a host wait (a lock) */
    for (unsigned waited = 0; ; ) {
        SceUInt to = 3000000;
        if (sceKernelWaitSema(g_tk_done, 1, &to) >= 0) break;
        waited += 3;
        const xctx *const t = &g_tk->ctx;
        TLOG("[fail] core 0 has waited %u s for the tick batch: its esp %08X regs %08X %08X %08X %08X %08X %08X %08X "
             "eip_hint %08X\n", waited, t->r[4], t->r[0], t->r[1], t->r[2], t->r[3], t->r[5], t->r[6], t->r[7], t->eip_hint);
    }
    g_tk_wait_us += sceKernelGetProcessTimeWide() - w0;
    g_tk_inflight = 0;
    xk_aux_busy = 0;
    g_tk_runs++; dpl_tick_runs++;
    tk_learn();                                   /* the stamp builds: the batch's pages to the snapshot (before its merge) */
}
/* the snapshot's pool: arena pages past the guest's (xk_mem_snap_pool; none unless the build reserves them). r311: less
 * the pages at its top M7's AI holds (dpl_m7.c, AI ONE TICK LATE); dpl_snap_pool_given tells M7 the snapshot has its
 * share already (M7 then refuses to start: the snapshot sized itself to the whole pool) */
int dpl_snap_pool_given;
uint32_t dpl_snap_pool(uint32_t *pages)
{
    extern uint32_t dpl_m7_pool_taken;
    extern uint32_t dpl_pj_pool_taken;                /* r3xx (dpl/dpl_tick2w_port.c): the physics job's, at the bottom */
    uint32_t n = 0;
    const uint32_t base = xk_mem_snap_pool(&n);
    n = n > dpl_m7_pool_taken + dpl_pj_pool_taken ? n - dpl_m7_pool_taken - dpl_pj_pool_taken : 0u;
    if (pages) *pages = n;
    dpl_snap_pool_given = 1;
    return n ? base + dpl_pj_pool_taken * 0x1000u : 0u;
}
/* the game heap's lock (the coordinator's allocator rows with dpl_heap_lock on: core 0 and the tick both allocate) */
static SceKernelLwMutexWork g_heap_mx;
static volatile int g_heap_mx_made;
void dpl_heap_enter(void)
{
    if (!__atomic_load_n(&g_heap_mx_made, __ATOMIC_ACQUIRE)) {
        static volatile int making;
        if (!__atomic_exchange_n(&making, 1, __ATOMIC_ACQ_REL)) {
            sceKernelCreateLwMutex(&g_heap_mx, "dpl_heap", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
            __atomic_store_n(&g_heap_mx_made, 1, __ATOMIC_RELEASE);
        } else while (!__atomic_load_n(&g_heap_mx_made, __ATOMIC_ACQUIRE)) sceKernelDelayThread(10);
    }
    sceKernelLockLwMutex(&g_heap_mx, 1, NULL);
}
void dpl_heap_leave(void) { if (g_heap_mx_made) sceKernelUnlockLwMutex(&g_heap_mx, 1); }

/* The HLEs a batch reaches by indirect calls (xv_aux_hle / xv_aux_kernel, dpl_offload.c, for xv_aux_ctx2): counted
 * per address for the 5 s line (direct HLE calls from generated code are not seen here) */
enum { TN = 64 };
static struct { uint32_t addr; uint32_t n; uint8_t kernel; } g_tn[TN];
static unsigned g_tn_lost;
void dpl_tick_note(uint32_t addr, int kernel)
{
    unsigned h = (addr >> 2) & (TN - 1u);
    for (unsigned k = 0; k < TN; ++k, h = (h + 1u) & (TN - 1u)) {
        if (g_tn[h].addr == addr) { g_tn[h].n++; return; }
        if (!g_tn[h].addr) { g_tn[h].addr = addr; g_tn[h].n = 1; g_tn[h].kernel = (uint8_t)(kernel != 0); return; }
    }
    g_tn_lost++;
}

/* the 5 s stats block (dpl_offload_report) */
extern int dpl_tick_mode __attribute__((weak));   /* the coordinator's DplScheduler row (dpl_ticksched_hle.c) */
extern uint32_t dpl_tick_batches __attribute__((weak)), dpl_tick_inline __attribute__((weak)), dpl_tick_steps __attribute__((weak));
void dpl_tick_report(double fr)
{
    if (&dpl_tick_inline && dpl_tick_inline) {    /* batches the row ran inline (no hook, or dpl_tick_run said no) */
        static uint32_t last;
        if (dpl_tick_inline != last) { TLOG("%u batches ran on core 0 instead (%u so far)\n", dpl_tick_inline - last, dpl_tick_inline); last = dpl_tick_inline; }
    }
    if (&dpl_tick_steps && g_tk_runs) {
        static uint32_t last_steps;
        TLOG("%.1f scheduler steps a batch (%u batches so far)\n", (double)(dpl_tick_steps - last_steps) / g_tk_runs,
             &dpl_tick_batches ? dpl_tick_batches : 0u);
        last_steps = dpl_tick_steps;
    }
    {   /* TICK THREAD ON (mode 2): the coordinator's counters (dpl_ticksched_hle.c, dpl_snap_hle.c, dpl_meshsubmit_hle.c) */
        extern uint32_t dpl_tick_on_batches __attribute__((weak)), dpl_tick_on_sync __attribute__((weak));
        extern uint32_t dpl_snap_pages __attribute__((weak)), dpl_snap_merged __attribute__((weak)),
            dpl_snap_conflicts __attribute__((weak)), dpl_snap_live_writes __attribute__((weak)),
            dpl_snap_img_refused __attribute__((weak)), dpl_snap_full __attribute__((weak)),
            dpl_snap_dropped __attribute__((weak)), dpl_snap_table_copies __attribute__((weak));
        extern uint32_t dpl_mesh_queued __attribute__((weak)), dpl_mesh_replayed __attribute__((weak)),
            dpl_mesh_inline __attribute__((weak)), dpl_mesh_full __attribute__((weak));
        extern uint32_t dpl_snap_additive __attribute__((weak)), dpl_snap_added __attribute__((weak));   /* the emitter clocks */
        extern uint32_t dpl_tick_on_serial __attribute__((weak)), dpl_snap_notes __attribute__((weak));   /* the warm-up */
        extern uint32_t dpl_tick_on_gamestack __attribute__((weak));   /* batches run at the game thread's stack (a copy) */
        extern uint32_t dpl_tick_inline_builds __attribute__((weak));   /* builds run inline in a batch (a queue full: a miss) */
        extern uint32_t xk_file_span_mismatch __attribute__((weak));    /* file reads the old span rule would have misplaced (xk_file.c) */
        extern uint32_t dpl_snap_img_pages[] __attribute__((weak)), dpl_snap_img_pages_n __attribute__((weak));
        extern uint32_t dpl_part_calls __attribute__((weak)), dpl_part_calls_snap __attribute__((weak)),
            dpl_part_queued __attribute__((weak)), dpl_part_replayed __attribute__((weak)),
            dpl_part_inline __attribute__((weak)), dpl_part_full __attribute__((weak));   /* the tick's particle builds */
#define TKV(x) (&(x) ? (x) : 0u)
        if (&dpl_tick_mode && dpl_tick_mode == 2)
            xk_os_log("[render]   tick ON: batches %u (sync %u, run before the frame %u, learned %u, on the game's stack %u, inline builds %u, file spans split %u); snapshot W %u pages, merged %u, conflicts %u, live writes %u, "
                      "image refused %u, full %u, dropped %u, table copies %u; meshes queued %u replayed %u inline %u full %u; "
                      "clocks %u merged as sums %u; particle builds %u (%u in batches) queued %u replayed %u inline %u full %u"
#if defined(XV_CTX_XPT) && (defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES))
                      "; learned %u pages in %u batches (%u stack pages left out)"
#endif
                      " (so far)\n", TKV(dpl_tick_on_batches), TKV(dpl_tick_on_sync), TKV(dpl_tick_on_serial), TKV(dpl_snap_notes), TKV(dpl_tick_on_gamestack), TKV(dpl_tick_inline_builds), TKV(xk_file_span_mismatch),
                      TKV(dpl_snap_pages), TKV(dpl_snap_merged),
                      TKV(dpl_snap_conflicts), TKV(dpl_snap_live_writes), TKV(dpl_snap_img_refused), TKV(dpl_snap_full),
                      TKV(dpl_snap_dropped), TKV(dpl_snap_table_copies), TKV(dpl_mesh_queued), TKV(dpl_mesh_replayed),
                      TKV(dpl_mesh_inline), TKV(dpl_mesh_full), TKV(dpl_snap_additive), TKV(dpl_snap_added),
                      TKV(dpl_part_calls), TKV(dpl_part_calls_snap), TKV(dpl_part_queued), TKV(dpl_part_replayed),
                      TKV(dpl_part_inline), TKV(dpl_part_full)
#if defined(XV_CTX_XPT) && (defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES))
                      , dpl_tick_learned, dpl_tick_learn_calls, dpl_tick_learn_stack
#endif
                      );
        if (&dpl_tick_mode && dpl_tick_mode == 2 && dpl_snap_img_pages && &dpl_snap_img_pages_n && dpl_snap_img_pages_n) {
            /* the image pages a batch wrote that W can't hold (not in this build's live list): they keep ON serial;
             * the cure is the profile's image_live_pages */
            char line[600]; unsigned o = 0;
            o += (unsigned)snprintf(line, sizeof line, "[render]   tick ON: image pages refused (%u):", dpl_snap_img_pages_n);
            for (uint32_t i = 0; i < dpl_snap_img_pages_n && o + 8 < sizeof line; ++i)
                o += (unsigned)snprintf(line + o, sizeof line - o, " %X", dpl_snap_img_pages[i]);
            xk_os_log("%s\n", line);
        }
        if (&dpl_tick_mode && dpl_tick_mode == 2) {   /* r259: the learning's split, the region join, the conflict ring */
            extern uint32_t dpl_snap_relearned __attribute__((weak)), dpl_snap_fresh_writes __attribute__((weak)),
                dpl_snap_miss_writes __attribute__((weak)), dpl_snap_evicted __attribute__((weak)),
                dpl_tick_pre_begins __attribute__((weak)), dpl_tick_region_joins __attribute__((weak)),
                dpl_tick_region_waits __attribute__((weak)), dpl_tick_pre_joins __attribute__((weak)),
                dpl_snap_conflicts_pinned __attribute__((weak)), dpl_snap_conflicts_fresh __attribute__((weak));
            extern uint64_t dpl_tick_region_wait_us __attribute__((weak));
            extern uint32_t dpl_snap_conflict_ring[64][5] __attribute__((weak)), dpl_snap_conflict_seq __attribute__((weak));
            xk_os_log("[render]   tick ON: misses %u (relearned %u, fresh %u), evicted %u; draw passes joined first %u of %u "
                      "(at the join %u; still drawing %u times, %.1f ms); conflicts in pinned pages %u, in blocks the batch "
                      "allocated %u (so far)\n", TKV(dpl_snap_miss_writes), TKV(dpl_snap_relearned), TKV(dpl_snap_fresh_writes),
                      TKV(dpl_snap_evicted), TKV(dpl_tick_region_joins), TKV(dpl_tick_pre_begins), TKV(dpl_tick_pre_joins),
                      TKV(dpl_tick_region_waits), (&dpl_tick_region_wait_us ? dpl_tick_region_wait_us : 0u) / 1000.0,
                      TKV(dpl_snap_conflicts_pinned), TKV(dpl_snap_conflicts_fresh));
            {   /* r278: the mid-frame start (dpl_ticksched_hle.c dpl_tick_on_mid; DEFER GAME UPDATE removed), the overlapped
                 * batches' live writes, the D3D guard's waits on the tick thread (xd3d.c), and the map hook */
                extern int dpl_tick_on_mid __attribute__((weak));
                extern uint32_t dpl_tick_mid_started __attribute__((weak)), dpl_tick_mid_after __attribute__((weak)),
                    dpl_tick_on_ovl_misses __attribute__((weak)), dpl_tick_on_ovl_refused __attribute__((weak)),
                    dpl_tick_on_ovl_missed __attribute__((weak)), xd3d_rg_aux_waits __attribute__((weak)),
                    dpl_snap_maps __attribute__((weak)), dpl_snap_maps_w __attribute__((weak));
                xk_os_log("[render]   tick ON: batch start %s: at the mid point %u, after the frame %u; overlapped batches' live "
                          "writes: misses %u, refused image pages %u, in %u batches; the tick thread waited for the draw passes "
                          "%u times; page-table writes into the batch's table %u (of its snapshot pages %u) (so far)\n",
                          &dpl_tick_on_mid && dpl_tick_on_mid ? "MID-FRAME" : "before the frame",
                          TKV(dpl_tick_mid_started), TKV(dpl_tick_mid_after), TKV(dpl_tick_on_ovl_misses),
                          TKV(dpl_tick_on_ovl_refused), TKV(dpl_tick_on_ovl_missed), TKV(xd3d_rg_aux_waits),
                          TKV(dpl_snap_maps), TKV(dpl_snap_maps_w));
                static uint32_t maps_w_seen;
                if (&dpl_snap_maps_w && dpl_snap_maps_w != maps_w_seen) {
                    xk_os_log("[fail] tick ON: %u snapshot page(s) remapped during a batch (the join merges into the new page)\n",
                              dpl_snap_maps_w - maps_w_seen);
                    maps_w_seen = dpl_snap_maps_w;
                }
            }
            static uint32_t seen;                     /* the ring's entries new since the last line (64 at most) */
            if (dpl_snap_conflict_ring && &dpl_snap_conflict_seq) {
                const uint32_t seq = dpl_snap_conflict_seq;
                if (seq < seen) seen = 0;             /* the snapshot was reset (a mode change) */
                uint32_t from = seq - seen > 64u ? seq - 64u : seen;
                uint32_t last_blk = 0;
                for (uint32_t k = from; k < seq; ++k) {
                    const uint32_t *e = dpl_snap_conflict_ring[k & 63u];
                    xk_os_log("[render]   tick ON conflict: batch %u address %08X pristine %08X batch %08X live %08X\n",
                              e[0], e[1], e[2], e[3], e[4]);
                    /* r260 (the coordinator's check): the 0x30-byte heap blocks 0x389FD0..0x38A50F - the object's n and
                     * buffer at +4 / +8 now (0 on an object in use = the r259 freed-head loss), once per block */
                    if (e[1] >= 0x389FD0u && e[1] < 0x38A510u) {
                        const uint32_t b = 0x389FD0u + (e[1] - 0x389FD0u) / 0x30u * 0x30u;
                        if (b != last_blk)
                            xk_os_log("[render]     block %08X now: +4 %08X +8 %08X +14 %08X +18 %08X\n", b, X_M32(b + 4u),
                                      X_M32(b + 8u), X_M32(b + 0x14u), X_M32(b + 0x18u));
                        last_blk = b;
                    }
                }
                seen = seq;
            }
        }
#undef TKV
    }
#if defined(XV_CHECK_GUEST_ADDRESS)
    xk_os_log("[render]   checked: %u unmapped and %u MMIO accesses (so far)\n", dpl_checked_unmapped, dpl_checked_mmio);
#endif
    if (!g_tk_runs && g_tk_tid < 0) return;
    const uint64_t us = g_tk_us; g_tk_us = 0;
    xk_os_log("[render]   tick thread (core %d, %s): %.2f batches a frame, %.1f ms a frame in them, core 0 waited %.1f ms "
              "a frame (%u batches so far)\n", dpl_cores_role_core(TICK_ROLE),
              &dpl_tick_mode && dpl_tick_mode == 2 ? "ON" : "SYNC TEST",
              fr > 0 ? g_tk_runs / fr : 0.0, fr > 0 ? us / 1000.0 / fr : 0.0, fr > 0 ? g_tk_wait_us / 1000.0 / fr : 0.0,
              dpl_tick_runs);
    g_tk_runs = 0; g_tk_wait_us = 0;
    char line[600]; unsigned o = 0, any = 0;
    o += (unsigned)snprintf(line + o, sizeof line - o, "[render]   tick thread's indirect HLE calls (address: calls):");
    for (unsigned i = 0; i < TN && o + 40 < sizeof line; ++i)
        if (g_tn[i].n) {
            o += (unsigned)snprintf(line + o, sizeof line - o, " %s%08X:%u", g_tn[i].kernel ? "k" : "", g_tn[i].addr, g_tn[i].n);
            g_tn[i].n = 0; any = 1;
        }
    if (g_tn_lost && o + 40 < sizeof line) o += (unsigned)snprintf(line + o, sizeof line - o, " (%u not counted)", g_tn_lost);
    if (any) xk_os_log("%s\n", line);
}
