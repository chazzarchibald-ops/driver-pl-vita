/* dpl_lod_offload_hle.c - the draw-pass offload, decomp side (the port's interface dpl/dpl_offload.h, packet version 1;
 * measurements and design: results/drawrun_offload_design.txt, _part2.txt; the port's request of 2026-10-19).
 *
 * The renderer's frame 0x248EE0 calls 0x24C1E0 (thiscall ecx = the renderer 0x39FC34; stack: the frame object +
 * (the game's instructions are left out here)
 *     0x252D10(2) on [0x3F0C34] (the pass-state cache) - the quality switch (renderer +0x40430 / +0x40434: 0x262110,
 *     0x2A3368, 0x2A376C) - the 16-slot pre-pass (0x25AFA0 on each active slot with its view) - 0x24A90B - marker -
 *     the sort 0x24A927 - marker - [THE REGION] 0x24A1A0(1.0, [0x3E58FC] * 0.01) on 0x312758 - slots 15..0 active:
 *     0x260951 (viewport) and the pass driver 0x24AFCB(slot, view) - 0x24AA2F(view 0) - 0x252D10(0) - and the frame
 *     counter renderer +0x402EC += 1.
 * Then 0x248EE0 resets the arena and the list (0x24D02F, 0x24C390), runs the 16-slot traversal (records and the game
 * update for the NEXT frame) and, if byte frame +0x4010C && frame +0x40100 == 0 && frame +0x400FC == 1, the present
 * 0x24C330(0). The passes thus draw what the previous traversal built: the original is one frame pipelined already.
 *
 * With dpl_offload_on = 0 (the default) the rows here are the lift: DplFrameDraw (0x24C1E0) and DplPresent (0x24C330)
 * run verbatim copies of their lifts (src/dpl_offload_split_hle.c, tools/timed_copy.py), and DplViewGet (0x24EC40) /
 * DplViewViewport (0x24C1B0) and the hooked reads (dpl_offload_rt.h) read the live state; off the render thread they
 * always do. With it on, DplFrameDraw runs the core-0 part (the pre-pass, 0x24A90B, the markers, the sort), records
 * the hand-off (the renderer, the present predicate as 0x248EE0 will evaluate it) and calls the port's
 * dpl_offload_handoff; the region - 0x252D10(2), the quality switch, everything after the sort and the present when
 * the predicate holds - is dpl_region_run, on the render thread or inline; then the frame counter. DplPresent called
 * from 0x248EE0 in a frame whose region was handed off returns at once (eax 0, as the original's).
 *
 * The region's shared state, made per frame by dpl_offload_prepare (core 0, at the hand-off, after the render thread
 * finished the previous region) - nothing else the region reads is written by the main thread in the measured frames:
 *   - the sorted list [[0x3E387C]+0x138] (0x100000 bytes of 16-byte entries, count at +0x100000) and the record arena
 *     (base [0x3E5080], capacity [0x3E5084]): a second block of each (dpl_offload_galloc, at the first prepare); the
 *     region keeps the one just sorted, the main thread's next traversal builds into the other (0x24C390's resets
 *     run after the hand-off, so they reset the new one);
 *   - views 0-3 ([renderer + 0x44 + 4k]): 0x520-byte snapshots (prepare, below; self-pointers at +0x3A0..
 *     +0x3DC rebased); the region gets them from its own loop, DplViewGet and DplViewViewport; the passes' writes
 *     (0x24A99A: the light at +0x400 / +0x410 and its mirrors) go to the snapshot. The 16 slot words and the views
 *     4-15 are taken at the hand-off too (and snapshotted like 0-3 with dpl_offload_snap_all, a debugging switch: the
 *     fixtures and the measured frames have no view past 3);
 *   - the manager's flag byte +0x9E0 (0x3E4268; written by 0x25AB30 in the records): the packet's mgr_9e0;
 *   - the materials' remap word +0x18 (written by the passes, read by the next records' sort keys): the shadow below,
 *     published by dpl_offload_publish.
 * In the port's sync mode the packet is all zero and every read is live - the region then runs while core 0 waits.
 *
 * The present predicate is taken at the hand-off; the original evaluates it after the traversal. A traversal that
 * changes it (frame +0x40100 is a skip countdown) moves the present by a frame: counted in dpl_offload_present_drift.
 *
 * Harness: the lod area's file (tests/t_lod_render.c XH_OFFLOAD; built with -Extra src/dpl_rendersplit_hle.c,
 * src/dpl_offload_split_hle.c: the copies the region calls). The part every build has (the packet test, the remap
 * shadow, publish, the switch) is src/dpl_offload_hle.c. */
#include <stdint.h>
#include <stddef.h>
#if defined(XH_HARNESS)
#include <stdio.h>
#include <stdlib.h>
#endif
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_offload_rt.h"

/* calls from here: lifted functions and our rows directly, with xv_cur_fn kept as XV_HLE_CALL keeps it (in the port
 * XV_HLE_CALL routes a render-thread call through the port's HLE guard; our rows are game code, not HLEs) */
#define LIFT_CALL(fn) do { uint32_t xvfn_ = xv_cur_fn; fn(c); xv_cur_fn = xvfn_; } while (0)
#define ROW_CALL(addr, fn) do { uint32_t xvfn_ = xv_cur_fn; xv_cur_fn = 0x80000000u | (uint32_t)(addr); fn(c); \
                                xv_cur_fn = xvfn_; } while (0)
void f_00252D10(xctx *c); void f_00262110(xctx *c); void f_0025AFA0(xctx *c); void f_0024A90B(xctx *c);
void f_002A0350(xctx *c); void f_0024A927(xctx *c); void f_0024A1A0(xctx *c); void f_00260951(xctx *c);
void xv_hle_DplT0024AFCBTimed(xctx *restrict c); void xv_hle_DplT0024AA2FTimed(xctx *restrict c);   /* rendersplit */
void xv_hle_DplT0024C1E0Timed(xctx *restrict c); void xv_hle_DplT0024C330Timed(xctx *restrict c);   /* offload_split */

/* src/dpl_offload_hle.c */
xctx *dpl_offload_rt(void);
int dpl_offload_port_handoff(xctx *c);
uint32_t dpl_offload_port_galloc(uint32_t bytes, uint32_t align);
extern uint32_t dpl_offload_on, dpl_offload_snapbuf, dpl_offload_prepared_ok;

/* [fail] counters (the port shows them): */
uint32_t dpl_offload_present_drift; /* frames whose present 0x248EE0 wanted differently from the hand-off's predicate */
/* The draw-list sort on the region (M4, results/render_oneway_1105.txt). Exported switch, menu SORT ON DRAW CORE, default
 * ON on the Vita from the LAYOUT build (PO-5e, coordinator Q5 / Q6 11-30: core 0 -2.12 ms a frame at FULL OFF, EV1 L2;
 * M4's G5 11-30 exact) and 0 in the harness build (the lift-vs-row tests run core 0's sort as before; t_lod_render's
 * XH_RO_SORTR arms set it per run): 1 = core 0 skips the sort 0x24A927 at 0x24C1E0's place and the region sorts the same list first
 * thing, before anything reads it (only the passes 0x24AFCB / 0x24AA2F read what the sort writes; prepare needs nothing
 * from it: it stores no arena word and nothing in the list's tail, and the count stays). The switch is read once a frame,
 * at the skip: the list owed goes in the hand-off record, so a menu change between the skip and the region can neither
 * lose a sort nor sort twice, and every inline path (prepare failed, menus, the hold, no render thread) sorts the list
 * core 0 had, on core 0. sn_buf has one user at a time: the region before is joined at the frame start, before core 0's
 * sort. eax / ecx / edx / xmm0 / xmm1 are left as they were at the skip: nothing reads them after (poison arms, README).
 * Statistics: dpl_offload_us_sort_rg_sum / _c0_sum, us since the port last took them; dpl_offload_sort_rg_n, the sorts. */
#if defined(XH_HARNESS)
uint32_t dpl_offload_sort_region = 0u;   /* the harness: core 0's sort (the gates' order unchanged) */
#else
uint32_t dpl_offload_sort_region = 1u;   /* the Vita: = the menu row's default 1 (initializer = default); bootdflt prints the 0u line BAD, by hand */
#endif
uint32_t dpl_offload_us_sort_rg_sum, dpl_offload_us_sort_c0_sum, dpl_offload_sort_rg_n;
void xv_hle_DplDrawSortN(xctx *c);
#if defined(XH_HARNESS)
void (*xh_offload_sort_hook)(xctx *c, int where);   /* (tests) 0 before the sort's place, 1 after it, 2 after the region's */
#endif
uint32_t dpl_offload_prepare_fail;  /* prepares that could not fill the packet (dpl_offload_prepared_ok = 0) */

static uint32_t g_present_handed;     /* main thread: this frame's region was handed off with the present decision */
static uint32_t g_list[2], g_arena[2], g_arena_cap;   /* the game's block and ours */

/* ---- prepare ------------------------------------------------------------------------------------------------------
 * On core 0 at the hand-off (after publish): fills packet p for the region of this frame, snapshots the views, then
 * points the list and the arena at the other block, so the next traversal builds there.
 * The snapshots (0x520 bytes: views 2 and 3 are that far apart) are one buffer per view: prepare writes them only
 * while no region runs, and their addresses stay the same frame to frame - the render side's caches keyed by pointer
 * (the light set [0x31B868], the draw constants [0x31B864], ...) then hit as they do in the original on the live
 * views. Each sits at an address with the live view's low 16 bits (its own 64 KB-aligned window of a block from
 * dpl_offload_galloc, 0x90000 bytes; dpl_offload_snapbuf is not used): a rebased dword (below) changes only in its
 * upper two bytes. That matters: the scan cannot tell a pointer from a field whose low byte was written over a stale
 * pointer - component +0xC of the 0x2695A6 draws is a flag byte over the bytes of an old view-3 pointer (0x83E8C500
 * in xemu_44930_1's arena, three components), and a rewritten low byte turned 29 draws a frame onto another path.
 * The list object (0x24A937: new(0x100018), 0x255E65) is 0x10000 entries of 16 bytes, the count at +0x100000, and
 * two sort-key bounds set once at its creation by 0x255BDB (+0x100008/+0x10000C, +0x100010/+0x100014; read by the
 * passes' range lookups 0x2579F5 / 0x257A63): they are copied into the other block at each swap.
 * The records in the arena point into the views' sub-blocks (the light sets and matrices at +0, +0x80, +0x1A0, +0x220,
 * +0x380, ...: 4.9K pointers in vita_1's arena, 6.6K in xemu_44930_1's, nearly all view 3): in the arena handed to the
 * region they are rebased onto the snapshots, so the region reads the views as they were at the hand-off - and the
 * pass driver's per-pass writes of the light (0x24A99A, into the snapshot it is given) reach the draws that read
 * them through the records, as in the original.
 * The record builders read fields of records they have just allocated before writing them (the light-set corruption
 * of r135: components left partly unwritten): in the original they get what the previous frame's records left at
 * that offset of the single arena. So the other block starts each frame as a copy of the one handed off, up to the
 * most the arena has held (taken before the rebase, with the live view pointers; the whole block once, when the pair
 * is made): the next traversal, and the next region where a record field was never written, read exactly what
 * they read in the original (dpl_offload_arena_copy = 0 skips the copy: they then read the records of two frames
 * before; with a copy of only the used part, a palette slot past it differed in every second frame).
 */
enum { VIEW_SNAP = 0x520u, SELF_LO = 0x3A0u, SELF_HI = 0x3E0u, LIST_BYTES = 0x100018u, LIST_TAIL = 0x100004u };
extern uint32_t dpl_offload_pk_key[2];   /* the list object each prepare slot's packet carries (src/dpl_offload_hle.c dpl_offload_ho_of) */
uint32_t dpl_offload_rebased;       /* statistics: record pointers rebased onto the snapshots by the last prepare */
uint32_t dpl_offload_arena_copy = 1u;   /* the port's switch: copy the arena's used part into the next block */
uint32_t dpl_offload_rebase = 1u;       /* (debugging) 0: the records keep their live view pointers */
/* the port's switch (menu REBASE ON CORE 2, 2026-10-23: the user's rule - work off core 0 counts): 1 = the records' rebase
 * runs at the start of the region's own run (dpl_region_run, on its thread) instead of in prepare. Exact: it writes only
 * the handed-off block, which the main thread no longer touches once prepare has switched [0x3E5080] to the other one,
 * and the arena copy has already taken the block's un-rebased content; its inputs (the range, the live views and their
 * snapshots) are prepare's, kept per packet slot. It lengthens the region by what it takes off core 0. */
uint32_t dpl_offload_rebase_rt = 1u;   /* = the menu row's default (r312 ON; r372 rule: initializer = menu default) */
uint32_t dpl_offload_us_rebase_rt;     /* statistics: us of the last region-start rebase (0 off the Vita) */
uint32_t dpl_offload_us_rebase_rt_sum; /* M4 B1 (11-11): the running total of those, us (written by the region thread only,
                                        * never reset; the port's 5 s line takes its delta), either REBASE FAST form */
enum { SNAP_WIN = 0x20000u, SNAP_BYTES = 4u * SNAP_WIN + 0x10000u, SNAP12_BYTES = 12u * SNAP_WIN + 0x10000u };
static uint32_t g_snap_area;            /* galloc'd once; its first 64 KB boundary starts the four windows */
/* views 4-15 (the port's request of 2026-10-19, the car-distance bug): with the switch on, prepare snapshots them in
 * windows of a second area (galloc'd at the first prepare that wants it; views 0-3 keep their windows), the records'
 * pointers into them are rebased and the region gets them from its loop, DplViewGet and DplViewViewport (the area,
 * 1.6 MB, is allocated at the first hand-off that has a view past 3; until then nothing changes). A view 4-15
 * that is an earlier view shares its snapshot; one that overlaps another view's 0x520 bytes without being it, or all
 * of them if the area cannot be had, stay live and are counted. */
uint32_t dpl_offload_snap_all = 0u;     /* the port's switch (debugging): 1 = views 4-15 snapshotted as 0-3 */
uint32_t dpl_offload_snap_fail;         /* [fail] views 4-15 left live with the switch on (overlap / no area) */
static uint32_t g_snap_area12;
/* each block of the pair once it has had its full copy (both, then only the used part: everything written into a
 * block lies below the high-water mark, so past it the blocks stay as their full copy left them - as the single
 * arena stays past it in the original). Until 2026-10-19 one variable held the cloned block; the blocks alternate,
 * so the full 1.9 MB was copied, a dword at a time, at every prepare. */
static uint32_t g_arena_full[2], g_arena_full_base, g_arena_hw;
/* recchain (2026-10-30, the kubridge plan's K2 step 1) SKIP UNCHANGED PAGES: the copy above moves the block's whole
 * high-water part every frame, but a frame that used less leaves most of it as it was. With the blocks X (handed off
 * last time, now the other one) and Y (handed off now), the last prepare made Y equal to un-rebased X over [0, hw);
 * since then only these wrote either block: the traversal into Y below Y's used count (and PLACE AHEAD's span),
 * and the last region's rebase into X below X's used count (and X's span). So past the larger used count and
 * outside both spans the two blocks are still equal, and the copy is [0, max(used X, used Y)) + the spans' parts
 * below hw - byte for byte what the whole copy leaves (the harness checks it: XH_OFFLOAD_SKIPCHK=1). It applies
 * only when the block handed off now is the one the last prepare copied into (else the whole hw part, as before). */
