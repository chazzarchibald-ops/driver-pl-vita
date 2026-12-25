/* dpl_snap_hle.c - the tick thread's game-state snapshot (item c, step 2; results/tick_on_snapshot.txt).
 *
 * In tick mode 2 (src/dpl_ticksched_hle.c) the scheduler's batch runs on the port's tick context tc on core 2 while
 * core 0 runs the frame. The frame must see the state from before the batch: every guest page the batch may write
 * (the set W) gets a shadow copy, and tc reads and writes through its own page table T, which maps W's pages to the
 * shadows and every other page as g_xpt does. At the join the batch's writes are merged into the live pages.
 * Needs the build's XV_CTX_XPT (the lift's preludes take c->xpt); without it dpl_snap_begin refuses (returns 0), so
 * mode 2 runs as SYNC.
 *
 *   const uint32_t *dpl_snap_begin(xctx *c) core 0, before the batch starts: T and the shadows (and a pristine copy
 *                                            of each); returns T, which the batch installs as its context's xpt
 *                                            (src/dpl_ticksched_hle.c). NULL = cannot (no pool, no XV_CTX_XPT): SYNC.
 *   void dpl_snap_join(xctx *c)              core 0, after the batch ended (dpl_tick_wait), before core 0 goes on:
 *                                            per dword of each W page, where the shadow differs from the pristine
 *                                            copy the batch wrote it: into the live page (the batch runs after the
 *                                            frame in the original's order, so its value wins where both wrote -
 *                                            counted in dpl_snap_conflicts - except in the first 16 bytes of a block
 *                                            the batch freed, where the allocator's links live: src/dpl_heap_hle.c).
 *                                            A page stays in W once learned; it leaves only when W is full and a
 *                                            new page needs room (the one the batch has not written for the longest:
 *                                            dpl_snap_evicted), or, with dpl_snap_age set, after that many batches
 *                                            without a write (r257x's rule at 60: ~230 pages left at once and came
 *                                            back as live writes, a miss each).
 *   void dpl_snap_note(const uint32_t *pages, uint32_t n)
 *                                            the learning input (the port's checked build, at the join, before
 *                                            dpl_snap_join): the guest pages (address >> 12) the batch wrote, from the
 *                                            write stamps. A page not in W was written live (counted in
 *                                            dpl_snap_live_writes); it joins W for the next batch.
 * Additive dwords: floats the batch only adds to and the frame only subtracts from - the particle emitters' pending
 * time (emitter +0x98: the tick adds 0.5 per step, the frame's update consumes whole steps; results/
 * tick_on_lag_review.txt). The per-dword merge would let the batch's value win and lose the frame's subtractions (the
 * clock grows without end and the effects speed up). For these the join adds the batch's change to the live value,
 * live += batch - pristine, exact while every value is a multiple of 0.5. The set is taken on core 0 at each begin
 * from dpl_emitter_clocks (src/dpl_emitters_hle.c, a walk of the effects lists) and dpl_snap_additive_hook (the
 * harness); their pages join W at once.
 * From the port: uint32_t dpl_snap_pool(uint32_t *pages) - the arena offset of a shadow region reserved past the
 * guest's mappings (2 pages per W page) and its size; uint32_t xv_xpt_gen (optional): a counter the runtime bumps
 * whenever it changes g_xpt, so T is re-copied only then (without it, every dpl_snap_begin copies the 4 MB table). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "xv_x86rt.h"

uint32_t dpl_snap_pool(uint32_t *pages) __attribute__((weak));
extern volatile uint32_t xv_xpt_gen __attribute__((weak));
extern uint32_t dpl_heap_freed[], dpl_heap_freed_n, dpl_heap_freed_lost;   /* src/dpl_heap_hle.c */
extern uint32_t dpl_heap_alloced[][2], dpl_heap_alloced_n;                    /* (the blocks the batch allocated) */

enum { DPL_SNAP_TABLE = 1u << 20, DPL_SNAP_WMAX = 1024u, DPL_SNAP_PENDMAX = 1024u };
/* exported switch: W's size limit in pages (at most DPL_SNAP_WMAX; the pool's capacity limits it too: 2 pool pages a
 * W page) - each W page costs two page copies at the begin and a page compare at the join, every batch */
