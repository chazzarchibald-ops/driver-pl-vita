/* dpl_tick2w_port.c - the platform of the second tick's worker jobs (recchain's decomp dpl_tick2w.c, 2026-10-25):
 * group G, EXACT (dpl_group_g, "LIGHT SLOTS ON A WORKER (EXACT)") and the physics job one tick late, NOT EXACT
 * (dpl_phys_lag, "PHYSICS ONE TICK LATE (NOT EXACT)"), both off by default. dpl/decomp/dpl_tick2w.h says what they do.
 * This file gives the drivers:
 *   - the workers: dpl_par's asynchronous typed jobs (dpl_par_start_typed / dpl_par_typed_wait_on), one per worker.
 *     Group G on worker 0 (core 3) with two workers, worker 2 (core 2) with three; the physics job on worker 1
 *     (core 1: M6's worker, idle while the step is the job's). The menu's two WORKER rows move them. G and the job
 *     must not share a worker: the job holds its worker from slot 10 to the next tick's, so G could never start;
 *   - group G's records and log: malloc'ed by its runtime at the first tick (512 pages + 16,384 entries: ~2.7 MB;
 *     dpl_g_plat.pool_pages / log_max); the lay's stamps (write-stamp builds) and the draw-pass offload's dirty pages
 *     (dpl_up_dirty: a laid page of physical RAM is dirty through its 0x80000000 alias);
 *   - the physics job's private pages: the BOTTOM of the snapshot pool (DPL_SNAP_POOL_MB), the game stack's pages +
 *     768 (512 at least), leaving M7's AI its top (dpl_m7_pool_taken, up to the stack's pages + 1024): dpl_tick.c's
 *     dpl_snap_pool leaves dpl_pj_pool_taken out too; the image's writable sections (the XBE's section headers);
 *     the write stamps (form (a*): xv_write_epoch / xv_page_epoch in the DPL_CHECKED / DPL_STAMP_WRITES builds);
 *   - the sync points: the tick guard (dpl_offload.c's dpl_tick_guard_extra2, while PHYSICS ONE TICK LATE is on)
 *     and the menu's requests that call the game (dpl_menu.c calls dpl_tick2w_sync with dpl_m7_port_sync);
 *   - group G's SetVolume calls (0x2A9991, queued by the logging copies) made at the commit: the port's handler on a
 *     scratch frame below core 0's stack pointer, its three dwords put back after it;
 *   - the 5 s lines (dpl_tick2w_report, from dpl_menu.c).
 * Both jobs stay on core 0 (serial, as today) whenever their switch is off, the platform could not be made, or the
 * tick runs off the game fiber or on a snapshot (TICK THREAD ON). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/processmgr.h>
#include "xk.h"
#include "dpl_par.h"
#include "decomp/dpl_tick2w.h"
#include "decomp/dpl_g.h"
#include "decomp/dpl_pj.h"

void xv_hle_DplT0022B850Timed(xctx *restrict c);      /* the entity loop as core 0 runs it (dpl_ticksplit_hle.c) */
void xv_hle_IDirectSoundStream_SetVolume(xctx *c);    /* the port's handler (xv_stubs_default.c: DS_OK, ret 8) */
extern void (*dpl_tick_guard_extra2)(void);           /* dpl_offload.c: called from the tick guard (the patch) */
void dpl_offload_guard_refresh(void);
extern uint8_t dpl_up_dirty[];                        /* dpl_lod_upw_hle.c: pages of 0x80000000..0x8FFFFFFF written */
extern volatile uint32_t xv_xpt_gen;                  /* xk_mem.c: bumped at every write of g_xpt */
#define TLOG(...) xk_os_log(__VA_ARGS__)

uint32_t dpl_pj_pool_taken;                           /* pages at the snapshot pool's bottom the physics job holds */
static uint32_t g_stack_lo, g_stack_hi;               /* the game fiber's guest stack (at the first set-up) */
static uint8_t *g_img_rw;
static int g_guard_on;