uint32_t dpl_offload_arena_skip = 1u;      /* the port's switch (menu ARENA COPY SKIP, default ON): 0 = the whole hw part */
uint32_t dpl_offload_arena_skipped;        /* statistics: bytes of [0, hw) the last prepare did not copy */
uint32_t dpl_offload_arena_skipdiff;       /* (harness, XH_OFFLOAD_SKIPCHK) dwords where the copy differs from the whole one */
static uint32_t g_ask_ok, g_ask_into, g_ask_used, g_ask_slo, g_ask_shi;   /* the last prepare's copy: valid, its target,
                                            * the handed-off block's used count and span (offsets in the block) */
/* (P2 2026-11-10) FRAMES WITHOUT A PREPARE: the high-water mark and the skip's last used count only learn the used counts of
 * frames that prepare. A frame built into the live block without one - the port's inline frames (DRAW PASSES IN MENUS, the
 * hold after ERA / MISSION JUMP, a prepare that failed) and its mode 0 / 1 frames after an A/B toggle - may use more of it
 * than either, and those bytes would never reach the other block: the next traversal's never-written fields would read
 * stale ones (the r135 class; XH_OFFLOAD_SKIPCHK's [0, hw) cannot see them). So such a frame calls dpl_offload_noprep, which
 * keeps the most they used:
 *   - the port: dpl_offload.c's run_inline (the inline frames, and mode 0's switch frame) and its mode-1 path (at dispatch:
 *     the previous traversal's count; the last one before a prepare is that prepare's own used count);
 *   - mode 0's later frames run the lift (dpl_offload_on = 0): xv_hle_DplFrameDraw's offload-off branch below calls it once
 *     a pair exists (P2 11-11; before, those frames were not covered);
 *   - the harness: t_lod_render.c's off_handoff (its prepare-fail fallback, OFF_SYNC) and XH_RO_OFFMASK's frames (the lift).
 * The next prepare raises the mark to it and copies [0, hw) whole (not the skip: its last used count is not theirs). A
 * prepare that copies a new pair's block whole clears it without raising or counting: after that copy nothing is stale
 * (P2 11-11; dpl_offload_noprep_raised then counts real raises only - the front-end's inline frames counted at every boot).
 * Above the mark nothing changes - those bytes (PLACE AHEAD's spans: each block keeps its own) are never copied, as
 * before; a whole-block copy instead put vita_1's frame 7 (the vehicle job, place ahead) off the serial run. */
static uint32_t g_noprep, g_noprep_used;   /* a frame without a prepare since the last copy; the most such a frame used */
uint32_t dpl_offload_noprep_frames, dpl_offload_noprep_raised;   /* statistics: such frames; the bytes they raised the mark by */
extern uint32_t dpl_arena_nhole, dpl_arena_hole_base, dpl_arena_hole_over, dpl_offload_hole_dropped;   /* (HOLE SKIP, below) */
void dpl_offload_copy_stop(void);
void dpl_offload_noprep(xctx *c)          /* (above) a frame without a prepare: [0x3E5088], the last traversal's used count
                                            * (the passes do not move it) */
{
    DPL_LOCAL_BASES(c);
    const uint32_t u = X_IMG32(0x3E5088u);
    if (dpl_arena_hole_base) ++dpl_offload_hole_dropped;   /* (P2 11-17 HOLE SKIP: a join's list without its prepare) */
    dpl_offload_copy_stop();                  /* (M4-14 EARLY COPY, below) */
    dpl_arena_nhole = 0u; dpl_arena_hole_base = 0u; dpl_arena_hole_over = 0u;
    g_noprep = 1u;
    ++dpl_offload_noprep_frames;
    if (u > g_noprep_used) g_noprep_used = u;
}
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
static inline uint64_t off_now_us(void) { return sceKernelGetProcessTimeWide(); }
#else
static inline uint64_t off_now_us(void) { return 0; }
#endif
/* statistics, us of the last prepare (0 off the Vita): the whole, the views' snapshots, the arena copy, the staging
 * copies, the record rebase, the list's swap (dpl_offload_us_publish: src/dpl_offload_hle.c) */
uint32_t dpl_offload_us_prepare, dpl_offload_us_views, dpl_offload_us_arena, dpl_offload_us_staging,
    dpl_offload_us_rebase, dpl_offload_us_list;
uint32_t dpl_offload_arena_bytes;   /* statistics: what the last prepare's arena copy moved */
/* (P2 11-11) a pair is adopted only with our block there: after a failed galloc ({live, 0}: at the first prepare, or after
 * a bigger arena reset the pair) the galloc is tried again at the next prepare - a failed xk_mem_alloc_high has no side
 * effect but its [fail] line - and until then prepare refuses (the region inline). Before, the next prepare with the same
 * live block returned 1 here and ran with the other block 0: its copy went to guest 0, the game's arena base / list
 * pointer were set to 0. */
static int adopt(uint32_t *pair, uint32_t live, uint32_t bytes)
{
    if ((live == pair[0] || live == pair[1]) && pair[1]) return 1;
    pair[0] = live;                           /* the game's block (first use, or the game made a new one) */
    if (!pair[1]) pair[1] = dpl_offload_port_galloc(bytes, 16u);
    return pair[1] != 0u;
}
/* The dynamic-geometry staging buffers (results/offload_race_moving.txt 3b): the vertex buffer table [0x3F0CE8]
 * (0x3F0C6C: keys used +0, capacity +4, table +8 of 8-byte entries; slot S = [table + 8 * key], its buffer record
 * B = [S] - on the heap or static in the image - data [B], size [B + 4]; the slot's stride +0x14, mode byte +0x45) -
 * DplDrawPrimitive's user-memory draws read a slot's data, which the next traversal and the
 * simulation tick rewrite in place (0x26A910 -> 0x26C86C -> 0x255170) while the region runs. prepare copies every
 * live slot's data into one block (galloc'd at the first prepare: the slots' total + a quarter + 256 KB; written only
 * while no region runs, as the view snapshots) and lists them in the hand-off record; dpl_offload_up maps the
 * region's pointers onto the copies. 30 slots, 2.85 MB in the fixtures (the largest 1.38 MB). */
extern uint32_t dpl_offload_staging;
uint32_t dpl_offload_up_full;       /* [fail] live slots that did not fit (their draws read the live buffer) */
uint32_t dpl_offload_up_bytes;      /* statistics: what the last prepare copied */
static uint32_t g_up_area, g_up_cap;
uint32_t dpl_offload_up_incr = 1u;  /* the port's switch: 1 = copy only the pages written since the last prepare */
extern uint8_t dpl_up_dirty[];      /* src/dpl_lod_upw_hle.c: pages written (0x80000000..0x8FFFFFFF), its row */
/* recchain (2026-10-30, K2: S BYTE RANGES) the row's byte ranges written since the last prepare (src/dpl_lod_upw_hle.c):
 * with dpl_offload_up_ranges, an unchanged slot gets only those bytes instead of its dirty pages (a written page holds
 * ~22 % written dwords in the fixtures: K2's screen); the page bits stay the fallback (too many ranges) */
extern uint32_t dpl_up_rng[][2], dpl_up_nrng, dpl_up_rng_over;
uint32_t dpl_offload_up_ranges = 1u;   /* the port's switch (menu STAGING BYTE RANGES, default ON): 0 = the dirty pages */
uint32_t dpl_offload_up_nrng;          /* statistics: the row's ranges the last prepare used (0: pages) */
#if defined(XH_HARNESS)
uint32_t dpl_offload_upw_calls;        /* (harness) the row's calls since the last prepare, if a test counts them (the K2
                                        * gate's area copy does); XH_OFFLOAD_UPCHK prints it */
#endif
extern uint32_t dpl_up_row_seen;
enum { UP_DIRTY_BYTES = 0x10000u / 8u };   /* one bit per 4 KB page of 256 MB */
static struct { uint32_t lo, size, copy; } g_up_prev[DPL_UP_MAX];   /* the last prepare's slots and copies */
static uint32_t g_up_prev_n;
static inline int up_one_page(DPL_BASES_PARAMS, uint32_t a)
{
    DPL_BASES_USED();
#if defined(XV_CHECK_GUEST_ADDRESS)
    if (XV_ADDRESS_NEEDS_POLICY(a, xpt_[a >> 12]) || xv_watch_len) return 0;
#endif
#if defined(XH_HARNESS)
    if (xh_rd_on) return 0;                 /* the harness's read observers see every dword on the other path */
#endif
    (void)a;
    return 1;
}
static void up_copy(DPL_BASES_PARAMS, uint32_t dst, uint32_t src, uint32_t n)
{
    while (n) {
        uint32_t k = n;
        const uint32_t sk = 0x1000u - (src & 0xFFFu), dk = 0x1000u - (dst & 0xFFFu);
        if (k > sk) k = sk;
        if (k > dk) k = dk;
        if (up_one_page(DPL_BASES, src) && up_one_page(DPL_BASES, dst)) {
            __builtin_memcpy((void *)X_GWN(dst, k), (const void *)X_G(src), k);
        } else {
            uint32_t o = 0;
            for (; o + 4u <= k; o += 4u) X_W32(dst + o) = X_M32(src + o);
            for (; o < k; ++o) X_W8(dst + o) = X_M8(src + o);
        }
        dst += k; src += k; n -= k;
    }
}
/* the records' pointers into the snapshotted views (live[k] != 0, k < nv) rebased onto their snapshots, over
 * [from, end) (dword-aligned): a page at a time through its host pointer where up_one_page allows, else a dword at a
 * time */
static uint32_t rebase_scan_ref(DPL_BASES_PARAMS, uint32_t from, uint32_t end, uint32_t lo, uint32_t hi,
                                const uint32_t *live, const uint32_t *snaps, uint32_t nv)
{
    uint32_t hits = 0u;
    for (uint32_t a = from; a + 4u <= end;) {
        uint32_t n = 0x1000u - (a & 0xFFFu);
        if (n > end - a) n = (end - a) & ~3u;
        if (up_one_page(DPL_BASES, a)) {
            const uint32_t *p = (const uint32_t *)X_G(a);
            for (uint32_t i = 0; i < n / 4u; ++i) {
                const uint32_t w = p[i];
                if (w - lo >= hi - lo) continue;
                for (uint32_t k = 0; k < nv; ++k)
                    if (live[k] && w - live[k] < VIEW_SNAP) { X_W32(a + 4u * i) = w - live[k] + snaps[k]; ++hits; break; }
            }
        } else {
            for (uint32_t i = 0; i < n / 4u; ++i) {
                const uint32_t w = X_M32(a + 4u * i);
                if (w - lo >= hi - lo) continue;
                for (uint32_t k = 0; k < nv; ++k)
                    if (live[k] && w - live[k] < VIEW_SNAP) { X_W32(a + 4u * i) = w - live[k] + snaps[k]; ++hits; break; }
            }
        }
        a += n;
        if (!n) break;
    }
    return hits;
}

/* M4 2026-11-11 (B1) REBASE FAST: the same rebase with the dwords tested 8 at a time against lo..hi before any per-dword
 * work. NEON: vsub / vcgt / vorr on two quads, and a pld 256 bytes ahead; elsewhere a branchless mask. A block of 8
 * with no candidate costs one branch. A candidate takes the reference's per-dword path, in the reference's order (the
 * dword's read, then its write), so the stores are the reference's stores. The device's cost is mostly memory (~7 % of
 * the arena's dwords are view pointers, so the filter skips about half the blocks): the gain is the prefetch's.
 * int dpl_rebase_fast = 1 - the port's menu row rbfast REBASE FAST (K_CHOICE 0..1, default 1 since 11-12, device R436
 * A/B: region -2.4..-2.7 ms a frame, -2.2 us a draw): 0 the reference scan,
 * 1 this one. Read at each scan (prepare, or the region's start with dpl_offload_rebase_rt). Exact both ways (M4 B1:
 * byte-identical on every checked scan, results/staged_b1_rebase/README.txt). */
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
int dpl_rebase_fast = 1;
static inline uint32_t rb_fix(DPL_BASES_PARAMS, uint32_t a, uint32_t w, const uint32_t *live, const uint32_t *snaps, uint32_t nv)
{
    DPL_BASES_USED();
    for (uint32_t k = 0; k < nv; ++k)
        if (live[k] && w - live[k] < VIEW_SNAP) { X_W32(a) = w - live[k] + snaps[k]; return 1u; }
    return 0u;
}
#if defined(XH_HARNESS)
uint64_t xh_rb_cand;                       /* (statistics: dwords past the pre-filter) */
#define RB_CAND() (++xh_rb_cand)
#else
#define RB_CAND() ((void)0)
#endif
static uint32_t rebase_scan_fast(DPL_BASES_PARAMS, uint32_t from, uint32_t end, uint32_t lo, uint32_t hi,
                                 const uint32_t *live, const uint32_t *snaps, uint32_t nv)
{
    uint32_t hits = 0u;
    const uint32_t span = hi - lo;
    for (uint32_t a = from; a + 4u <= end;) {
        uint32_t n = 0x1000u - (a & 0xFFFu);
        if (n > end - a) n = (end - a) & ~3u;
        const uint32_t nd = n / 4u;
        uint32_t i = 0;
        if (up_one_page(DPL_BASES, a)) {
            const uint32_t *p = (const uint32_t *)X_G(a);
#if defined(__ARM_NEON)
            const uint32x4_t vlo = vdupq_n_u32(lo), vsp = vdupq_n_u32(span);
#endif
            for (; i + 8u <= nd; i += 8u) {
#if defined(__ARM_NEON)
                __builtin_prefetch(p + i + 64u);
                const uint32x4_t w0 = vld1q_u32(p + i), w1 = vld1q_u32(p + i + 4u);
                const uint32x4_t o = vorrq_u32(vcltq_u32(vsubq_u32(w0, vlo), vsp), vcltq_u32(vsubq_u32(w1, vlo), vsp));
                const uint32x2_t o2 = vorr_u32(vget_low_u32(o), vget_high_u32(o));
                if (!(vget_lane_u32(o2, 0) | vget_lane_u32(o2, 1))) continue;
#else
                uint32_t m = 0u;
                for (uint32_t j = 0; j < 8u; ++j) m |= (uint32_t)(p[i + j] - lo < span) << j;
                if (!m) continue;
#endif
                for (uint32_t j = 0; j < 8u; ++j) {
                    const uint32_t w = p[i + j];
                    if (w - lo >= span) continue;
                    RB_CAND();
                    hits += rb_fix(DPL_BASES, a + 4u * (i + j), w, live, snaps, nv);
                }
            }
            for (; i < nd; ++i) {
                const uint32_t w = p[i];
                if (w - lo >= span) continue;
                RB_CAND();
                hits += rb_fix(DPL_BASES, a + 4u * i, w, live, snaps, nv);
            }
        } else {
            for (; i < nd; ++i) {
                const uint32_t w = X_M32(a + 4u * i);
                if (w - lo >= span) continue;
                RB_CAND();
                hits += rb_fix(DPL_BASES, a + 4u * i, w, live, snaps, nv);
            }
        }
        a += n;
        if (!n) break;
    }
    return hits;
}
#if defined(XH_HARNESS)
/* the harness's arms (tests/t_lod_render.c sets dpl_rebase_fast per run with XH_RB_FAST):
 *   XH_RB_ALL=1   every scan in the fast form (the suite at switch value 1)
 *   XH_RB_CHK=1   every scan both ways on the same input (saved, restored): the reference's result kept, the fast one's
 *                 compared dword for dword over [from, end) and by hit count ([fail] on a difference)
 *   XH_RB_LOG=1   a line a scan: bytes, candidates, hits, host ns of each form
 * xh_rb_stat: scans, bytes, candidates, hits, ns reference, ns fast, dwords differing, checked scans */