uint32_t dpl_snap_wmax = DPL_SNAP_WMAX;
/* exported switch: 0 = no aging (pages leave W only when it is full); N = a page the batch did not write for N batches
 * leaves (r257x: 60) */
uint32_t dpl_snap_age = 0;

/* statistics (the port's 5 s line) */
uint32_t dpl_snap_batches, dpl_snap_refused, dpl_snap_pages, dpl_snap_merged, dpl_snap_conflicts;
/* a debugging hook (the harness): every conflict the merge sees - the address, the pristine value, the batch's, the live */
void (*dpl_snap_conflict_hook)(uint32_t a, uint32_t pristine, uint32_t batch, uint32_t live);
uint32_t dpl_snap_live_writes, dpl_snap_full, dpl_snap_table_copies, dpl_snap_dropped;
/* the live writes split (2026-10-21, r257x): relearned = to a page that was in W before (it left: aging or eviction);
 * fresh = to a page holding a block the batch itself allocated during the batch (the heap rows' record,
 * src/dpl_heap_hle.c: the frame cannot reach such a block before the join merges the batch's links to it); miss = the
 * ones the scheduler counts as misses (all, or all but the fresh ones with dpl_snap_fresh_ok) */
uint32_t dpl_snap_relearned, dpl_snap_fresh_writes, dpl_snap_miss_writes, dpl_snap_evicted;
int dpl_snap_fresh_ok = 0;                             /* exported switch: 1 = a fresh live write is not a miss */
/* the last 64 conflicts (the port's log): { batch, address, pristine, the batch's value, the live value }, entry
 * seq & 63; dpl_snap_conflict_seq counts every one since the reset. Not the pinned pages': their conflicts are by
 * design (each side fills its own scratch; r259x: 310 of 320 logged were the vertex scratch) and counted apart in
 * dpl_snap_conflicts_pinned, not in dpl_snap_conflicts. Nor in a block the batch allocated: the allocator cleared it live
 * and the batch then wrote its new object there - the batch's value is the one (dpl_snap_conflicts_fresh). */
uint32_t dpl_snap_conflict_ring[64][5], dpl_snap_conflict_seq, dpl_snap_conflicts_pinned, dpl_snap_conflicts_fresh;
/* the additive dwords (above) */
uint32_t dpl_emitter_clocks(xctx *c, uint32_t *addrs, uint32_t max) __attribute__((weak));
uint32_t (*dpl_snap_additive_hook)(xctx *c, uint32_t *addrs, uint32_t max);
uint32_t dpl_snap_additive, dpl_snap_added;        /* statistics: additive dwords at the last begin; merged as sums */

static uint32_t *g_t;                                  /* T */
static uint32_t g_t_gen __attribute__((unused)) = 0xFFFFFFFFu;
static uint32_t g_pool, g_pool_pages __attribute__((unused));   /* arena offset, pages */
static uint32_t g_w[DPL_SNAP_WMAX], g_wn;              /* W: guest page numbers */
static uint32_t g_wage[DPL_SNAP_WMAX];                 /* batches since the batch last wrote the page */
static uint32_t g_pend[DPL_SNAP_PENDMAX], g_pendn;     /* pages to add before the next batch */
static int g_active;
enum { DPL_SNAP_ADDMAX = 2048u };
static uint32_t g_add[DPL_SNAP_ADDMAX] __attribute__((unused)), g_addn;
static uint32_t g_addbits[DPL_SNAP_WMAX][32];          /* per W page: its additive dwords */
static uint32_t g_known[(1u << 20) / 32u];             /* guest pages that were in W at some batch (dpl_snap_relearned) */

/* pages in W at every batch, never aged out: the vertex scratch 0x38FF30..0x3927AC (each side fills its own; the
 * batch's fills feed its queued mesh submissions, src/dpl_meshsubmit_hle.c) and the image temporaries both sides use
 * (0x337714.., 0x3894D0 / 0x389524..): results/tick_on_snapshot.txt 6 */