/* ---- the workers ---- */
static void (*g_fn[DPL_PAR_MAX])(void *);
static void *g_arg[DPL_PAR_MAX];
static void tramp(struct xctx *wc, void *ctx, unsigned part, unsigned parts)
{
    (void)wc; (void)part; (void)parts;               /* (the jobs run on their own contexts, not the part's) */
    const unsigned wi = (unsigned)(uintptr_t)ctx;
    g_fn[wi](g_arg[wi]);
}
static int plat_start(unsigned wi, void (*job)(void *), void *arg, const xctx *c)
{
    if (wi >= DPL_PAR_MAX - 1u || dpl_par_typed_busy(wi)) return 0;
    g_fn[wi] = job; g_arg[wi] = arg;
    return dpl_par_start_typed(wi, tramp, (const struct xctx *)c, (void *)(uintptr_t)wi);
}
static void plat_join(unsigned wi) { dpl_par_typed_wait_on(wi); }
static unsigned plat_workers(void) { return dpl_par_typed_workers(); }
static uint64_t plat_now(void) { return sceKernelGetProcessTimeWide(); }
static void plat_log(const char *line) { xk_os_log("%s\n", line); }

/* the game fiber's stack around c's esp: 1 and its range, or 0 */
static int game_stack(const xctx *c, uint32_t *lo, uint32_t *hi)
{
    const xk_thread *t = xk_cur;
    if (!t || t->stack_base <= t->stack_limit) return 0;
    *lo = t->stack_limit & ~0xFFFu; *hi = (t->stack_base + 0xFFFu) & ~0xFFFu;
    return c->r[4] >= *lo && c->r[4] < *hi;
}
static int plat_live(const xctx *c)
{
    if (xk_on_aux() || c->xpt != (const uint32_t *)g_xpt) return 0;   /* TICK THREAD ON: a snapshot batch's context */
    if (g_stack_hi) return c->r[4] >= g_stack_lo && c->r[4] < g_stack_hi;
    uint32_t lo, hi;
    return game_stack(c, &lo, &hi);
}

/* ---- group G ---- */
static void g_mark(uint32_t off, uint32_t bytes)
{
    if (!bytes) return;
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
    xv_mark_written(g_xram + off, bytes);             /* core 0's stores: the lay is one */
#endif
    if (off >= xk_mem_image_arena_offset()) return;   /* (physical RAM only: arena page p is guest 0x80000000 + p) */
    for (uint32_t p = off >> 12, e = (off + bytes - 1u) >> 12; p <= e && p < 0x10000u; ++p)
        dpl_up_dirty[p >> 3] |= (uint8_t)(1u << (p & 7u));
}
static uint32_t trash_off(void) { return xk_mem_image_arena_offset() + (xk_mem_image_hi() - xk_mem_image_lo()); }
static int setup_g(const xctx *c)
{
    uint32_t lo, hi;
    if (!game_stack(c, &lo, &hi)) { TLOG("[g] [fail] the tick's esp %08X is not on the game fiber's stack: the light slots stay on core 0\n", c->r[4]); return 0; }
    if (plat_workers() < 1u) { TLOG("[g] [fail] no dpl_par worker for typed jobs (DPL_PAR=0?): the light slots stay on core 0\n"); return 0; }
    memset(&dpl_g_plat, 0, sizeof dpl_g_plat);
    dpl_g_plat.stack_lo = lo; dpl_g_plat.stack_hi = hi;
    dpl_g_plat.trash_off = trash_off();
    dpl_g_plat.arena_bytes = xk_mem_arena_size();
    dpl_g_plat.pool_pages = 512u;                     /* (the fixtures: 161 record pages a tick at most, 1,672 log entries;
                                                       * past these a task aborts to its slot, counted: pool / log) */
    dpl_g_plat.log_max = 16384u;
    dpl_g_plat.mark_written = g_mark;
    g_stack_lo = lo; g_stack_hi = hi;
    dpl_tick2w_plat.stack_lo = lo; dpl_tick2w_plat.stack_hi = hi;
    return 1;
}
/* a queued SetVolume (q: esp, return address, pStream, lVolume) made now: the handler gets the call's three stack
 * dwords on a scratch frame below core 0's esp, put back after it */