#include <stdio.h>
#include <stdlib.h>
__declspec(dllimport) int __stdcall QueryPerformanceCounter(long long *c);
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(long long *f);
static uint64_t rb_ns(void) { long long c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (uint64_t)((double)c * 1e9 / (double)f); }
uint64_t xh_rb_stat[8];
#endif
static uint32_t rebase_scan(DPL_BASES_PARAMS, uint32_t from, uint32_t end, uint32_t lo, uint32_t hi,
                            const uint32_t *live, const uint32_t *snaps, uint32_t nv)
{
#if defined(XH_HARNESS)
    static int chk = -1, lg = -1, all = -1;
    if (chk < 0) { chk = getenv("XH_RB_CHK") != NULL; lg = getenv("XH_RB_LOG") != NULL; all = getenv("XH_RB_ALL") != NULL; }
    const int fast = dpl_rebase_fast || all;
    const uint32_t bytes = end > from ? (end - from) & ~3u : 0u;
    uint64_t t0, tr = 0, tf = 0; const uint64_t c0 = xh_rb_cand;
    uint32_t h, hf = 0, diff = 0;
    if (chk && bytes && !xh_rd_on) {
        uint32_t *in = malloc(bytes), *ref = malloc(bytes);
        if (!in || !ref) { printf("  [fail] rebase check: no memory for %u bytes\n", bytes); free(in); free(ref); return rebase_scan_ref(DPL_BASES, from, end, lo, hi, live, snaps, nv); }
        for (uint32_t o = 0; o < bytes; o += 4u) in[o / 4u] = X_M32(from + o);
        t0 = rb_ns(); h = rebase_scan_ref(DPL_BASES, from, end, lo, hi, live, snaps, nv); tr = rb_ns() - t0;
        for (uint32_t o = 0; o < bytes; o += 4u) { ref[o / 4u] = X_M32(from + o); X_W32(from + o) = in[o / 4u]; }
        t0 = rb_ns(); hf = rebase_scan_fast(DPL_BASES, from, end, lo, hi, live, snaps, nv); tf = rb_ns() - t0;
        for (uint32_t o = 0; o < bytes; o += 4u) { diff += X_M32(from + o) != ref[o / 4u]; X_W32(from + o) = ref[o / 4u]; }
        if (diff || hf != h) printf("  [fail] rebase fast: %u dwords differ, hits %u vs %u (%08X..%08X)\n", diff, hf, h, from, end);
        free(in); free(ref); ++xh_rb_stat[7];
    } else if (fast) { t0 = rb_ns(); h = rebase_scan_fast(DPL_BASES, from, end, lo, hi, live, snaps, nv); tf = rb_ns() - t0; }
    else { t0 = rb_ns(); h = rebase_scan_ref(DPL_BASES, from, end, lo, hi, live, snaps, nv); tr = rb_ns() - t0; }
    ++xh_rb_stat[0]; xh_rb_stat[1] += bytes; xh_rb_stat[2] += xh_rb_cand - c0; xh_rb_stat[3] += h; xh_rb_stat[4] += tr; xh_rb_stat[5] += tf; xh_rb_stat[6] += diff;
    if (lg) printf("  rebase scan %08X..%08X: %u bytes, lo..hi %08X..%08X (%u views), candidates %llu, hits %u, ref %llu ns, fast %llu ns%s\n",
                   from, end, bytes, lo, hi, nv, (unsigned long long)(xh_rb_cand - c0), h, (unsigned long long)tr, (unsigned long long)tf,
                   xh_rd_on ? " (hooked: dword path)" : "");
    return h;
#else
    return dpl_rebase_fast ? rebase_scan_fast(DPL_BASES, from, end, lo, hi, live, snaps, nv)
                           : rebase_scan_ref(DPL_BASES, from, end, lo, hi, live, snaps, nv);
#endif
}
/* (P2 11-17) REBASE HOLE SKIP: the vehicle job's join leaves HOLES in the live block - each job placed ahead moves the arena's
 * count over its blocks and pads while its records stay in the span (src/dpl_vehloop_par_hle.c, dpl_arena_hole) - and the
 * rebase scanned them, stale bytes nothing reads, then the span (R444 TEST C: +0.44 ms a frame of the region's rebase).
 * With the switch the scan steps over every whole dword inside a hole of the join just before this prepare. Exact:
 *  - nothing reads a hole: the join writes nothing there and no record points there (the job's records are the span's);
 *  - the game never sees the handed-off block's hole: prepare copies the block before the rebase, and the next prepare's
 *    copy into it ([0, cap) for a new pair, [0, hw), or SKIP UNCHANGED PAGES' [0, max(used X, used Y)) - its used count was
 *    past every hole) covers it again before the game uses that block;
 *  - the list belongs to one join and is used by one prepare: taken (and cleared) at the start of every prepare, a failed one
 *    too; dropped by a frame without one (dpl_offload_noprep); used only if its block is the block handed off now and every
 *    hole lies under its used count (else none skipped: dpl_offload_hole_dropped).
 * `uint32_t dpl_offload_hole_skip = 0u;` (menu REBASE HOLE SKIP, DEBUG, default OFF): 0 the whole [base, used) as before, 1 the
 * holes skipped. Read at each prepare (the region's rebase uses that prepare's list). Statistics: dpl_offload_hole_bytes /
 * _n the last prepare's skipped bytes / holes; dpl_offload_hole_preps prepares that skipped; dpl_offload_hole_dropped lists
 * not used. The harness's gate arms (XH_HOLE_*) are below rebase_scan_holes. */
uint32_t dpl_offload_hole_skip = 0u;
uint32_t dpl_offload_hole_bytes, dpl_offload_hole_n, dpl_offload_hole_preps, dpl_offload_hole_dropped;
extern uint32_t dpl_arena_hole[][2], dpl_arena_nhole, dpl_arena_hole_base, dpl_arena_hole_over;   /* (src/dpl_vehloop_par_hle.c) */
extern uint32_t dpl_arena_span[3];
enum { OFF_HOLES = 64u };                  /* (= DPL_ARENA_HOLES; a longer list is not used) */
typedef struct { uint32_t base, n, h[OFF_HOLES][2]; } off_holes_t;
/* every dword-aligned dword of [from, end) but those wholly inside a hole (hl sorted, disjoint): the same stores as
 * rebase_scan over [from, end) minus those dwords */
static uint32_t rebase_scan_holes(DPL_BASES_PARAMS, uint32_t from, uint32_t end, const off_holes_t *hs, uint32_t lo, uint32_t hi,
                                  const uint32_t *live, const uint32_t *snaps, uint32_t nv)
{
    uint32_t hits = 0u, a = from;
    for (uint32_t i = 0; hs && i < hs->n; ++i) {
        uint32_t h0 = (hs->h[i][0] + 3u) & ~3u, h1 = hs->h[i][1] & ~3u;
        if (h0 < a) h0 = a;
        if (h1 > end) h1 = end & ~3u;
        if (h1 <= h0) continue;
        if (h0 > a) hits += rebase_scan(DPL_BASES, a, h0, lo, hi, live, snaps, nv);
        a = h1;
    }
    if (end > a) hits += rebase_scan(DPL_BASES, a, end, lo, hi, live, snaps, nv);
    return hits;
}
/* (M4-14, 2026-12-14) REBASE BY LIST: the scan above looks at every word of the block (~390 KB at FULL) for pointers into the
 * views. The region follows only the 17 component pointers (+0x4C..+0x8C, src/dpl_alloc_hle.c) of the records in the draw
 * list, and the list holds every record's address: so these words are rebased and nothing else is looked at. Everything else the
 * scan rewrites is a record that is not in the list, or leftover bytes that look like a view address (M4-12's poison arms:
 * experiments/m4_pipeline/sortreb/README.txt).
 * The one known difference to the scan: a leftover in a word nothing uses (a light vector's fourth) keeps the original
 * game's value where the scan changed it, and reaches the constant staging 0x38AC2C..0x38ACB8 (ruling ADD73 AD2).
 *  - a record outside [from, end) and the vehicle job's span is left alone, as the scan leaves it;
 *  - a record twice in the list: the second time its pointers are the snapshots', which lie in no live view;
 *  - a record whose address is not a multiple of 4: its words too (the scan, which steps by aligned words, skips them; on the
 *    fixtures they hold no view pointer: dpl_offload_rl_odd counts).
 * `uint32_t dpl_offload_rebase_list = 0u;` (menu REBASE BY LIST, DEBUG, default OFF), read at each prepare; only with REBASE ON
 * CORE 2 (the region's thread). HOLE SKIP has nothing to skip then. */
#if defined(XH_HARNESS)
uint32_t dpl_offload_rebase_list = 0u;
#else
uint32_t dpl_offload_rebase_list = 1u;   /* the Vita: = the menu row's default 1 (12-15); the PC tests keep theirs and set it themselves */
#endif
uint32_t dpl_offload_rl_runs, dpl_offload_rl_recs, dpl_offload_rl_odd;   /* statistics: regions that used it; the last one's
                                            * records; pointers rebased in records at addresses that are no multiple of 4 */
enum { RL_FIRST = 0x4Cu, RL_N = 17u, RL_REC = 0x90u, RL_MAX = 0x10000u };   /* (the list object has room for 0x10000 entries) */
#if defined(XH_HARNESS)
int xh_rl_rescan;   /* (tests) 1: the scan after the region, so that a compare sees only what the region did with the leftovers */
int xh_rl_mut;   /* (tests, mutants) 1 the first record with a view pointer left out, 2 the component +0x6C left out, 3 the span's records left out */
#endif
static uint32_t rebase_list(DPL_BASES_PARAMS, uint32_t list, uint32_t n, uint32_t from, uint32_t end, uint32_t sfrom, uint32_t send,
                            uint32_t lo, uint32_t hi, const uint32_t *live, const uint32_t *snaps, uint32_t nv)
{
    DPL_BASES_USED();
    uint32_t hits = 0u, recs = 0u, odd = 0u;
#if defined(XH_HARNESS)
    uint32_t mut1 = xh_rl_mut == 1;
    if (xh_rl_mut == 3) send = sfrom;
#endif
    for (uint32_t i = 0; i < n; ++i) {
        if (i + 6u < n) {                              /* a header is three lines, the records lie all over the block */
            const uint32_t q = X_M32(list + 16u * (i + 6u) + 4u);
            if (q - from < end - from || q - sfrom < send - sfrom) {
                const uint8_t *const g = (const uint8_t *)X_G(q + RL_FIRST);
                __builtin_prefetch(g, 1); __builtin_prefetch(g + 32, 1); __builtin_prefetch(g + 64, 1);
            }
        }
        const uint32_t m = X_M32(list + 16u * i + 4u);
        if (!((m - from < end - from && end - m >= RL_REC) || (m - sfrom < send - sfrom && send - m >= RL_REC))) continue;
        ++recs;
        const uint32_t a = m + RL_FIRST;
#if defined(XH_HARNESS)
        if (mut1) { uint32_t any = 0u; for (uint32_t j = 0; j < RL_N; ++j) for (uint32_t k = 0; k < nv; ++k) any |= live[k] && X_M32(a + 4u * j) - live[k] < VIEW_SNAP; if (any) { mut1 = 0u; continue; } }
#endif
        if ((a & 0xFFFu) <= 0x1000u - 4u * RL_N && up_one_page(DPL_BASES, a)) {
            xu32_u *const p = (xu32_u *)X_GWN(a, 4u * RL_N);
            for (uint32_t j = 0; j < RL_N; ++j) {
                const uint32_t w = p[j];
                if (w - lo >= hi - lo) continue;
#if defined(XH_HARNESS)
                if (xh_rl_mut == 2 && j == 8u) continue;
#endif
                for (uint32_t k = 0; k < nv; ++k)
                    if (live[k] && w - live[k] < VIEW_SNAP) { p[j] = w - live[k] + snaps[k]; ++hits; odd += (m & 3u) != 0u; break; }
            }
        } else for (uint32_t j = 0; j < RL_N; ++j) {
            const uint32_t w = X_M32(a + 4u * j);
            if (w - lo >= hi - lo) continue;
#if defined(XH_HARNESS)
            if (xh_rl_mut == 2 && j == 8u) continue;
#endif
            for (uint32_t k = 0; k < nv; ++k)
                if (live[k] && w - live[k] < VIEW_SNAP) { X_W32(a + 4u * j) = w - live[k] + snaps[k]; ++hits; odd += (m & 3u) != 0u; break; }
        }
    }
    ++dpl_offload_rl_runs; dpl_offload_rl_recs = recs; dpl_offload_rl_odd += odd;
    return hits;
}
#if defined(XH_HARNESS)
uint32_t xh_rebase_list(xctx *c, uint32_t list, uint32_t n, uint32_t from, uint32_t end, uint32_t sfrom, uint32_t send,
                        uint32_t lo, uint32_t hi, const uint32_t *live, const uint32_t *snaps, uint32_t nv)   /* (tests) */
{
    DPL_LOCAL_BASES(c);
    return rebase_list(DPL_BASES, list, n, from, end, sfrom, send, lo, hi, live, snaps, nv);
}
#endif
/* the join's list for this prepare (taken: the global cleared whatever happens) */
#if defined(XH_HARNESS)
extern int xh_hole_mut;
static off_holes_t g_hole_prev;            /* (mutant 1: the last prepare's list) */
#endif
static void hole_take(off_holes_t *hs)
{
    hs->base = 0u; hs->n = 0u;
    const uint32_t n = dpl_arena_nhole, b = dpl_arena_hole_base, over = dpl_arena_hole_over;
    if (b && !over && n <= OFF_HOLES) {
        hs->base = b; hs->n = n;
        for (uint32_t i = 0; i < n; ++i) { hs->h[i][0] = dpl_arena_hole[i][0]; hs->h[i][1] = dpl_arena_hole[i][1]; }
    } else if (b) ++dpl_offload_hole_dropped;
    dpl_arena_nhole = 0u; dpl_arena_hole_base = 0u; dpl_arena_hole_over = 0u;
#if defined(XH_HARNESS)
    if (xh_hole_mut == 1) { const off_holes_t cur = *hs; *hs = g_hole_prev; g_hole_prev = cur; }   /* (mutant 1: a list not
                                                * tied to its join - the last one, moved onto this block in hole_check) */
#endif
}
/* the list for the block handed off now ([base, base + used) of it): kept only whole */
static void hole_check(off_holes_t *hs, uint32_t base, uint32_t end)
{
#if defined(XH_HARNESS)
    if (xh_hole_mut == 1 && hs->base && hs->n) {   /* (mutant 1: the old list's offsets put on this block) */
        for (uint32_t i = 0; i < hs->n; ++i) { hs->h[i][0] = hs->h[i][0] - hs->base + base; hs->h[i][1] = hs->h[i][1] - hs->base + base; }
        hs->base = base;
    }
#endif
    if (!hs->base) { hs->n = 0u; return; }
    int ok = hs->base == base && hs->n;
    for (uint32_t i = 0; ok && i < hs->n; ++i)
        ok = hs->h[i][0] >= base && hs->h[i][1] <= end && hs->h[i][0] < hs->h[i][1] && (!i || hs->h[i][0] >= hs->h[i - 1u][1]);
#if defined(XH_HARNESS)
    if (xh_hole_mut == 2) for (uint32_t i = 0; ok && i < hs->n; ++i) {   /* (mutant 2: each hole 0x100 bytes too long) */
        hs->h[i][1] += 0x100u;
        if (hs->h[i][1] > end) hs->h[i][1] = end;
        if (i + 1u < hs->n && hs->h[i][1] > hs->h[i + 1u][0]) hs->h[i][1] = hs->h[i + 1u][0];
    }
#endif
    if (!ok) { ++dpl_offload_hole_dropped; hs->n = 0u; hs->base = 0u; }
}
static uint32_t hole_bytes(const off_holes_t *hs)
{
    uint32_t b = 0u;
    for (uint32_t i = 0; i < hs->n; ++i) { const uint32_t h0 = (hs->h[i][0] + 3u) & ~3u, h1 = hs->h[i][1] & ~3u; if (h1 > h0) b += h1 - h0; }
    return b;
}
#if defined(XH_HARNESS)
/* The harness's arms (tests/t_lod_render.c sets dpl_offload_hole_skip per run with XH_HOLESKIP):
 *   XH_HOLESKIP_ALL=1   the switch on in every test (the suites at value 1)
 *   XH_HOLE_POISON=P    (P 1..18) after the rebase that skipped them, every byte of the handed-off block's holes rewritten
 *                       with pattern P - the window in which the region reads that block and the game does not; the next
 *                       prepare's copy into that block must cover them (checked: xh_hole_uncovered, a [fail] line), and at
 *                       the run's end (dpl_offload_hole_fixup) a block not copied since gets its bytes back and their
 *                       skipped rebase, so the runs' memory compares
 *   XH_HOLE_MUT=M       1 the last prepare's list instead of this join's (a list not tied to its join); 2 each hole 0x100
 *                       bytes longer (into the records after it): the gate must fail
 *   XH_HOLE_LOG=1       a line a prepare: the list, the bytes skipped, the hits */