static const uint32_t g_pin[] = { 0x337u, 0x389u, 0x38Fu, 0x390u, 0x391u, 0x392u };
/* image pages: only the port's profile image_live_pages can be shadowed - the others are read through the pinned
 * image path (X_IMG*, constant addresses), which no context's table covers. Keep in step with the profile. */
static const uint32_t g_img_live0[] = { 0x326u, 0x337u, 0x389u, 0x38Fu, 0x390u, 0x391u, 0x392u, 0x3DFu, 0x3E5u };
static const uint32_t *g_img_live = g_img_live0;
static uint32_t g_img_live_n = sizeof g_img_live0 / sizeof g_img_live0[0];
/* the port's own list (its profile's image_live_pages, guest page numbers), so the two never disagree: a page shadowed
 * here whose loads still go through X_IMG would split in two. Call before the first batch; NULL / 0 = the list above. */
/* the same list as a bitmap for our C's image accesses (src/dpl_img_live.h, XV_CTX_XPT builds): bit p = page p; the
 * built-in nine until the port's list comes (0x326, 0x337, 0x389, 0x38F..0x392, 0x3DF, 0x3E5) */
uint32_t dpl_img_live_bits[64] = { [25] = (1u << 6) | (1u << 23), [28] = (1u << 9) | (1u << 15) | (1u << 16) | (1u << 17) | (1u << 18),
                                   [30] = 1u << 31, [31] = 1u << 5 };
void dpl_snap_set_img_live(const uint32_t *pages, uint32_t n)
{
    if (pages && n) { g_img_live = pages; g_img_live_n = n; } else { g_img_live = g_img_live0; g_img_live_n = sizeof g_img_live0 / sizeof g_img_live0[0]; }
    uint32_t bits[64] = { 0 };
    for (uint32_t i = 0; i < g_img_live_n; ++i)
        if (g_img_live[i] < 0x800u) bits[g_img_live[i] >> 5] |= 1u << (g_img_live[i] & 31u);
    memcpy(dpl_img_live_bits, bits, sizeof bits);
}
uint32_t dpl_snap_img_refused;      /* statistics: image pages the batch wrote that W cannot hold (written live) */
/* those pages, each once (for the port's log: a page here is written live while the frame runs; the cure is adding it to
 * the profile's image_live_pages and to g_img_live above) */
uint32_t dpl_snap_img_pages[256], dpl_snap_img_pages_n;
static void img_refused(uint32_t p)
{
    ++dpl_snap_img_refused;
    for (uint32_t i = 0; i < dpl_snap_img_pages_n; ++i) if (dpl_snap_img_pages[i] == p) return;
    if (dpl_snap_img_pages_n < 256u) dpl_snap_img_pages[dpl_snap_img_pages_n++] = p;
}
uint32_t dpl_snap_notes;            /* statistics: dpl_snap_note calls (the learning runs: the scheduler's warm-up) */
static int img_ok(uint32_t p)
{
    if (p < 0x10u || p >= 0x410u) return 1;
    for (uint32_t i = 0; i < g_img_live_n; ++i) if (g_img_live[i] == p) return 1;
    return 0;
}
static int pinned(uint32_t p) { for (uint32_t i = 0; i < sizeof g_pin / sizeof g_pin[0]; ++i) if (g_pin[i] == p) return 1; return 0; }
static int w_has(uint32_t p) { for (uint32_t i = 0; i < g_wn; ++i) if (g_w[i] == p) return 1; return 0; }
static void __attribute__((unused)) w_add(uint32_t p) { g_w[g_wn] = p; g_wage[g_wn++] = 0; g_known[p >> 5] |= 1u << (p & 31u); }
/* room in W for `extra` more pages within the pool's capacity wcap (2 pool pages each) and dpl_snap_wmax: while there
 * is none, the page the batch has not written for the longest leaves (never a pinned page, never one the last batch
 * wrote: age 0); 0 = no room */