static void plat_setvolume(xctx *c, const uint32_t q[4])
{
    xctx t = *c;
    const uint32_t e = c->r[4] - 0x40u;
    uint32_t keep[3];
    for (uint32_t i = 0; i < 3u; ++i) keep[i] = X_M32(e + 4u * i);
    X_W32(e) = q[1]; X_W32(e + 4u) = q[2]; X_W32(e + 8u) = q[3];
    t.r[4] = e;
    xv_hle_IDirectSoundStream_SetVolume(&t);
    for (uint32_t i = 0; i < 3u; ++i) X_W32(e + 4u * i) = keep[i];
}

/* ---- the physics job ---- */
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
static uint32_t ep_new(void) { return __atomic_add_fetch(&xv_write_epoch, 1u, __ATOMIC_RELAXED); }
static uint32_t ep_page(uint32_t ap) { return ap < xv_page_count ? xv_page_epoch[ap] : 0xFFFFFFFFu; }
#endif
static uint32_t xpt_gen(void) { return xv_xpt_gen; }
/* the XBE's writable sections, a byte a page of the image (1: writable, or not known): its section headers (flags bit
 * 0 writable) in guest memory at the image base; anything unreadable leaves every page writable */
static void image_sections(void)
{
    const uint32_t lo = xk_mem_image_lo(), hi = xk_mem_image_hi(), n = (hi - lo) >> 12;
    dpl_tick2w_plat.image_lo = lo; dpl_tick2w_plat.image_hi = hi;
    if (!n || !(g_img_rw = malloc(n))) { dpl_tick2w_plat.image_rw = NULL; return; }
    memset(g_img_rw, 1, n);
    dpl_tick2w_plat.image_rw = g_img_rw;
    const uint32_t nsec = X_M32(lo + 0x11Cu), sh = X_M32(lo + 0x120u);
    if (X_M32(lo) != 0x48454258u || X_M32(lo + 0x104u) != lo || !nsec || nsec > 64u || sh < lo || sh + nsec * 0x38u > hi) {
        TLOG("[phys] the image's section headers not found at %08X: every image page counts as written\n", lo);
        return;
    }
    uint32_t ro = 0;
    for (int pass = 0; pass < 2; ++pass)              /* the read-only sections first, then the writable ones (a page
                                                       * a writable section shares stays writable) */
        for (uint32_t i = 0; i < nsec; ++i) {
            const uint32_t f = X_M32(sh + i * 0x38u), va = X_M32(sh + i * 0x38u + 4u), vs = X_M32(sh + i * 0x38u + 8u);
            if ((int)(f & 1u) != pass || !vs || va < lo || va + vs > hi) continue;
            for (uint32_t p = (va - lo) >> 12; p <= (va + vs - 1u - lo) >> 12; ++p) g_img_rw[p] = (uint8_t)pass;
        }
    for (uint32_t p = 0; p < n; ++p) ro += !g_img_rw[p];
    TLOG("[phys] the image %08X..%08X: %u sections, %u of its %u pages read-only\n", lo, hi, nsec, ro, n);
}
static int setup_pj(const xctx *c)
{
    extern int dpl_tick_mode __attribute__((weak));
    extern int dpl_snap_pool_given;                   /* dpl_tick.c: the tick snapshot took the pool */
    extern uint32_t dpl_m7_pool_taken;                /* dpl_m7.c: M7's AI holds the pool's top */
    if ((&dpl_tick_mode && dpl_tick_mode == 2) || dpl_snap_pool_given) {
        TLOG("[phys] [fail] the tick snapshot holds the private page pool (TICK THREAD ON was used): PHYSICS ONE TICK LATE needs a restart\n");
        return 0;
    }
    uint32_t lo, hi;
    if (!game_stack(c, &lo, &hi)) { TLOG("[phys] [fail] the tick's esp %08X is not on the game fiber's stack: the physics stays on core 0\n", c->r[4]); return 0; }
    if (plat_workers() < 1u) { TLOG("[phys] [fail] no dpl_par worker for typed jobs (DPL_PAR=0?): the physics stays on core 0\n"); return 0; }
    const uint32_t srun = (hi - lo) >> 12;
    uint32_t pages = 0;
    const uint32_t base = xk_mem_snap_pool(&pages);
    const uint32_t m7 = dpl_m7_pool_taken ? dpl_m7_pool_taken : srun + 1024u;   /* (M7's largest ask, if it starts later) */
    uint32_t want = srun + 768u;
    if (pages < m7 + want) want = srun + 512u;
    if (!base || pages < m7 + want) {
        TLOG("[fail] [phys] the private page pool: %u pages wanted beside M7's %u, the snapshot pool has %u (DPL_SNAP_POOL_MB): the physics stays on core 0\n",
             srun + 512u, m7, pages);
        return 0;
    }
    dpl_pj_pool_taken = want;
    memset(&dpl_pj_plat, 0, sizeof dpl_pj_plat);
    dpl_pj_plat.pool_off = base;                      /* the pool's bottom: dpl_snap_pool starts above it */
    dpl_pj_plat.pool_pages = want;
    dpl_pj_plat.stack_lo = lo; dpl_pj_plat.stack_hi = hi;
    dpl_pj_plat.trash_off = base - 0x1000u;           /* (xk_mem_snap_pool returns the trash page + one page) */
    g_stack_lo = lo; g_stack_hi = hi;
    dpl_tick2w_plat.stack_lo = lo; dpl_tick2w_plat.stack_hi = hi;
    if (!g_img_rw) image_sections();
    return 1;
}
static void guard_sync(void) { dpl_tick2w_sync(); }   /* a level change, a menu, a load (the tick guard) */