int xh_hole_mut, xh_hole_all, xh_hole_poison, xh_hole_log;
uint32_t xh_hole_uncovered, xh_hole_poisoned, xh_hole_fixed;
static void xh_hole_env(void)              /* (each case's reset: dpl_offload_lod_reset) */
{
    xh_hole_all = getenv("XH_HOLESKIP_ALL") != NULL;
    xh_hole_poison = getenv("XH_HOLE_POISON") ? atoi(getenv("XH_HOLE_POISON")) : 0;
    xh_hole_mut = getenv("XH_HOLE_MUT") ? atoi(getenv("XH_HOLE_MUT")) : 0;
    xh_hole_log = getenv("XH_HOLE_LOG") != NULL;
}
#define XH_HOLE_ALL xh_hole_all
static struct { uint32_t on, blk, nv, lo, hi, live[16], snaps[16], nb; off_holes_t hs; uint8_t *save; } g_hp[2];   /* (per block of the pair) */
static uint32_t hole_pat(uint32_t p, uint32_t a, uint32_t w, const uint32_t *live, const uint32_t *snaps)
{
    uint32_t x = a * 2654435761u ^ 0x9E3779B9u; x ^= x >> 15; x *= 0x85EBCA6Bu; x ^= x >> 13;
    switch (p) {
    case 1: return 0u;                      case 2: return 0xFFFFFFFFu;            case 3: return 0xDEADBEEFu;
    case 4: return 0x7FC00000u;             case 5: return 0x3F800000u;            case 6: return 0x80000000u | (a & 0x0FFFFFFCu);
    case 7: return a;                       case 8: return live[0] ? live[0] + ((a >> 2) % 0x140u) * 4u : 0x80001000u;   /* (into a live view) */
    case 9: return snaps[0] ? snaps[0] + ((a >> 2) % 0x140u) * 4u : 0x80002000u;   /* (into its snapshot) */
    case 10: return (a ^ 0x40u) & ~3u;      case 11: return x;                     case 12: return w ^ 1u;
    case 13: return w ^ 0x80000000u;        case 14: return 0x00011000u;           case 15: return __builtin_bswap32(w);
    case 16: return dpl_arena_span[1] ? dpl_arena_span[1] : 0x80003000u;          case 17: return 0xCDCDCDCDu;
    default: return w + 4u;
    }
}
static void hole_poison(DPL_BASES_PARAMS, uint32_t blk, const off_holes_t *hs, uint32_t lo, uint32_t hi, const uint32_t *live,
                        const uint32_t *snaps, uint32_t nv)
{
    DPL_BASES_USED();
    if (!hs->n) return;                    /* (every skip noted for the run's end, poison or not: the reference rebased the holes) */
    const int s = blk == g_arena[1];
    free(g_hp[s].save); g_hp[s].save = NULL; g_hp[s].on = 0u;
    uint32_t nb = 0u;
    for (uint32_t i = 0; i < hs->n; ++i) nb += hs->h[i][1] - hs->h[i][0];
    uint8_t *sv = malloc(nb ? nb : 1u);
    if (!sv) return;
    uint32_t o = 0u;
    for (uint32_t i = 0; i < hs->n; ++i)                   /* (a dword at a time: its pattern from its bytes before any
                                                             * is rewritten; only the hole's bytes of it rewritten) */
        for (uint32_t d = hs->h[i][0] & ~3u; d < hs->h[i][1]; d += 4u) {
            const uint32_t pw = hole_pat((uint32_t)xh_hole_poison, d, X_M32(d), live, snaps);
            for (uint32_t a = d < hs->h[i][0] ? hs->h[i][0] : d; a < d + 4u && a < hs->h[i][1]; ++a) {
                sv[o++] = X_M8(a);
                if (xh_hole_poison) X_W8(a) = (uint8_t)(pw >> (8u * (a & 3u)));
            }
        }
    g_hp[s].on = 1u; g_hp[s].blk = blk; g_hp[s].hs = *hs; g_hp[s].save = sv; g_hp[s].nb = nb;
    g_hp[s].lo = lo; g_hp[s].hi = hi; g_hp[s].nv = nv;
    for (uint32_t k = 0; k < 16u; ++k) { g_hp[s].live[k] = k < nv ? live[k] : 0u; g_hp[s].snaps[k] = k < nv ? snaps[k] : 0u; }
    if (xh_hole_poison) xh_hole_poisoned += nb;
}
/* the copy into blk covered [0, n0) and the two ranges (offsets): each poisoned hole of blk must lie inside */
static void hole_covered(uint32_t blk, uint32_t n0, uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1)
{
    for (int s = 0; s < 2; ++s) {
        if (!g_hp[s].on || g_hp[s].blk != blk) continue;
        for (uint32_t i = 0; i < g_hp[s].hs.n; ++i) {
            const uint32_t l = g_hp[s].hs.h[i][0] - blk, h = g_hp[s].hs.h[i][1] - blk;
            uint32_t p = l;                                 /* (the union of [0, n0), [a0, a1), [b0, b1) walked from l) */
            for (int k = 0; k < 4 && p < h; ++k) {
                if (p < n0) p = n0;
                else if (p >= a0 && p < a1) p = a1;
                else if (p >= b0 && p < b1) p = b1;
                else break;
            }
            if (p < h) { ++xh_hole_uncovered; printf("  [fail] hole skip: the copy into %08X left hole %08X..%08X from %08X (copied [0, %X) + [%X, %X) + [%X, %X))\n",
                                                    blk, g_hp[s].hs.h[i][0], g_hp[s].hs.h[i][1], blk + p, n0, a0, a1, b0, b1); }
        }
        free(g_hp[s].save); g_hp[s].save = NULL; g_hp[s].on = 0u;
    }
}
void dpl_offload_hole_fixup(xctx *c)   /* (the run's end: a poisoned block not copied since - its bytes back, then the skipped rebase) */
{
    DPL_LOCAL_BASES(c);
    for (int s = 0; s < 2; ++s) {
        if (!g_hp[s].on) continue;
        uint32_t o = 0u;
        for (uint32_t i = 0; i < g_hp[s].hs.n; ++i)
            for (uint32_t a = g_hp[s].hs.h[i][0]; a < g_hp[s].hs.h[i][1]; ++a) X_W8(a) = g_hp[s].save[o++];
        for (uint32_t i = 0; i < g_hp[s].hs.n; ++i) {
            const uint32_t h0 = (g_hp[s].hs.h[i][0] + 3u) & ~3u, h1 = g_hp[s].hs.h[i][1] & ~3u;
            if (h1 > h0) (void)rebase_scan(DPL_BASES, h0, h1, g_hp[s].lo, g_hp[s].hi, g_hp[s].live, g_hp[s].snaps, g_hp[s].nv);
        }
        free(g_hp[s].save); g_hp[s].save = NULL; g_hp[s].on = 0u; ++xh_hole_fixed;
    }
}
static void hole_log(const char *where, const off_holes_t *hs, uint32_t hits)
{
    if (!xh_hole_log) return;
    printf("  [hole skip] %s: %u holes, %u bytes skipped, %u hits", where, hs->n, hole_bytes(hs), hits);
    for (uint32_t i = 0; i < hs->n && i < 4u; ++i) printf(" %08X..%08X", hs->h[i][0], hs->h[i][1]);
    printf("\n");
}
#define HOLE_POISON(blk, hs, lo, hi, live, snaps, nv) hole_poison(DPL_BASES, blk, hs, lo, hi, live, snaps, nv)
#define HOLE_LOG(w, hs, h) hole_log(w, hs, h)
#else
#define HOLE_POISON(blk, hs, lo, hi, live, snaps, nv) ((void)0)
#define HOLE_LOG(w, hs, h) ((void)0)
#define XH_HOLE_ALL 0
#endif
/* dpl_offload_rebase_rt: prepare's rebase inputs per packet slot, run (and cleared) by that slot's region */
static struct { uint32_t on, from, end, lo, hi, nv, live[16], snaps[16], sfrom, send, list; off_holes_t hs; } g_rb[2];   /* (sfrom / send: the
                                                                 * vehicle job's span, below; list: REBASE BY LIST's, 0 = the scan; hs: HOLE SKIP's list, above) */
/* P2 (2026-10-30) VEHICLE JOB PLACE AHEAD (src/dpl_vehloop_par_hle.c): the vehicles' records may sit in a span at the
 * top of the arena block, above its used count, with the arena's capacity lowered by the span: [0] the true capacity
 * while the span is off it (0: no span), [1] / [2] the span's used part this frame (guest addresses, [1] == [2]: none).
 * A new pair is sized from the true capacity, and the span's records are rebased like the block's own. */