static int __attribute__((unused)) w_room(uint32_t wcap, uint32_t extra)
{
    const uint32_t wmax = dpl_snap_wmax < DPL_SNAP_WMAX ? dpl_snap_wmax : DPL_SNAP_WMAX;
    while (!(g_wn + extra <= wmax && 2u * (g_wn + extra) <= wcap)) {
        uint32_t best = g_wn, age = 0;
        for (uint32_t i = 0; i < g_wn; ++i) if (g_wage[i] > age && !pinned(g_w[i])) { age = g_wage[i]; best = i; }
        if (best == g_wn) return 0;
        g_w[best] = g_w[g_wn - 1u]; g_wage[best] = g_wage[g_wn - 1u]; --g_wn;   /* (W's order does not matter) */
        ++dpl_snap_evicted; ++dpl_snap_dropped;
    }
    return 1;
}
/* the page holds (part of) a block the batch allocated during the batch */
static int heap_fresh(uint32_t p)
{
    const uint32_t lo = p << 12;
    for (uint32_t k = 0; k < dpl_heap_alloced_n; ++k)
        if (dpl_heap_alloced[k][0] - lo < 0x1000u || lo - dpl_heap_alloced[k][0] < dpl_heap_alloced[k][1] - dpl_heap_alloced[k][0]) return 1;
    return 0;
}
static uint8_t *shadow(uint32_t i) { return g_xram + g_pool + (2u * i) * 0x1000u; }
static uint8_t *pristine(uint32_t i) { return g_xram + g_pool + (2u * i + 1u) * 0x1000u; }

/* the checked build's write stamps are per arena page: a stamp on a shadow is a write of the batch to W's page; this
 * maps an arena offset to its guest page (~0 = not one of the current shadows) */
uint32_t dpl_snap_guest_page(uint32_t arena_off)
{
    if (!g_active || arena_off < g_pool || arena_off >= g_pool + 2u * g_wn * 0x1000u) return 0xFFFFFFFFu;
    const uint32_t k = (arena_off - g_pool) >> 12;
    return (k & 1u) ? 0xFFFFFFFFu : g_w[k >> 1];
}

/* guest ranges never shadowed: the stacks (the generated code reaches the stack through the context's stack bias, not
 * the page table, so a shadowed stack page would split in two). The port registers the tick context's stack, and core
 * 0's, before the first batch; notes inside them are dropped (counted). */
enum { DPL_SNAP_EXCL = 8u };
static uint32_t g_ex_lo[DPL_SNAP_EXCL], g_ex_hi[DPL_SNAP_EXCL], g_exn;
uint32_t dpl_snap_excluded;                         /* statistics: notes dropped as excluded */
void dpl_snap_exclude(uint32_t lo, uint32_t hi)    /* guest addresses [lo, hi) */
{
    if (g_exn < DPL_SNAP_EXCL && hi > lo) { g_ex_lo[g_exn] = lo >> 12; g_ex_hi[g_exn] = (hi + 0xFFFu) >> 12; ++g_exn; }
}
/* The game thread's stack for the batch (2026-10-21: r252x's first ON batch trapped calling a float - the game keeps
 * addresses of its stack in globals (0x310CA4, 0x386078, ...) and reads through them, so a batch on a stack of its own
 * read core 0's dead stack there; SYNC TEST, on core 0's stack, never did). The batch runs at core 0's own guest stack
 * addresses on a private copy: dpl_snap_begin copies the registered range (whole pages) into the pool's last pages and
 * maps those guest pages there in T; the scheduler gives the tick context core 0's esp and dpl_snap_stack_bias's bias
 * (the generated code's stack fast path: host = xram + bias + guest address). So stack accesses and the dangling
 * pointers both reach the batch's own copy, as on core 0's stack in the original. The copy is dropped at the join. */
static uint32_t g_gs_lo, g_gs_pages, g_gs_off;
uint32_t dpl_snap_stack_copies;                     /* statistics: batches given the copy */
void dpl_snap_stack(uint32_t lo, uint32_t hi)       /* the port, once: core 0's (the game thread's) stack [lo, hi) */
{
    g_gs_lo = (lo + 0xFFFu) & ~0xFFFu;              /* whole pages inside the range only */
    const uint32_t h = hi & ~0xFFFu;
    g_gs_pages = h > g_gs_lo ? (h - g_gs_lo) >> 12 : 0u;
}
/* 1 and the tick context's stack bias for the batch in flight, 0 when it runs on its own stack (no range registered,
 * or the pool too small) */