/* the menu rows' apply (dpl_menu.c): the tick's hooks and the guard follow the switches */
void dpl_tick2w_port_apply(void)
{
    dpl_tick2w_install();
    const int want = dpl_phys_lag != 0;
    if (want != g_guard_on) {
        g_guard_on = want;
        dpl_tick_guard_extra2 = want ? guard_sync : NULL;
        dpl_offload_guard_refresh();
    }
}
/* the port's menu (dpl_menu.c): about to call the game (ERA, MISSION JUMP, spawns, tick mode) */
void dpl_tick2w_port_sync(void) { dpl_tick2w_sync(); }

/* the 5 s lines (dpl_menu.c's report, fr frames in the period) */
void dpl_tick2w_report(double fr)
{
    static char line[1400];
    if (dpl_tick2w_line_g(line, sizeof line, fr)) xk_os_log("%s\n", line);
    if (dpl_tick2w_line_pj(line, sizeof line, fr)) xk_os_log("%s\n", line);
}

__attribute__((constructor)) static void tick2w_plat(void)
{
    dpl_tick2w_platform *const p = &dpl_tick2w_plat;
    p->start = plat_start; p->join = plat_join; p->workers = plat_workers;
#if defined(DPL_LAYOUT_INLINE)
    p->g_worker = 1u;                                 /* core 1 (core_fit_table REVISION 17) */
    p->pj_worker = 2u;                                /* core 2 (the inline layout's third worker) */
#else
    p->g_worker = 0u;                                 /* core 3 (or 1 without CPU 3) */
    p->pj_worker = 1u;                                /* core 1 */
#endif
    p->setup_g = setup_g; p->setup_pj = setup_pj; p->live = plat_live;
    p->setvolume = plat_setvolume;
    p->phys_22b850 = xv_hle_DplT0022B850Timed;
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
    p->epoch_new = ep_new; p->page_epoch = ep_page;
#endif
    p->xpt_gen = xpt_gen;
    p->log = plat_log; p->now_us = plat_now;
}