extern uint32_t dpl_arena_span[3];
static int up_slot(DPL_BASES_PARAMS, uint32_t tab, uint32_t key, uint32_t *data, uint32_t *size)
{
    DPL_BASES_USED();
    const uint32_t s = X_M32(tab + 8u * key);
    if ((s & 0xF0000000u) != 0x80000000u) return 0;
    const uint32_t b = X_M32(s);             /* (the buffer record: on the heap, or static - 0x38F14C for key 22) */
    if (!(((b & 0xF0000000u) == 0x80000000u) || (b >= 0x00011000u && b < 0x00400000u))) return 0;
    *data = X_M32(b); *size = X_M32(b + 4u);
    return (*data & 0xF0000000u) == 0x80000000u && *size && *size <= 0x400000u;
}
static void prepare_staging(DPL_BASES_PARAMS, dpl_ho_t *h)
{
    DPL_BASES_USED();
    h->up_n = 0u;
    dpl_offload_up_bytes = 0u;
    const uint32_t m = X_IMG32(0x3F0CE8u);
    if (!dpl_offload_staging || !m) { g_up_prev_n = 0u; return; }   /* (the copies are stale from here on) */
    uint32_t keys = X_M32(m), cap = X_M32(m + 4u);
    const uint32_t tab = X_M32(m + 8u);
    if (keys > cap) keys = cap;
    if (keys > 4096u) keys = 4096u;
    if (!g_up_area) {
        uint32_t total = 0u, d, n;
        for (uint32_t k = 0; k < keys; ++k) if (up_slot(DPL_BASES, tab, k, &d, &n)) total += (n + 15u) & ~15u;
        g_up_cap = total + total / 4u + 0x40000u;
        g_up_area = dpl_offload_port_galloc(g_up_cap, 16u);
        if (!g_up_area) { g_up_cap = 0u; ++dpl_offload_up_full; return; }
    }
    /* incremental (dpl_offload_up_incr, once the write row 0x255170 has run): a slot whose data, size and copy are
     * the last prepare's gets only the pages written since then (dpl_up_dirty, src/dpl_lod_upw_hle.c) - its copy
     * holds the rest already; any other slot is copied whole */
    const int incr = dpl_offload_up_incr && dpl_up_row_seen;
    const int rng = incr && dpl_offload_up_ranges && !dpl_up_rng_over;   /* (S BYTE RANGES, above) */
    uint8_t inc[DPL_UP_MAX];               /* the slots copied from the ranges */
    uint32_t ninc = 0u;
    uint32_t off = 0u, d, n, copied = 0u;
    for (uint32_t k = 0; k < keys; ++k) {
        if (!up_slot(DPL_BASES, tab, k, &d, &n)) continue;
        const uint32_t rn = (n + 15u) & ~15u;
        if (off + rn > g_up_cap || h->up_n == DPL_UP_MAX) { ++dpl_offload_up_full; continue; }
        const uint32_t i = h->up_n, copy = g_up_area + off;
        if (incr && i < g_up_prev_n && g_up_prev[i].lo == d && g_up_prev[i].size == n && g_up_prev[i].copy == copy && rng) {
            inc[ninc++] = (uint8_t)i;              /* (after the loop: its written bytes) */
        } else if (incr && i < g_up_prev_n && g_up_prev[i].lo == d && g_up_prev[i].size == n && g_up_prev[i].copy == copy) {
            for (uint32_t a = d & ~0xFFFu; a - (d & ~0xFFFu) < n + (d & 0xFFFu); a += 0x1000u) {
                const uint32_t pg = (a & 0x0FFFFFFFu) >> 12;
                if (!(dpl_up_dirty[pg >> 3] & (1u << (pg & 7u)))) continue;
                const uint32_t lo = a < d ? d : a, hi = a + 0x1000u - d > n ? d + n : a + 0x1000u;
                up_copy(DPL_BASES, copy + (lo - d), lo, hi - lo);
                copied += hi - lo;
            }
        } else {
            up_copy(DPL_BASES, copy, d, n);
            copied += n;
        }
        h->up[i].lo = d; h->up[i].size = n; h->up[i].copy = copy; ++h->up_n;
        off += rn;
    }
    for (uint32_t r = 0; r < (rng ? dpl_up_nrng : 0u); ++r) {   /* S BYTE RANGES: the unchanged slots' written bytes */
        const uint32_t ra = dpl_up_rng[r][0], re = dpl_up_rng[r][1];
        for (uint32_t k = 0; k < ninc; ++k) {
            const uint32_t i = inc[k], sd = h->up[i].lo, se = sd + h->up[i].size;
            const uint32_t lo = ra > sd ? ra : sd, hi = re < se ? re : se;
            if (hi <= lo) continue;
            up_copy(DPL_BASES, h->up[i].copy + (lo - sd), lo, hi - lo);
            copied += hi - lo;
            if (ra >= sd && re <= se) break;       /* (the range lies in this slot: the usual case) */
        }
    }
    dpl_offload_up_nrng = rng ? dpl_up_nrng : 0u;
#if defined(XH_HARNESS)
    {   /* XH_OFFLOAD_UPCHK=1: every slot's copy against its live data (= what a whole copy would leave) */
        static int chk = -1;
        if (chk < 0) chk = getenv("XH_OFFLOAD_UPCHK") != NULL;
        if (chk) {
            uint32_t dw = 0u, all = 0u;
            for (uint32_t i = 0; i < h->up_n; ++i) {
                all += h->up[i].size;
                for (uint32_t b = 0; b < h->up[i].size; ++b) dw += X_M8(h->up[i].copy + b) != X_M8(h->up[i].lo + b);
            }
            printf("  up ranges: %s, %u ranges%s, %u slots incremental of %u, copied %u of %u bytes, differ %u bytes; row calls %u\n",
                   rng ? "ranges" : incr ? "pages" : "whole", dpl_up_nrng, dpl_up_rng_over ? " (over)" : "", ninc,
                   h->up_n, copied, all, dw, dpl_offload_upw_calls);
            dpl_offload_upw_calls = 0u;
        }
    }
#endif
    g_up_prev_n = h->up_n;
    for (uint32_t i = 0; i < h->up_n; ++i) { g_up_prev[i].lo = h->up[i].lo; g_up_prev[i].size = h->up[i].size; g_up_prev[i].copy = h->up[i].copy; }
    __builtin_memset(dpl_up_dirty, 0, UP_DIRTY_BYTES);
    dpl_up_nrng = 0u; dpl_up_rng_over = 0u;
    dpl_offload_up_bytes = copied;
}
/* SKIP UNCHANGED PAGES (above): the part of [lo, hi) between m and hw, copied from base into other; its bytes */
static uint32_t ask_range(DPL_BASES_PARAMS, uint32_t other, uint32_t base, uint32_t lo, uint32_t hi, uint32_t m, uint32_t hw)
{
    if (lo < m) lo = m;
    if (hi > hw) hi = hw;
    if (hi <= lo) return 0u;
    up_copy(DPL_BASES, other + lo, base + lo, hi - lo);
    return hi - lo;
}
/* (M4-14, 2026-12-14) EARLY COPY: most of the arena copy above, made by the region thread from the frame start on.
 * At the frame start region N-1 has ended and the block the next hand-off copies (the live one) is finished: until prepare,
 * core 0 only adds records above its used count (the pre-pass 0x25AFA0; M4-13's comparison and M4-14's store watch). So
 * core 0 notes both blocks and the used count there (dpl_offload_copy_early_begin, at the end of the port's frame start), the
 * region thread copies [0, n) in pieces of 8 KB from the front (dpl_offload_copy_step), and prepare takes the unclaimed ones
 * from the back, waits for a claimed one, and copies what was added and the spans itself: the same bytes as without the switch.
 * One thing writes the other block meanwhile: the hand-off's publish puts the last region's remap words (+0x18) back, and some of their
 * objects are records in it (or, by the code, in the live block). Today the copy comes after and covers them. Their addresses are known at the frame start (the region has
 * ended): noted there, copied again by prepare; more than EC_FIX of them: no early copy in that frame.
 * Not with the vehicle job still open at the frame start (its join is then the sort's, and places its records after this), not while
 * a job is given up (its helpers may still write their span: dpl_arena_span[0] set and nothing handed over in it), not for a new pair.
 * prepare uses the part only for the same two blocks and a used count not below the noted one;
 * otherwise, and on every path without a prepare, the copy is ended and forgotten (dpl_offload_copy_stop), and the next prepare copies
 * as without the switch.
 * `uint32_t dpl_offload_copy_early = 0u;` (menu EARLY COPY, DEBUG: 0 OFF, 1 ON, 2 VERIFY: prepare compares the part with its
 * source before it trusts it; a difference: dpl_offload_ec_bad, the address of the first, and the part copied again). */
#if defined(XH_HARNESS)
uint32_t dpl_offload_copy_early = 0u;
#else
uint32_t dpl_offload_copy_early = 1u;   /* the Vita: = the menu row's default 1 (12-15); the PC tests keep theirs and set it themselves */
#endif
uint32_t dpl_offload_ec_bytes, dpl_offload_ec_c0_bytes, dpl_offload_ec_jobs, dpl_offload_ec_used, dpl_offload_ec_dropped, dpl_offload_ec_open;   /* statistics,
                                            * core 0's, the port's line clears them: bytes copied by the region thread, pieces by core 0;
                                            * copies begun, used by a prepare, dropped; frames with the vehicle job open */
uint32_t dpl_offload_ec_given;             /* frames with a job given up, since the boot */
uint32_t dpl_offload_ec_wait_n, dpl_offload_ec_wait_us, dpl_offload_ec_wait_worst;   /* core 0's waits for a claimed piece */
uint32_t dpl_offload_ec_chk, dpl_offload_ec_bad, dpl_offload_ec_bad_at, dpl_offload_ec_bad_was, dpl_offload_ec_bad_is;   /* VERIFY: KB compared, words that
                                            * differ (both since the boot), the last one's address, the copy's and the source's word */
enum { EC_PIECE = 0x2000u, EC_FIX = 256u };
uint32_t dpl_offload_ec_fixed;             /* statistics, since the boot: words copied again after the publish */
uint32_t dpl_offload_w18_count(void); uint32_t dpl_offload_w18_mat(uint32_t i);   /* src/dpl_offload_hle.c: the words the next publish stores */
static struct { uint32_t on, base, other, n, np, nfix, fix[EC_FIX]; } g_ec;   /* core 0, before the claim word's release: the blocks, the bytes, the pieces */
static volatile uint32_t g_ec_claim;       /* the unclaimed pieces [low half, high half): the region thread takes from the front, core 0 from the back */
static volatile uint32_t g_ec_done;        /* pieces the region thread has finished */
extern volatile int dpl_vehjob_late_open;  /* src/dpl_vehloop_par_hle.c */
#if defined(XH_HARNESS)
int xh_ec_mut;   /* (tests, mutants) 1 a piece not copied, 2 the job's open join ignored, 3 / 4 / 5 other base / block / count at prepare,
                  * 6 the published words not copied again (8: the rig's, no stop at the frame's end) */