int dpl_snap_stack_bias(uint32_t *bias)
{
    if (!g_active || !g_gs_off) return 0;
    *bias = g_gs_off - g_gs_lo;
    return 1;
}
static int excluded(uint32_t p) { for (uint32_t i = 0; i < g_exn; ++i) if (p >= g_ex_lo[i] && p < g_ex_hi[i]) return 1; return 0; }

void dpl_snap_note(const uint32_t *pages, uint32_t n)
{
    ++dpl_snap_notes;
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t p = pages[k];
        if (w_has(p)) continue;
        if (excluded(p)) { ++dpl_snap_excluded; continue; }
        if (!img_ok(p)) { img_refused(p); continue; }
        ++dpl_snap_live_writes;
        if (g_known[p >> 5] >> (p & 31u) & 1u) ++dpl_snap_relearned;
        const int fresh = heap_fresh(p);
        if (fresh) ++dpl_snap_fresh_writes;
        if (!(fresh && dpl_snap_fresh_ok)) ++dpl_snap_miss_writes;
        int dup = 0;
        for (uint32_t j = 0; j < g_pendn && !dup; ++j) dup = g_pend[j] == p;
        if (!dup && g_pendn < DPL_SNAP_PENDMAX) g_pend[g_pendn++] = p;
    }
}

const uint32_t *dpl_snap_begin(xctx *c)
{
    (void)c;
#if !defined(XV_CTX_XPT)
    ++dpl_snap_refused; return NULL;
#else
    if (!g_t) {
        if (!dpl_snap_pool || !(g_t = malloc(DPL_SNAP_TABLE * sizeof *g_t))) { ++dpl_snap_refused; return NULL; }
        g_pool = dpl_snap_pool(&g_pool_pages);
        if (!g_pool_pages) { free(g_t); g_t = NULL; ++dpl_snap_refused; return NULL; }
    }
    const uint32_t gsp = g_gs_pages && g_gs_pages + 2u <= g_pool_pages ? g_gs_pages : 0u;   /* the stack copy's pages */
    const uint32_t wcap = g_pool_pages - gsp;
    const uint32_t gen = &xv_xpt_gen ? xv_xpt_gen : 0xFFFFFFFEu;
    if (gen == 0xFFFFFFFEu || gen != g_t_gen || g_t_gen == 0xFFFFFFFFu) { memcpy(g_t, g_xpt, DPL_SNAP_TABLE * sizeof *g_t); g_t_gen = gen; ++dpl_snap_table_copies; }
    else for (uint32_t i = 0; i < g_wn; ++i) g_t[g_w[i]] = g_xpt[g_w[i]];       /* last batch's W back to live */
    while (g_wn && !w_room(wcap, 0u)) { --g_wn; ++dpl_snap_dropped; }             /* (a capacity that shrank) */
    for (uint32_t i = 0; i < sizeof g_pin / sizeof g_pin[0]; ++i)                  /* the pinned pages first */
        if (!w_has(g_pin[i]) && w_room(wcap, 1u)) w_add(g_pin[i]);
    for (uint32_t j = 0; j < g_pendn; ++j) {                                       /* the pages learned at the join */
        if (w_has(g_pend[j])) continue;
        if (w_room(wcap, 1u)) w_add(g_pend[j]);
        else ++dpl_snap_full;
    }
    g_pendn = 0;
    g_addn = dpl_emitter_clocks ? dpl_emitter_clocks(c, g_add, DPL_SNAP_ADDMAX) : 0u;
    if (g_addn > DPL_SNAP_ADDMAX) g_addn = DPL_SNAP_ADDMAX;
    if (dpl_snap_additive_hook) {
        const uint32_t n = dpl_snap_additive_hook(c, g_add + g_addn, DPL_SNAP_ADDMAX - g_addn);
        g_addn += n < DPL_SNAP_ADDMAX - g_addn ? n : DPL_SNAP_ADDMAX - g_addn;
    }
    for (uint32_t k = 0; k < g_addn; ++k) {                                         /* their pages join W now */
        const uint32_t p = g_add[k] >> 12;
        if (w_has(p) || excluded(p) || !img_ok(p)) continue;
        if (w_room(wcap, 1u)) w_add(p);
        else ++dpl_snap_full;
    }
    dpl_snap_additive = g_addn;
    for (uint32_t i = 0; i < g_wn; ++i) {
        const uint32_t p = g_w[i];
        const uint8_t *live = g_xram + g_xpt[p];
        memcpy(shadow(i), live, 0x1000u); memcpy(pristine(i), live, 0x1000u);
        g_t[p] = g_pool + (2u * i) * 0x1000u;
#if defined(XV_CHECK_GUEST_ADDRESS)
        xv_page_epoch[(g_pool >> 12) + 2u * i] = xv_write_epoch; xv_page_epoch[(g_pool >> 12) + 2u * i + 1u] = xv_write_epoch;
#endif
    }
    memset(g_addbits, 0, g_wn * sizeof g_addbits[0]);
    for (uint32_t k = 0; k < g_addn; ++k) {                                         /* (W's index from T) */
        const uint32_t a = g_add[k], o = g_t[a >> 12] - g_pool;
        if ((a & 3u) || o >= 2u * g_wn * 0x1000u) continue;
        const uint32_t d = (a & 0xFFFu) >> 2;
        g_addbits[o >> 13][d >> 5] |= 1u << (d & 31u);
    }
    g_gs_off = 0;
    if (gsp) {                                                                     /* core 0's stack, copied */
        g_gs_off = g_pool + (g_pool_pages - gsp) * 0x1000u;
        for (uint32_t q = 0; q < gsp; ++q) {
            const uint32_t p = (g_gs_lo >> 12) + q;
            memcpy(g_xram + g_gs_off + (q << 12), g_xram + g_xpt[p], 0x1000u);
            g_t[p] = g_gs_off + (q << 12);
#if defined(XV_CHECK_GUEST_ADDRESS)
            xv_page_epoch[(g_gs_off >> 12) + q] = xv_write_epoch;
#endif
        }
        ++dpl_snap_stack_copies;
    }
    dpl_heap_freed_n = 0; dpl_heap_alloced_n = 0;
    g_active = 1; ++dpl_snap_batches; dpl_snap_pages = g_wn;
    return g_t;
#endif
}