uint32_t xh_ec_blk[2];   /* the last copy's target and length */
#endif
static inline void ec_yield(void)
{
#if defined(__vita__)
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}
static int ec_claim(int back)              /* a piece's index, -1: none left */
{
    uint32_t v = __atomic_load_n(&g_ec_claim, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t f = v & 0xFFFFu, b = v >> 16;
        if (f >= b) return -1;
        if (__atomic_compare_exchange_n(&g_ec_claim, &v, back ? v - 0x10000u : v + 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return (int)(back ? b - 1u : f);
    }
}
static uint32_t ec_piece(DPL_BASES_PARAMS, int k)
{
    const uint32_t o = (uint32_t)k * EC_PIECE, n = g_ec.n - o < EC_PIECE ? g_ec.n - o : EC_PIECE;
#if defined(XH_HARNESS)
    if (xh_ec_mut == 1 && k == 1) return n;
#endif
    up_copy(DPL_BASES, g_ec.other + o, g_ec.base + o, n);
    return n;
}
/* the region thread: one piece; 0: none left */
int dpl_offload_copy_step(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const int k = ec_claim(0);
    if (k < 0) return 0;
    (void)ec_piece(DPL_BASES, k);
    __atomic_add_fetch(&g_ec_done, 1u, __ATOMIC_RELEASE);
    return 1;
}
/* core 0: nothing unclaimed is left; until the region thread has finished its pieces */
static void ec_join(void)
{
    const uint32_t f = __atomic_load_n(&g_ec_claim, __ATOMIC_ACQUIRE) & 0xFFFFu;
    if (__atomic_load_n(&g_ec_done, __ATOMIC_ACQUIRE) == f) return;
    const uint64_t t0 = off_now_us();
    uint64_t d = 0u;
    while (__atomic_load_n(&g_ec_done, __ATOMIC_ACQUIRE) != f) {
        for (int i = 0; i < 64; ++i) ec_yield();
        d = off_now_us() - t0;
#if defined(__vita__)
        if (d > 300u) sceKernelDelayThread(50);                /* (the region thread lost its core) */
#endif
    }
    ++dpl_offload_ec_wait_n; dpl_offload_ec_wait_us += (uint32_t)d;
    if ((uint32_t)d > dpl_offload_ec_wait_worst) dpl_offload_ec_wait_worst = (uint32_t)d;
}
/* core 0: no part of it will be used. A frame without a prepare, a prepare that cannot, before a new one */
void dpl_offload_copy_stop(void)
{
    if (!g_ec.on) return;
    while (ec_claim(1) >= 0) { }
    ec_join();
    g_ec.on = 0u; ++dpl_offload_ec_dropped;
}
/* core 0, the frame start, region N-1 ended: 1 = there are pieces to copy (wake the region thread) */
int dpl_offload_copy_early_begin(xctx *c)
{
    DPL_LOCAL_BASES(c);
    dpl_offload_copy_stop();
    if (!dpl_offload_copy_early || !dpl_offload_arena_copy) return 0;
    if (dpl_vehjob_late_open
#if defined(XH_HARNESS)
        && xh_ec_mut != 2
#endif
       ) { ++dpl_offload_ec_open; return 0; }
    if (dpl_arena_span[0] && dpl_arena_span[1] == dpl_arena_span[2]) { ++dpl_offload_ec_given; return 0; }   /* (a job given up) */
    const uint32_t base = X_IMG32(0x3E5080u), used = X_IMG32(0x3E5088u);
    if (!(X_IMG8(0x3E5098u)) || !base || !g_arena[1] || (base != g_arena[0] && base != g_arena[1]) || used > g_arena_cap) return 0;
    const int oi = base == g_arena[0];
    if (g_arena_full_base != g_arena[0] || g_arena_full[oi] != g_arena[oi]) return 0;   /* (its whole copy is still owed) */
    const uint32_t n = used & ~63u;
    if (n < EC_PIECE) return 0;
    g_ec.nfix = 0u;
    for (uint32_t i = 0, k = dpl_offload_w18_count(); i < k; ++i) {
        const uint32_t m = dpl_offload_w18_mat(i) + 0x18u;         /* in the copy's target, or in its source (never seen) */
        for (int b = 0; b < 2; ++b) {
            const uint32_t o = m - (b ? base : g_arena[oi]);
            if (o + 1u > n) continue;                              /* (neither of its two bytes is in the part) */
            if (g_ec.nfix == EC_FIX) return 0;
            g_ec.fix[g_ec.nfix++] = o;
        }
    }
    g_ec.base = base; g_ec.other = g_arena[oi]; g_ec.n = n; g_ec.np = (n + EC_PIECE - 1u) / EC_PIECE; g_ec.on = 1u;
#if defined(XH_HARNESS)
    if (xh_ec_mut == 3) g_ec.base += 64u;
    if (xh_ec_mut == 4) g_ec.other += 64u;
    if (xh_ec_mut == 5) g_ec.n += 0x8000u;
#endif
#if defined(XH_HARNESS)
    xh_ec_blk[0] = g_ec.other; xh_ec_blk[1] = g_ec.n;
#endif
    g_ec_done = 0u; ++dpl_offload_ec_jobs;
    __atomic_store_n(&g_ec_claim, g_ec.np << 16, __ATOMIC_RELEASE);
    return 1;
}
/* prepare: the bytes of [0, u) that are copied already (0: none, copy them all) */
static uint32_t ec_take(DPL_BASES_PARAMS, uint32_t other, uint32_t base, uint32_t u, int usable)
{
    if (!g_ec.on) return 0u;
    if (!usable || g_ec.base != base || g_ec.other != other || u < g_ec.n) { dpl_offload_copy_stop(); return 0u; }
    uint32_t mine = 0u;
    for (int k; (k = ec_claim(1)) >= 0;) mine += ec_piece(DPL_BASES, k);
    ec_join();
    g_ec.on = 0u; ++dpl_offload_ec_used;
    dpl_offload_ec_c0_bytes += mine; dpl_offload_ec_bytes += g_ec.n - mine;
#if defined(XH_HARNESS)
    if (xh_ec_mut != 6)
#endif
    for (uint32_t i = 0; i < g_ec.nfix; ++i)                   /* the publish's two bytes each, as the block has them */
        for (uint32_t o = g_ec.fix[i]; o != g_ec.fix[i] + 2u; ++o) if (o < g_ec.n) X_W8(other + o) = X_M8(base + o);
    dpl_offload_ec_fixed += g_ec.nfix;
    if (dpl_offload_copy_early >= 2u) {
        uint32_t bad = 0u;
        for (uint32_t o = 0; o < g_ec.n; o += 4u) {
            const uint32_t a = X_M32(other + o), b = X_M32(base + o);
            if (a != b && !bad++) { dpl_offload_ec_bad_at = base + o; dpl_offload_ec_bad_was = a; dpl_offload_ec_bad_is = b; }
        }
        dpl_offload_ec_chk += g_ec.n >> 10;
        if (bad) { dpl_offload_ec_bad += bad; return 0u; }
    }
    return g_ec.n;
}
static void offload_prepare_body(xctx *c, dpl_rt_packet_t *p, int slot);
static void vsw_save(DPL_BASES_PARAMS, int si, const uint32_t *live);   /* the view-swap test (the region's section) */
void dpl_offload_prepare(xctx *c, dpl_rt_packet_t *p, int slot)
{
    const uint64_t t0 = off_now_us();
    dpl_offload_us_views = dpl_offload_us_arena = dpl_offload_us_staging = dpl_offload_us_rebase = dpl_offload_us_list = 0u;
    offload_prepare_body(c, p, slot);
    dpl_offload_us_prepare = (uint32_t)(off_now_us() - t0);
}
static void offload_prepare_body(xctx *c, dpl_rt_packet_t *p, int slot)
{
    DPL_LOCAL_BASES(c);
    uint64_t tp = off_now_us(), tq;
    slot &= 1;
    dpl_ho_t *const h = &dpl_offload_ho_slot[slot];
    *h = dpl_offload_ho;
    h->packet = p;
    dpl_offload_prepared_ok = 0;
    off_holes_t hs_;                                           /* (HOLE SKIP: the join's list, taken now - a failed prepare drops it) */
    hole_take(&hs_);
    const uint32_t mgr = X_IMG32(0x3E387Cu), list = mgr ? X_M32(mgr + 0x138u) : 0u;
    const uint32_t ready = X_IMG8(0x3E5098u), base = X_IMG32(0x3E5080u), cap_ = X_IMG32(0x3E5084u);
    const uint32_t cap = dpl_arena_span[0] > cap_ ? dpl_arena_span[0] : cap_;   /* (PLACE AHEAD: the true capacity) */
    const uint32_t sfrom = (dpl_arena_span[1] + 3u) & ~3u, send = dpl_arena_span[2];
    if (ready && cap > g_arena_cap) { g_arena[0] = g_arena[1] = 0u; g_arena_cap = cap; }   /* a bigger arena: new pair */
    if (!g_snap_area) g_snap_area = dpl_offload_port_galloc(SNAP_BYTES, 16u);
    /* the region's only non-D3D calls are under the vertex / index buffer tables' lazy creation (DplDrawPrimitive ->
     * 0x255910 / 0x255940 -> 0x255600 / 0x255690: the CRT's atexit and heap, the kernel's memory and critical-section
     * calls): until the first draw has made both ([0x3F0CE8], [0x3F0CEC]), the region stays inline */
    const int tables = X_IMG32(0x3F0CE8u) != 0u && X_IMG32(0x3F0CECu) != 0u;
    if (!tables || !g_snap_area || !list || !adopt(g_list, list, LIST_BYTES + 8u) || (ready && !adopt(g_arena, base, g_arena_cap))) {
        ++dpl_offload_prepare_fail; dpl_offload_copy_stop();
        g_noprep = 1u;                                         /* (above; the caller's inline region calls it too) */
        if (X_IMG32(0x3E5088u) > g_noprep_used) g_noprep_used = X_IMG32(0x3E5088u);
        h->packet = (const dpl_rt_packet_t *)0;
        return;
    }
    const uint32_t r = h->renderer;
    uint32_t live[16], snaps[16], lo = 0xFFFFFFFFu, hi = 0u, nv = 4u;
    for (uint32_t j = 0; j < 16u; ++j) { h->slot[j] = X_M32(r + 4u + 4u * j); h->view[j] = X_M32(r + 0x44u + 4u * j); }
    if (dpl_offload_snap_all) {                                /* views 4-15 too (above) */
        uint32_t any = 0u;
        for (uint32_t k = 4u; k < 16u; ++k) any |= h->view[k];
        if (any && !g_snap_area12) g_snap_area12 = dpl_offload_port_galloc(SNAP12_BYTES, 16u);
        if (g_snap_area12) nv = 16u;
        else for (uint32_t k = 4u; k < 16u; ++k) dpl_offload_snap_fail += h->view[k] != 0u;
    }
    h->nsnap = nv;
    for (uint32_t k = 0; k < nv; ++k) {
        const uint32_t v = live[k] = h->view[k];
        const uint32_t snap = snaps[k] = k < 4u ? ((g_snap_area + 0xFFFFu) & ~0xFFFFu) + k * SNAP_WIN + (v & 0xFFFFu)
                                                : ((g_snap_area12 + 0xFFFFu) & ~0xFFFFu) + (k - 4u) * SNAP_WIN + (v & 0xFFFFu);
        if (k < 4u) p->view_snap[k] = 0u;
        if (!v) continue;
        if (k >= 4u) {                                         /* an earlier view: its snapshot; an overlap: live */
            uint32_t i = 0;
            while (i < k && !(live[i] && (v - live[i] < VIEW_SNAP || live[i] - v < VIEW_SNAP))) ++i;
            if (i < k) {
                live[k] = 0u;
                if (v == live[i]) h->view[k] = snaps[i]; else ++dpl_offload_snap_fail;
                continue;
            }
        }
        if (v < lo) lo = v;
        if (v + VIEW_SNAP > hi) hi = v + VIEW_SNAP;
        for (uint32_t o = 0; o < VIEW_SNAP; o += 4u) {
            uint32_t w = X_M32(v + o);
            if (o >= SELF_LO && o < SELF_HI && w - v < VIEW_SNAP) w = w - v + snap;   /* a pointer into the view */
            X_W32(snap + o) = w;
        }
        if (k < 4u) p->view_snap[k] = snap;
        h->view[k] = snap;
    }
    vsw_save(DPL_BASES, slot, live);                           /* the view-swap test (debugging; 0: nothing) */
    tq = off_now_us(); dpl_offload_us_views = (uint32_t)(tq - tp); tp = tq;
    const uint32_t other_arena = base == g_arena[0] ? g_arena[1] : g_arena[0];
    dpl_offload_arena_bytes = 0u;
    if (ready && dpl_offload_arena_copy) {                     /* the next block starts as this one (above) */
        if (g_arena_full_base != g_arena[0]) { g_arena_full[0] = g_arena_full[1] = 0u; g_arena_full_base = g_arena[0]; }
        const int oi = other_arena == g_arena[1];
        int full = 0;
        if (g_arena_full[oi] != other_arena) {                 /* each block of a new pair: all of it, once */
            up_copy(DPL_BASES, other_arena, base, cap & ~3u);
            g_arena_full[oi] = other_arena; g_arena_hw = 0u; dpl_offload_arena_bytes += cap & ~3u;
            full = 1;
        }
        const uint32_t used = X_IMG32(0x3E5088u), u = used < cap ? used : cap;
        if (used > g_arena_hw) g_arena_hw = u;
        const int noprep = g_noprep != 0u;                     /* (above: frames without a prepare since the last copy) */
        if (noprep) {
            const uint32_t n = g_noprep_used < cap ? g_noprep_used : cap;
#if defined(XH_HARNESS)
            if (getenv("XH_OFFLOAD_SKIPCHK") && full) printf("  arena after frames without a prepare: they used up to %u; the "
                                                             "new pair's whole copy covers it, the mark stays %u\n", g_noprep_used, g_arena_hw);
            else if (getenv("XH_OFFLOAD_SKIPCHK")) printf("  arena after frames without a prepare: they used up to %u, the mark %u -> %u\n",
                                                     g_noprep_used, g_arena_hw, n > g_arena_hw ? n : g_arena_hw);
#endif
            if (n > g_arena_hw && !full) { dpl_offload_noprep_raised += n - g_arena_hw; g_arena_hw = n; }   /* (P2 11-11: not
                                                     * after a whole copy, above) */
            g_noprep = 0u; g_noprep_used = 0u;
        }
        const uint32_t hw = g_arena_hw & ~3u;
        const uint32_t slo = send > sfrom && sfrom - base < cap ? sfrom - base : 0u, shi = slo ? send - base : 0u;
        const uint32_t ec = ec_take(DPL_BASES, other_arena, base, u, !full);   /* (M4-14 EARLY COPY: [0, ec) is there already) */
        if (dpl_offload_arena_skip && g_ask_ok && g_ask_into == base && !noprep) {   /* (above: SKIP UNCHANGED PAGES) */
            uint32_t m = ((g_ask_used > u ? g_ask_used : u) + 3u) & ~3u;
            if (m > hw) m = hw;
            up_copy(DPL_BASES, other_arena + ec, base + ec, m - ec);
            uint32_t moved = m;
            uint32_t lo0 = g_ask_slo & ~3u, hi0 = (g_ask_shi + 3u) & ~3u, lo1 = slo & ~3u, hi1 = (shi + 3u) & ~3u;   /* the spans */
            if (hi0 > lo0 && hi1 > lo1 && lo1 <= hi0 && lo0 <= hi1) {   /* (overlapping: one range) */
                if (lo1 < lo0) lo0 = lo1;
                if (hi1 > hi0) hi0 = hi1;
                lo1 = hi1 = 0u;
            }
            moved += ask_range(DPL_BASES, other_arena, base, lo0, hi0, m, hw) + ask_range(DPL_BASES, other_arena, base, lo1, hi1, m, hw);
            dpl_offload_arena_bytes += moved;
            dpl_offload_arena_skipped = hw - moved;
#if defined(XH_HARNESS)
            hole_covered(other_arena, full ? (cap & ~3u) : m, lo0 < m ? m : lo0, hi0 > hw ? hw : hi0, lo1 < m ? m : lo1, hi1 > hw ? hw : hi1);
#endif
        } else {
            up_copy(DPL_BASES, other_arena + ec, base + ec, hw - ec);
            dpl_offload_arena_bytes += hw;
            dpl_offload_arena_skipped = 0u;
#if defined(XH_HARNESS)
            hole_covered(other_arena, full ? (cap & ~3u) : hw, 0u, 0u, 0u, 0u);
#endif
        }
#if defined(XH_HARNESS)
        {   /* XH_OFFLOAD_SKIPCHK=1: the other block against the handed-off one over [0, hw) - the whole copy's result */
            static int chk = -1;
            if (chk < 0) chk = getenv("XH_OFFLOAD_SKIPCHK") ? atoi(getenv("XH_OFFLOAD_SKIPCHK")) : 0;
            if (chk) {
                uint32_t d = 0u;
                const uint32_t to = chk >= 2 ? (cap & ~3u) : hw;   /* (P2 11-10: 2 = over [0, cap): what frames without a
                                                                    * prepare leave; PLACE AHEAD's spans differ there by design) */
                for (uint32_t o = 0; o < to; o += 4u) d += X_M32(other_arena + o) != X_M32(base + o);
                dpl_offload_arena_skipdiff += d;
                printf("  arena skip: hw %u used %u (last %u), copied %u, skipped %u, differ %u dwords\n", hw, u, g_ask_used,
                       hw - dpl_offload_arena_skipped, dpl_offload_arena_skipped, d);
            }
        }
#endif
        g_ask_ok = 1u; g_ask_into = other_arena; g_ask_used = u; g_ask_slo = slo; g_ask_shi = shi;
    } else { dpl_offload_copy_stop(); g_ask_ok = 0u; }                                     /* (no copy: the blocks no longer match) */
    tq = off_now_us(); dpl_offload_us_arena = (uint32_t)(tq - tp); tp = tq;
    prepare_staging(DPL_BASES, h);                             /* the UP geometry the region will draw */
    tq = off_now_us(); dpl_offload_us_staging = (uint32_t)(tq - tp); tp = tq;
    dpl_offload_rebased = 0u;
    g_rb[slot].on = 0u;
    dpl_offload_hole_n = dpl_offload_hole_bytes = 0u;
    if (ready && hi > lo && dpl_offload_rebase) {             /* the records' pointers into the views */
        const uint32_t used = X_IMG32(0x3E5088u), end = base + (used < cap ? used : cap);
        /* (HOLE SKIP: only with the arena copy - its next copy is what covers the holes again) */
        if ((dpl_offload_hole_skip || XH_HOLE_ALL) && dpl_offload_arena_copy) hole_check(&hs_, base, end);
        else hs_.n = 0u;
        if (hs_.n) { dpl_offload_hole_n = hs_.n; dpl_offload_hole_bytes = hole_bytes(&hs_); ++dpl_offload_hole_preps; }
        if (dpl_offload_rebase_rt) {                           /* at the region's start instead (above) */
            g_rb[slot].from = (base + 3u) & ~3u; g_rb[slot].end = end; g_rb[slot].lo = lo; g_rb[slot].hi = hi;
            g_rb[slot].nv = nv; g_rb[slot].sfrom = sfrom; g_rb[slot].send = send;
            g_rb[slot].list = dpl_offload_rebase_list ? list : 0u;   /* (M4-14 REBASE BY LIST: this frame's list; 0 = the scan) */
            for (uint32_t k = 0; k < nv; ++k) { g_rb[slot].live[k] = live[k]; g_rb[slot].snaps[k] = snaps[k]; }
            g_rb[slot].hs.base = hs_.base; g_rb[slot].hs.n = hs_.n;
            for (uint32_t i = 0; i < hs_.n; ++i) { g_rb[slot].hs.h[i][0] = hs_.h[i][0]; g_rb[slot].hs.h[i][1] = hs_.h[i][1]; }
            g_rb[slot].on = 1u;
        } else {
            dpl_offload_rebased = rebase_scan_holes(DPL_BASES, (base + 3u) & ~3u, end, &hs_, lo, hi, live, snaps, nv);
            if (send > sfrom) dpl_offload_rebased += rebase_scan(DPL_BASES, sfrom, send, lo, hi, live, snaps, nv);   /* (the span) */
            HOLE_LOG("prepare", &hs_, dpl_offload_rebased);
            HOLE_POISON(base, &hs_, lo, hi, live, snaps, nv);
        }
    }
    tq = off_now_us(); dpl_offload_us_rebase = (uint32_t)(tq - tp); tp = tq;
    p->list_obj = list; p->list_storage = list;               /* 0x255C74: the entries start at the object */
    dpl_offload_pk_key[slot] = list;                           /* (dpl_offload_ho_of's match of a copied packet) */
    p->list_count = X_M32(list + 0x100000u);
    p->mgr_9e0 = X_M32(mgr + 0x9E0u);
    const uint32_t other = list == g_list[0] ? g_list[1] : g_list[0];
    for (uint32_t o = LIST_TAIL; o < LIST_BYTES; o += 4u) X_W32(other + o) = X_M32(list + o);   /* the key bounds */
    X_W32(mgr + 0x138u) = other;
    if (ready) X_W32(0x3E5080u) = other_arena;
    dpl_offload_us_list = (uint32_t)(off_now_us() - tp);
    dpl_offload_prepared_ok = 1;
}

/* The view-swap test (the port's switch, debugging the car-distance bug, 2026-10-20): the device bisect put the
 * writer at slot 3's camera update (0x1C6C10 -> 0x250230, between post positions 212 and 213), and the harness's
 * region reads nothing of the live views. To find what the region reads live: prepare saves the slot objects of
 * views 0-3 (obj = view - 0x80, 0x5A0 bytes: the head, the view, the camera at +0x1E0, FOV / aspect at +0x478); the
 * region swaps the chosen ranges in (live <-> saved) when it starts and back when it ends. ONLY for the orders in
 * which the game thread waits while the region runs (DRAW AFTER THE FRAME with a post position, SYNC): otherwise
 * the game thread would see the old values. Bits: 1 the camera obj+0x1E0..+0x220, 2 the view part obj+0x80..+0x5A0
 * (camera, matrices, FOV included), 4 the head obj+0..+0x80 (vtable, dirty byte +0x14), 8 FOV / aspect obj+0x478..
 * +0x480. 0 (default): nothing. If the car stays put with bit 2, the live read is in the view part; then 1 / 8. */
uint32_t dpl_offload_viewswap_test = 0u;   /* the port's switch (debugging): the ranges above */
uint32_t dpl_offload_viewswaps;            /* statistics: regions run with the swap */
enum { VSW_BYTES = 0x5A0u };
static uint32_t g_vsw_saved[2][4][VSW_BYTES / 4u];
static uint32_t g_vsw_obj[2][4], g_vsw_bits[2];
static void vsw_save(DPL_BASES_PARAMS, int si, const uint32_t *live)
{
    DPL_BASES_USED();
    g_vsw_bits[si] = dpl_offload_viewswap_test;
    for (int k = 0; k < 4; ++k) {
        const uint32_t obj = g_vsw_bits[si] && live[k] ? live[k] - 0x80u : 0u;
        g_vsw_obj[si][k] = obj;
        if (obj) for (uint32_t i = 0; i < VSW_BYTES / 4u; ++i) g_vsw_saved[si][k][i] = X_M32(obj + 4u * i);
    }
}
static void vsw_swap(DPL_BASES_PARAMS, int si)
{
    DPL_BASES_USED();
    const uint32_t b = g_vsw_bits[si];
    if (!b) return;
    for (int k = 0; k < 4; ++k) {
        const uint32_t obj = g_vsw_obj[si][k];
        if (!obj) continue;
        for (uint32_t o = 0; o < VSW_BYTES; o += 4u) {
            const int in = ((b & 1u) && o >= 0x1E0u && o < 0x220u) || ((b & 2u) && o >= 0x80u) || ((b & 4u) && o < 0x80u) ||
                           ((b & 8u) && o >= 0x478u && o < 0x480u);
            if (!in) continue;
            const uint32_t t = X_M32(obj + o);
            X_W32(obj + o) = g_vsw_saved[si][k][o / 4u];
            g_vsw_saved[si][k][o / 4u] = t;
        }
    }
}

/* ---- the region ------------------------------------------------------------------------------------------------- */
/* The sort compares depths as floats (the row's zero test, the typed fallback's comparator), and the region thread may run
 * in the Vita's RunFast (dpl_region_x86fp off: FZ, DN), where a denormal depth equals zero. The sort runs in the game
 * thread's mode (FZ, DN off), whichever the thread is in. No rounding is involved, and neither sort uses x87. */
#if defined(__arm__)
static inline uint32_t sort_fp_enter(void)
{
    uint32_t f;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f) :: "memory");                    /* (A7: "memory" - a compiler barrier) */
    if (f & 0x03000000u) __asm__ volatile("vmsr fpscr, %0" :: "r"(f & ~0x03000000u) : "memory");
    return f;
}
static inline void sort_fp_leave(uint32_t f) { if (f & 0x03000000u) __asm__ volatile("vmsr fpscr, %0" :: "r"(f) : "memory"); }
#elif defined(XH_HARNESS) && (defined(__x86_64__) || defined(__i386__))
#include <xmmintrin.h>
int xh_offload_sort_fz;   /* (tests) MXCSR FTZ + DAZ, the host's RunFast: 1 entered and cleared as above; 2 the mutant, kept */
static inline uint32_t sort_fp_enter(void)
{
    const uint32_t f = _mm_getcsr();
    if (xh_offload_sort_fz == 2) _mm_setcsr(f | 0x8040u);
    else if (xh_offload_sort_fz == 1) { const uint32_t z = f | 0x8040u; _mm_setcsr(z); _mm_setcsr(z & ~0x8040u); }
    return f;
}
static inline void sort_fp_leave(uint32_t f) { _mm_setcsr(f); }
#else
static inline uint32_t sort_fp_enter(void) { return 0u; }
static inline void sort_fp_leave(uint32_t f) { (void)f; }
#endif
/* 0x2563E9's body on the list: ecx = the first entry, edx = the end, push the count; 0x256345 is ret 4 */
static void region_sort(DPL_BASES_PARAMS, xctx *c, uint32_t list)
{
    DPL_BASES_USED();
    const uint64_t t0 = off_now_us();
    const uint32_t fp = sort_fp_enter();
    const uint32_t bytes = X_M32(list + 0x100000u) << 4;
    c->r[1] = list; c->r[2] = list + bytes; c->r[0] = (uint32_t)((int32_t)bytes >> 4);
    X_PUSH32(c->r[0]); X_PUSH32(0x256401u);
    ROW_CALL(0x256345u, xv_hle_DplDrawSortN);
    sort_fp_leave(fp);
    __atomic_add_fetch(&dpl_offload_us_sort_rg_sum, (uint32_t)(off_now_us() - t0), __ATOMIC_RELAXED);
    __atomic_add_fetch(&dpl_offload_sort_rg_n, 1u, __ATOMIC_RELAXED);
}
/* (M4-14, 2026-12-14) SORT EARLY: the region's sort while core 0 still makes the hand-off. From the hand-off's wait for region
 * N-1 to its post the region thread has nothing to do, and core 0 publishes and prepares. The port posts the sort just before
 * those two (dpl_offload.c, mode 3), and the region finds its list sorted.
 * Independent (M4-12): the sort reads the list, the records' +8 / +0xC / +0x58 and the depth word behind +0x58, and writes the
 * list's entries. publish writes the materials' +0x18; prepare reads the list's count and key bounds and writes the views'
 * snapshots, the other arena block, the staging copies, the other list's bounds and the two base words.
 * Native sort only: a list it refuses (dpl_sortn_run 0: nothing written) is left to the region, which sorts it as today. The
 * result belongs to one list and is taken once, by the region or by an inline run on core 0 - that one only after the
 * port has seen this sort end.
 * `uint32_t dpl_offload_sort_early = 0u;` (menu SORT EARLY, DEBUG, default OFF), read by the port at each hand-off; only with SORT ON
 * DRAW CORE (else the hand-off owes no list). Statistics (the port's line): sorts and their us, refused, taken. */