/* A page mapped while a batch runs (2026-10-21, the port's review of the deferred game update): the kernel's map_page
 * (xk_mem.c: NtAllocateVirtualMemory's commit) changes g_xpt only, and T follows g_xpt only at the next dpl_snap_begin -
 * so the batch's own later accesses to a page it just committed (the update growing a heap) would go through T's stale
 * entry. The port's map hook calls this after g_xpt changed: a page outside W gets the new entry in T; a page of W keeps
 * its shadow (counted: the join merges the shadow into the page g_xpt names then). Either thread may call it. */
uint32_t dpl_snap_maps, dpl_snap_maps_w;               /* statistics: pages mapped into T during a batch; W pages left */
void dpl_snap_map_page(uint32_t vpage, uint32_t arena_off)
{
    if (!g_active || !g_t || vpage >= DPL_SNAP_TABLE) return;
    if (w_has(vpage)) { ++dpl_snap_maps_w; return; }
    g_t[vpage] = arena_off;
    ++dpl_snap_maps;
}

static int in_alloced(uint32_t a)
{
    for (uint32_t k = 0; k < dpl_heap_alloced_n; ++k) if (a - dpl_heap_alloced[k][0] < dpl_heap_alloced[k][1] - dpl_heap_alloced[k][0]) return 1;
    return 0;
}
static int in_freed_head(uint32_t a)
{
    for (uint32_t k = 0; k < dpl_heap_freed_n; ++k) if (a - dpl_heap_freed[k] < 16u) return 1;
    return 0;
}