#if defined(XH_HARNESS)
uint32_t dpl_offload_sort_early = 0u;
#else
uint32_t dpl_offload_sort_early = 1u;   /* the Vita: = the menu row's default 1 (12-15); the PC tests keep theirs and set it themselves */
#endif
uint32_t dpl_offload_us_sort_es_sum, dpl_offload_sort_es_n, dpl_offload_sort_es_refused, dpl_offload_sort_es_taken;
int dpl_sortn_run(uint32_t first, uint32_t last, int32_t ideal);   /* src/dpl_lod_sortn_hle.c */
static uint32_t g_es_list, g_es_ok;        /* the list being sorted or sorted early; 1 = it is sorted */
#if defined(XH_HARNESS)
int xh_es_mut;   /* (tests, mutants) 1 called sorted without a sort, 2 one entry pair swapped after it */
#endif
/* core 0, before the post: the list this hand-off owes the region (0: none, do not post) */
uint32_t dpl_offload_sort_early_begin(void)
{
    g_es_ok = 0u; g_es_list = dpl_offload_sort_early ? dpl_offload_ho.sort_list : 0u;
    return g_es_list;
}
/* the region thread, c = its context with the stack pointer as at a region's start (the two words below it are written as the
 * region's own call writes them; the registers are kept) */
void dpl_offload_sort_early_run(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t list = g_es_list;
    if (!list) return;
    const uint64_t t0 = off_now_us();
    const uint32_t fp = sort_fp_enter(), bytes = X_M32(list + 0x100000u) << 4, n = (uint32_t)((int32_t)bytes >> 4);
    X_PUSH32(n); X_PUSH32(0x256401u);
#if defined(XH_HARNESS)
    const int ok = xh_es_mut == 1 ? 1 : dpl_sortn_run(list, list + bytes, (int32_t)n);
    if (xh_es_mut == 2 && n > 1u) { const uint32_t t = X_M32(list + 4u); X_W32(list + 4u) = X_M32(list + 16u * (n - 1u) + 4u); X_W32(list + 16u * (n - 1u) + 4u) = t; }
#else
    const int ok = dpl_sortn_run(list, list + bytes, (int32_t)n);
#endif
    c->r[4] += 8u;
    sort_fp_leave(fp);
    if (ok) { __atomic_add_fetch(&dpl_offload_us_sort_es_sum, (uint32_t)(off_now_us() - t0), __ATOMIC_RELAXED); __atomic_add_fetch(&dpl_offload_sort_es_n, 1u, __ATOMIC_RELAXED); }
    else __atomic_add_fetch(&dpl_offload_sort_es_refused, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_es_ok, (uint32_t)ok, __ATOMIC_RELEASE);
}
/* whoever runs the passes: 1 = this list is sorted already. Takes the result */
static int sort_early_take(uint32_t list)
{
    const int ok = __atomic_load_n(&g_es_ok, __ATOMIC_ACQUIRE) && g_es_list == list;
    g_es_ok = 0u; g_es_list = 0u;
    if (ok) __atomic_add_fetch(&dpl_offload_sort_es_taken, 1u, __ATOMIC_RELAXED);
    return ok;
}
void dpl_region_run(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const dpl_rt_packet_t *const pk = dpl_offload_pk(c);
    const dpl_ho_t *const h = pk ? dpl_offload_ho_of(pk) : &dpl_offload_ho;
    const int snap = pk && h != &dpl_offload_ho;
    const int vsi = snap ? (int)(h - dpl_offload_ho_slot) : -1;   /* the view-swap test's slot (above) */
    if ((vsi == 0 || vsi == 1) && g_rb[vsi].on) {             /* dpl_offload_rebase_rt: prepare's rebase, here */
        const uint64_t t0 = off_now_us();
        const uint32_t rl = g_rb[vsi].list, rn = rl ? X_M32(rl + 0x100000u) : 0u;
        if (rl && rn <= RL_MAX)                                /* (M4-14 REBASE BY LIST, above) */
            dpl_offload_rebased = rebase_list(DPL_BASES, rl, rn, g_rb[vsi].from, g_rb[vsi].end, g_rb[vsi].sfrom,
                                              g_rb[vsi].send > g_rb[vsi].sfrom ? g_rb[vsi].send : g_rb[vsi].sfrom,
                                              g_rb[vsi].lo, g_rb[vsi].hi, g_rb[vsi].live, g_rb[vsi].snaps, g_rb[vsi].nv);
        else {
        dpl_offload_rebased = rebase_scan_holes(DPL_BASES, g_rb[vsi].from, g_rb[vsi].end, &g_rb[vsi].hs, g_rb[vsi].lo, g_rb[vsi].hi,
                                                g_rb[vsi].live, g_rb[vsi].snaps, g_rb[vsi].nv);   /* (HOLE SKIP: prepare's list, above) */
        if (g_rb[vsi].send > g_rb[vsi].sfrom)                  /* (PLACE AHEAD: the span) */
            dpl_offload_rebased += rebase_scan(DPL_BASES, g_rb[vsi].sfrom, g_rb[vsi].send, g_rb[vsi].lo, g_rb[vsi].hi,
                                               g_rb[vsi].live, g_rb[vsi].snaps, g_rb[vsi].nv);
        }
        HOLE_LOG("region", &g_rb[vsi].hs, dpl_offload_rebased);
        HOLE_POISON(g_rb[vsi].hs.base, &g_rb[vsi].hs, g_rb[vsi].lo, g_rb[vsi].hi, g_rb[vsi].live, g_rb[vsi].snaps, g_rb[vsi].nv);
        g_rb[vsi].on = 0u; g_rb[vsi].hs.n = 0u;
        dpl_offload_us_rebase_rt = (uint32_t)(off_now_us() - t0);
        dpl_offload_us_rebase_rt_sum += dpl_offload_us_rebase_rt;
    }
    if (vsi == 0 || vsi == 1) { vsw_swap(DPL_BASES, vsi); dpl_offload_viewswaps += g_vsw_bits[vsi] != 0u; }
    uint32_t save[8];
    for (int i = 0; i < 8; ++i) save[i] = c->r[i];
    if (h->sort_list) {
        if (!sort_early_take(h->sort_list)) region_sort(DPL_BASES, c, h->sort_list);   /* (M4-14 SORT EARLY, above) */
#if defined(XH_HARNESS)
        if (xh_offload_sort_hook) xh_offload_sort_hook(c, 2);
#endif
    }
    X_PUSH32(c->r[3]); X_PUSH32(c->r[5]); X_PUSH32(c->r[6]); X_PUSH32(c->r[7]);   /* 0x24C1E0's frame */
    c->r[3] = h->renderer;
    c->r[1] = X_IMG32(0x3F0C34u); X_PUSH32(2u); X_PUSH32(0x24C1F3u); LIFT_CALL(f_00252D10);
    c->r[0] = X_M32(c->r[3] + 0x40430u);                      /* the quality switch */
    if (c->r[0] != X_M32(c->r[3] + 0x40434u)) {
        const uint32_t q = c->r[0];
        X_W32(c->r[3] + 0x40434u) = q;
        X_PUSH32(q == 0u ? 0x24C24Cu : q == 1u ? 0x24C22Fu : 0x24C214u); LIFT_CALL(f_00262110);
        const uint32_t v = X_IMG32(0x2A3368u);
        X_W32(0x2A3368u) = v;
        if (q == 0u) c->r[2] = v; else if (q == 1u) c->r[1] = v; else c->r[0] = v;
        X_W32(0x2A376Cu) = 0x80000000u | (q == 0u ? 0u : q == 1u ? 1u : 2u);
    }
    c->r[5] = X_IMG32(0x3E387Cu);
    c->xmm[0][0] = (float)(int32_t)X_IMG32(0x3E58FCu);
    c->xmm[0][0] = c->xmm[0][0] * X_MF32(0x2FCC18u);
    { uint32_t u; __builtin_memcpy(&u, &c->xmm[0][0], 4); X_PUSH32(u); }
    X_PUSH32(0x3F800000u); c->r[1] = 0x312758u; X_PUSH32(0x24C2CFu); LIFT_CALL(f_0024A1A0);
    c->r[7] = 0xFu; c->r[6] = c->r[3] + 0x80u;
    for (;;) {
        const uint32_t j = c->r[7];
        c->r[0] = snap ? h->slot[j] : X_M32(c->r[6] - 0x40u);
        if (c->r[0]) {
            const uint32_t view = snap ? h->view[j] : X_M32(c->r[6]);
            c->r[1] = view; X_PUSH32(0x24C2EEu); LIFT_CALL(f_00260951);
            c->r[1] = view; X_PUSH32(view); X_PUSH32(j); c->r[1] = c->r[5]; X_PUSH32(0x24C2F9u);
            ROW_CALL(0x24AFCBu, xv_hle_DplT0024AFCBTimed);
        }
        c->r[6] -= 4u;
        if ((int32_t)--c->r[7] < 0) break;
    }
    c->r[2] = snap ? h->view[0] : X_M32(c->r[3] + 0x44u);
    X_PUSH32(c->r[2]); c->r[1] = c->r[5]; X_PUSH32(0x24C30Cu); ROW_CALL(0x24AA2Fu, xv_hle_DplT0024AA2FTimed);
    c->r[1] = X_IMG32(0x3F0C34u); X_PUSH32(0u); X_PUSH32(0x24C319u); LIFT_CALL(f_00252D10);
    if (h->present) {                                          /* 0x248EE0's present, as it calls it */
        X_PUSH32(0u); c->r[1] = 0x39FC34u; X_PUSH32(0x249041u); ROW_CALL(0x24C330u, xv_hle_DplT0024C330Timed);
    }
    for (int i = 0; i < 8; ++i) c->r[i] = save[i];
    if (vsi == 0 || vsi == 1) vsw_swap(DPL_BASES, vsi);       /* the live values back */
#if defined(XH_HARNESS)
    if (xh_rl_rescan && (vsi == 0 || vsi == 1) && g_rb[vsi].list) {
        rebase_scan(DPL_BASES, g_rb[vsi].from, g_rb[vsi].end, g_rb[vsi].lo, g_rb[vsi].hi, g_rb[vsi].live, g_rb[vsi].snaps, g_rb[vsi].nv);
        if (g_rb[vsi].send > g_rb[vsi].sfrom) rebase_scan(DPL_BASES, g_rb[vsi].sfrom, g_rb[vsi].send, g_rb[vsi].lo, g_rb[vsi].hi, g_rb[vsi].live, g_rb[vsi].snaps, g_rb[vsi].nv);
    }
#endif
}

 
/* The remap-lag test (the port's switch, debugging; 2026-10-20, the car-distance bug): with the offload off, the
 * passes' writes of the materials' remap word +0x18 go to the shadow, as the render thread's do, and are published
 * at the next frame's draw - so the rest of this frame (the next records' sort keys 0x2578D0 and record flags
 * 0x25B510) reads the words the passes of the frame before left, as in the overlapped orders. Everything else is
 * the original's order on one thread: an A/B for "the one-frame remap lag is what the overlapped modes show". */