void dpl_snap_join(xctx *c)
{
    (void)c;
    if (!g_active) return;
    uint32_t keep = 0;
    for (uint32_t i = 0; i < g_wn; ++i) {
        const uint32_t p = g_w[i];
        const int pin = pinned(p);
        uint32_t *live = (uint32_t *)(void *)(g_xram + g_xpt[p]);
        const uint32_t *sh = (const uint32_t *)(const void *)shadow(i), *pr = (const uint32_t *)(const void *)pristine(i);
        uint32_t wrote = 0;
        for (uint32_t d = 0; d < 1024u; ++d) {
            if (sh[d] == pr[d]) continue;
            ++wrote;
            if (g_addbits[i][d >> 5] >> (d & 31u) & 1u) {             /* additive: live += batch - pristine */
                float fs, fp, fl;
                memcpy(&fs, &sh[d], 4); memcpy(&fp, &pr[d], 4); memcpy(&fl, &live[d], 4);
                fl += fs - fp;
                memcpy(&live[d], &fl, 4); ++dpl_snap_added; ++dpl_snap_merged;
                continue;
            }
            if (live[d] != pr[d]) {                                   /* the frame (or the allocator) wrote it too */
                if (in_freed_head((p << 12) + 4u * d)) continue;      /* the allocator's link: it stays */
                if (live[d] != sh[d]) {
                    if (pin) ++dpl_snap_conflicts_pinned;
                    else if (in_alloced((p << 12) + 4u * d)) ++dpl_snap_conflicts_fresh;
                    else {
                        ++dpl_snap_conflicts;
                        uint32_t *e = dpl_snap_conflict_ring[dpl_snap_conflict_seq++ & 63u];
                        e[0] = dpl_snap_batches; e[1] = (p << 12) + 4u * d; e[2] = pr[d]; e[3] = sh[d]; e[4] = live[d];
                    }
                    if (dpl_snap_conflict_hook) dpl_snap_conflict_hook((p << 12) + 4u * d, pr[d], sh[d], live[d]);
                }
            }
            live[d] = sh[d]; ++dpl_snap_merged;
        }
#if defined(XV_CHECK_GUEST_ADDRESS)
        if (wrote) xv_page_epoch[g_xpt[p] >> 12] = xv_write_epoch;   /* the live page was written (the merge) */
#endif
        g_wage[i] = wrote ? 0u : g_wage[i] + 1u;
        if (!dpl_snap_age || g_wage[i] < dpl_snap_age || pin) { g_w[keep] = p; g_wage[keep++] = g_wage[i]; }
        else ++dpl_snap_dropped;
        g_t[p] = g_xpt[p];
    }
    /* W shrank in place: the shadows of the kept pages move with them at the next begin (copied fresh anyway) */
    g_wn = keep;
    if (g_gs_off) for (uint32_t q = 0; q < g_gs_pages; ++q) g_t[(g_gs_lo >> 12) + q] = g_xpt[(g_gs_lo >> 12) + q];
    g_gs_off = 0;
    g_active = 0;
}

/* back to empty (W, the pending pages, the statistics); the table is re-copied at the next begin. For a mode change
 * with no batch in flight, and the harness's runs. */
void dpl_snap_reset(void)
{
    g_wn = 0; g_pendn = 0; g_active = 0; g_t_gen = 0xFFFFFFFFu;
    dpl_snap_batches = dpl_snap_refused = dpl_snap_pages = dpl_snap_merged = dpl_snap_conflicts = 0;
    dpl_snap_live_writes = dpl_snap_full = dpl_snap_table_copies = dpl_snap_dropped = dpl_snap_img_refused = 0;
    dpl_snap_excluded = 0; dpl_snap_additive = dpl_snap_added = 0; g_addn = 0;
    dpl_snap_notes = 0; dpl_snap_img_pages_n = 0; dpl_snap_stack_copies = 0; g_gs_off = 0;
    dpl_snap_relearned = dpl_snap_fresh_writes = dpl_snap_miss_writes = dpl_snap_evicted = dpl_snap_conflict_seq = 0;
    dpl_snap_conflicts_pinned = dpl_snap_conflicts_fresh = 0; dpl_snap_maps = dpl_snap_maps_w = 0;
    memset(g_known, 0, sizeof g_known);
}