uint32_t dpl_remap_lag_test = 0u;   /* the port's switch: 1 = the overlapped orders' remap lag, with the offload off */
extern uint32_t dpl_w18_lag_now;
void dpl_offload_publish(xctx *c);
void xv_hle_DplFrameDraw(xctx *restrict c)
{
    if (!dpl_offload_on) {                                     /* the lift, verbatim */
        dpl_offload_publish(c);         /* the shadow is empty unless the test ran the frame before: its words, now */
        dpl_w18_lag_now = dpl_remap_lag_test;
        xv_hle_DplT0024C1E0Timed(c);
        dpl_w18_lag_now = 0u;
        if (g_arena_cap) dpl_offload_noprep(c);   /* (P2 11-11) mode 0 after its switch frame, once a pair exists (above) */
        return;
    }
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4];
    if (g_present_handed && dpl_offload_ho.present) ++dpl_offload_present_drift;   /* 0x248EE0 did not want the last one */
    X_PUSH32(c->r[3]); X_PUSH32(c->r[5]); X_PUSH32(c->r[6]); X_PUSH32(c->r[7]);
    c->r[3] = c->r[1];
    c->r[5] = X_IMG32(0x3E387Cu);
    for (c->r[6] = c->r[3] + 0x40u, c->r[7] = 16u; c->r[7]; c->r[6] -= 4u, --c->r[7]) {   /* the pre-pass */
        c->r[1] = X_M32(c->r[6]);
        if (!c->r[1]) continue;
        c->r[0] = X_M32(c->r[6] + 0x40u); X_PUSH32(c->r[0]); X_PUSH32(0x24C27Fu); LIFT_CALL(f_0025AFA0);
    }
    c->r[1] = c->r[5]; X_PUSH32(0x24C28Cu); LIFT_CALL(f_0024A90B);
    X_PUSH32(0x2F87E4u); X_PUSH32(0xFF808080u); X_PUSH32(0x24C29Bu); LIFT_CALL(f_002A0350); c->r[4] += 8u;
#if defined(XH_HARNESS)
    if (xh_offload_sort_hook) xh_offload_sort_hook(c, 0);
#endif
    uint32_t sort_list = 0u;
    if (dpl_offload_sort_region) sort_list = X_M32(c->r[5] + 0x138u);                      /* the region's (0: no list, no sort) */
    else {
        const uint64_t ts = off_now_us();
        c->r[1] = c->r[5]; X_PUSH32(0x24C2A5u); LIFT_CALL(f_0024A927);                     /* the sort */
        __atomic_add_fetch(&dpl_offload_us_sort_c0_sum, (uint32_t)(off_now_us() - ts), __ATOMIC_RELAXED);
    }
#if defined(XH_HARNESS)
    if (xh_offload_sort_hook) xh_offload_sort_hook(c, 1);
#endif
    X_PUSH32(0x24C2AAu); LIFT_CALL(f_002A0350);
    /* the hand-off: the region's inputs that are not in the packet, and the present as 0x248EE0 will decide it */
    const uint32_t fo = X_M32(E + 4u) - 0x400E0u;
    dpl_offload_ho.renderer = c->r[3];
    dpl_offload_ho.present = X_M8(fo + 0x4010Cu) != 0u && X_M32(fo + 0x40100u) == 0u && X_M32(fo + 0x400FCu) == 1u;
    dpl_offload_ho.packet = (const dpl_rt_packet_t *)0;
    dpl_offload_ho.sort_list = sort_list;
    g_present_handed = 1u;
    if (!dpl_offload_port_handoff(c)) dpl_region_run(c);                   /* no render thread linked: the region inline */
    c->r[0] = X_M32(c->r[3] + 0x402ECu) + 1u;                  /* the frame counter, the original's tail */
    c->r[7] = X_POP32(); c->r[6] = X_POP32(); c->r[5] = X_POP32();
    X_W32(c->r[3] + 0x402ECu) = c->r[0];
    c->r[3] = X_POP32();
    c->r[1] = X_IMG32(0x3F0C34u);
    X_RET(1);
}

/* (the game's instructions are left out here)
 * Called only by 0x248EE0. In a frame whose region was handed off, the region has run it already (or the hand-off's
 * predicate said none): return at once, eax 0. */
void xv_hle_DplPresent(xctx *restrict c)
{
    xctx *const rt = dpl_offload_rt();
    if (g_present_handed && (!rt || c != rt)) {
        g_present_handed = 0u;
        if (!dpl_offload_ho.present) ++dpl_offload_present_drift;        /* the hand-off said no present, 0x248EE0 wants one */
        c->r[0] = 0u;
        X_RET(1);
    }
    xv_hle_DplT0024C330Timed(c);
}

/* (P2 2026-11-10) SNAPSHOT HOST STATE, phase 2: this file's host-side state, for the port's DPLSNAP1 "HOST" chunk (entry
 * "dpl_offload_lod_state", taken with the snapshot, before the frame's publish + prepare) and the harness's replay of that
 * frame's prepare (seeded after dpl_offload_lod_reset): the block pairs, the arena copy's bookkeeping, the gallocs, the UP
 * staging's last slots. u32 words, little-endian:
 *   [0] format (1)  [1] words (24 + 3 x [2])  [2] DPL_UP_MAX (64)
 *   [3] g_arena[0] (the game's block)  [4] g_arena[1] (ours)  [5] g_arena_cap  [6] g_arena_full[0]  [7] g_arena_full[1]
 *   [8] g_arena_full_base  [9] g_arena_hw  [10] g_ask_ok  [11] g_ask_into  [12] g_ask_used  [13] g_ask_slo  [14] g_ask_shi
 *   [15] g_noprep  [16] g_noprep_used  [17] g_list[0]  [18] g_list[1]  [19] g_snap_area  [20] g_snap_area12
 *   [21] g_up_area  [22] g_up_cap  [23] g_up_prev_n  [24 + 3i] g_up_prev[i].lo, .size, .copy  (i < DPL_UP_MAX)
 * dpl_offload_lod_state: the bytes written (4 x [1]), 0 if cap is short. dpl_offload_lod_seed: 1 taken; 0 refused (a format,
 * size or DPL_UP_MAX this build does not know, a count past it); -1..-5 refused, a block mapped() says is not there (the
 * arena pair, the list pair, the view snapshots, views 4-15's, the UP copies; mapped may be NULL). Refused: the state as
 * dpl_offload_lod_reset left it. Not kept: g_rb (the region-start rebase: this frame's prepare writes it), the view-swap
 * test's saves (debugging). */
enum { LOD_STATE_FORMAT = 1u, LOD_STATE_WORDS = 24u + 3u * DPL_UP_MAX };
uint32_t dpl_offload_lod_state(void *out, uint32_t cap)
{
    uint32_t w[LOD_STATE_WORDS];
    if (!out || cap < sizeof w) return 0u;
    __builtin_memset(w, 0, sizeof w);
    w[0] = LOD_STATE_FORMAT; w[1] = LOD_STATE_WORDS; w[2] = DPL_UP_MAX;
    w[3] = g_arena[0]; w[4] = g_arena[1]; w[5] = g_arena_cap; w[6] = g_arena_full[0]; w[7] = g_arena_full[1];
    w[8] = g_arena_full_base; w[9] = g_arena_hw; w[10] = g_ask_ok; w[11] = g_ask_into; w[12] = g_ask_used;
    w[13] = g_ask_slo; w[14] = g_ask_shi; w[15] = g_noprep; w[16] = g_noprep_used; w[17] = g_list[0]; w[18] = g_list[1];
    w[19] = g_snap_area; w[20] = g_snap_area12; w[21] = g_up_area; w[22] = g_up_cap; w[23] = g_up_prev_n;
    for (uint32_t i = 0; i < DPL_UP_MAX; ++i) { w[24u + 3u * i] = g_up_prev[i].lo; w[25u + 3u * i] = g_up_prev[i].size; w[26u + 3u * i] = g_up_prev[i].copy; }
    __builtin_memcpy(out, w, sizeof w);
    return (uint32_t)sizeof w;
}
int dpl_offload_lod_seed(const void *in, uint32_t bytes, int (*mapped)(uint32_t va, uint32_t bytes))
{
    uint32_t w[LOD_STATE_WORDS];
    if (!in || bytes != sizeof w) return 0;
    __builtin_memcpy(w, in, sizeof w);
    if (w[0] != LOD_STATE_FORMAT || w[1] != LOD_STATE_WORDS || w[2] != DPL_UP_MAX || w[23] > DPL_UP_MAX) return 0;
    if (mapped) {                              /* every block the state names, whole */
        if ((w[3] && !mapped(w[3], w[5])) || (w[4] && !mapped(w[4], w[5]))) return -1;
        if ((w[17] && !mapped(w[17], LIST_BYTES + 8u)) || (w[18] && !mapped(w[18], LIST_BYTES + 8u))) return -2;
        if (w[19] && !mapped(w[19], SNAP_BYTES)) return -3;
        if (w[20] && !mapped(w[20], SNAP12_BYTES)) return -4;
        if (w[21] && !mapped(w[21], w[22])) return -5;
    }
    g_arena[0] = w[3]; g_arena[1] = w[4]; g_arena_cap = w[5]; g_arena_full[0] = w[6]; g_arena_full[1] = w[7];
    g_arena_full_base = w[8]; g_arena_hw = w[9]; g_ask_ok = w[10]; g_ask_into = w[11]; g_ask_used = w[12];
    g_ask_slo = w[13]; g_ask_shi = w[14]; g_noprep = w[15]; g_noprep_used = w[16]; g_list[0] = w[17]; g_list[1] = w[18];
    g_snap_area = w[19]; g_snap_area12 = w[20]; g_up_area = w[21]; g_up_cap = w[22]; g_up_prev_n = w[23];
    for (uint32_t i = 0; i < DPL_UP_MAX; ++i) { g_up_prev[i].lo = w[24u + 3u * i]; g_up_prev[i].size = w[25u + 3u * i]; g_up_prev[i].copy = w[26u + 3u * i]; }
    return 1;
}
/* the harness: the lod area's offload state, reset by its test at each case (with the shared part's
 * dpl_offload_reset, which xh.c runs for every case) */
void dpl_offload_lod_reset(void)
{
    g_present_handed = 0u;
    g_list[0] = g_list[1] = g_arena[0] = g_arena[1] = g_arena_cap = 0u; g_snap_area = 0u; g_arena_full[0] = g_arena_full[1] = g_arena_full_base = g_arena_hw = 0u;
    g_ask_ok = g_ask_into = g_ask_used = g_ask_slo = g_ask_shi = 0u;   /* (P2 11-10: the skip's last copy too) */
    g_noprep = g_noprep_used = 0u; dpl_offload_noprep_frames = dpl_offload_noprep_raised = 0u;
    g_snap_area12 = 0u; dpl_offload_snap_fail = 0u;
    g_up_area = g_up_cap = 0u; dpl_offload_up_full = dpl_offload_up_bytes = 0u;
    g_up_prev_n = 0u; dpl_up_row_seen = 0u; __builtin_memset(dpl_up_dirty, 0, UP_DIRTY_BYTES);
    dpl_offload_present_drift = dpl_offload_prepare_fail = 0u;
    dpl_offload_us_sort_rg_sum = dpl_offload_us_sort_c0_sum = dpl_offload_sort_rg_n = 0u;
    g_es_list = g_es_ok = 0u; dpl_offload_us_sort_es_sum = dpl_offload_sort_es_n = dpl_offload_sort_es_refused = dpl_offload_sort_es_taken = 0u;
    dpl_offload_rl_runs = dpl_offload_rl_recs = dpl_offload_rl_odd = 0u;
    g_ec.on = 0u; g_ec_claim = g_ec_done = 0u;
    dpl_offload_ec_bytes = dpl_offload_ec_c0_bytes = dpl_offload_ec_jobs = dpl_offload_ec_used = dpl_offload_ec_dropped = dpl_offload_ec_open = 0u;
    dpl_offload_ec_wait_n = dpl_offload_ec_wait_us = dpl_offload_ec_wait_worst = dpl_offload_ec_chk = dpl_offload_ec_bad = dpl_offload_ec_bad_at = dpl_offload_ec_fixed = 0u;
    g_rb[0].on = g_rb[1].on = 0u; g_rb[0].hs.n = g_rb[1].hs.n = 0u;   /* (P2 11-17 HOLE SKIP: the lists too) */
    dpl_offload_hole_bytes = dpl_offload_hole_n = dpl_offload_hole_preps = dpl_offload_hole_dropped = 0u;
    dpl_arena_nhole = 0u; dpl_arena_hole_base = 0u; dpl_arena_hole_over = 0u;
#if defined(XH_HARNESS)
    for (int s = 0; s < 2; ++s) { free(g_hp[s].save); g_hp[s].save = NULL; g_hp[s].on = 0u; }
    g_hole_prev.n = 0u; g_hole_prev.base = 0u;
    xh_hole_uncovered = xh_hole_poisoned = xh_hole_fixed = 0u;
    xh_hole_env();
#endif
}
