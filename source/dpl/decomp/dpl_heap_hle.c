/* dpl_heap_hle.c - the game heap's entry points as rows, under the port's lock when dpl_heap_lock is set (item c step 2,
 * results/tick_on_snapshot.txt 3d; the tick thread's mode 2 allocates and frees on core 2 while core 0 does too).
 *
 * The heap (0x1DF090 sets it up): operator new / delete 0x3F8B0 / 0x3F8E0 (975 call sites) go through 0x1DF620 (size,
 * (the game's instructions are left out here)
 * reached through them. Their bodies are the lift's own, copied by tools/timed_copy.py (src/dpl_heapcopy_hle.c:
 * xv_hle_DplT001DF620Timed and the others, timed with dpl_heap_split), which call one another as these rows.
 *
 * dpl_heap_lock (exported switch, default 0): 0 = the copies as they are (the lift). 1 = each row takes the port's
 * dpl_heap_enter() / dpl_heap_leave() (a recursive lock; weak: absent = no lock) around the body, and under
 * XV_CTX_XPT runs it on the global page table, so the heap's bookkeeping (block headers, free lists, the pools'
 * links, 0x38FF0C..0x38FFFC) is always the live memory, never a snapshot's shadow. For the tick context in a
 * snapshot (c->xpt != g_xpt), 0x1DF620's clearing of the new block is repeated through the context's own table (its
 * shadow pages hold what the block held before), and every block it frees is recorded for the merge
 * (dpl_heap_freed: the snapshot's merge must not copy the tick's old writes over the allocator's links in it). */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"

int dpl_heap_lock = 0;                       /* the switch (see above); exported, the port's menu */
/* tick mode 2 (ON, src/dpl_ticksched_hle.c) always locks: core 0 and the tick thread both allocate, and the batch's
 * heap work must reach the live heap, not its snapshot (2026-10-21: r238x's first ON batch ran with the lock off and
 * an object both cores held came back reused) */
extern int dpl_tick_mode;
static inline int heap_locked(void) { return dpl_heap_lock || dpl_tick_mode == 2; }
uint32_t dpl_heap_locked_calls;              /* statistics: row calls made under the lock */
void dpl_heap_enter(void) __attribute__((weak));
void dpl_heap_leave(void) __attribute__((weak));

/* the blocks freed by a snapshot's tick context during its batch and not allocated again in it (mode 2): read by
 * dpl_snap_join, cleared by dpl_snap_begin */
enum { DPL_HEAP_FREED_MAX = 4096 };
uint32_t dpl_heap_freed[DPL_HEAP_FREED_MAX], dpl_heap_freed_n, dpl_heap_freed_lost;
/* the blocks a snapshot's tick context allocated during its batch, [start, end) (the end start + 1 where the size is
 * not known: 0x1DF530's pool blocks): the snapshot's learning tells live writes to them apart (dpl_snap_fresh_writes);
 * cleared by dpl_snap_begin */
enum { DPL_HEAP_ALLOCED_MAX = 1024 };
uint32_t dpl_heap_alloced[DPL_HEAP_ALLOCED_MAX][2], dpl_heap_alloced_n, dpl_heap_alloced_lost;
static void heap_alloced(uint32_t a, uint32_t size)
{
    if (!a) return;
    /* a block the batch freed earlier in the batch and now gets again (2026-10-21, r259x: 0x30-byte blocks at 0x38A150..
     * came back with their first 16 bytes zero): its head now holds the new object's first fields, not the allocator's
     * links - out of dpl_heap_freed, so the merge takes the batch's writes there */
    const uint32_t span = size > 16u ? size : 16u;
    for (uint32_t k = 0; k < dpl_heap_freed_n; )
        if (dpl_heap_freed[k] - a < span || a - dpl_heap_freed[k] < 16u) dpl_heap_freed[k] = dpl_heap_freed[--dpl_heap_freed_n];
        else ++k;
    if (dpl_heap_alloced_n >= DPL_HEAP_ALLOCED_MAX) { ++dpl_heap_alloced_lost; return; }
    dpl_heap_alloced[dpl_heap_alloced_n][0] = a; dpl_heap_alloced[dpl_heap_alloced_n++][1] = a + (size ? size : 1u);
}

void xv_hle_DplT001DF620Timed(xctx *c); void xv_hle_DplT001DF110Timed(xctx *c);
void xv_hle_DplT001DF530Timed(xctx *c); void xv_hle_DplT001DF470Timed(xctx *c);
void xv_hle_DplT001DF030Timed(xctx *c);

static inline uint32_t heap_arg(xctx *c, uint32_t k) { return *(const uint32_t *)X_G(c->r[4] + 4u + 4u * k); }

/* the body under the lock, on the global table; returns the table the caller's context had */
static inline const uint32_t *heap_begin(xctx *c)
{
    ++dpl_heap_locked_calls;
    if (dpl_heap_enter) dpl_heap_enter();
#if defined(XV_CTX_XPT)
    const uint32_t *t = c->xpt; c->xpt = (const uint32_t *)g_xpt;
    return t;
#else
    (void)c; return (const uint32_t *)g_xpt;
#endif
}
static inline void heap_end(xctx *c, const uint32_t *t)
{
#if defined(XV_CTX_XPT)
    c->xpt = t;
#else
    (void)c; (void)t;
#endif
    if (dpl_heap_leave) dpl_heap_leave();
}
static inline int heap_snapshot(const uint32_t *t) { return t != (const uint32_t *)g_xpt; }

 
void xv_hle_DplHeapAlloc(xctx *restrict c)
{
    if (!heap_locked()) { xv_hle_DplT001DF620Timed(c); return; }
    const uint32_t size = heap_arg(c, 0);
    const uint32_t *t = heap_begin(c);
    xv_hle_DplT001DF620Timed(c);
    if (heap_snapshot(t)) heap_alloced(c->r[0], size);
    if (heap_snapshot(t) && c->r[0])                      /* the clearing, in the tick's own view too */
        for (uint32_t a = c->r[0], end = c->r[0] + size; a < end; ) {
            const uint32_t n = 0x1000u - (a & 0xFFFu) < end - a ? 0x1000u - (a & 0xFFFu) : end - a;
            memset(g_xram + t[a >> 12] + (a & 0xFFFu), 0, n);
            a += n;
        }
    heap_end(c, t);
}
 
extern volatile int dpl_vehjob_late_open; void dpl_vl_free_guard(xctx *restrict c);   /* (F1's LATE JOIN: nothing the job reads goes while it runs) */
void xv_hle_DplHeapFree(xctx *restrict c)
{
    if (dpl_vehjob_late_open) dpl_vl_free_guard(c);
    if (!heap_locked()) { xv_hle_DplT001DF110Timed(c); return; }
    const uint32_t p = heap_arg(c, 0);
    const uint32_t *t = heap_begin(c);
    if (heap_snapshot(t) && p) {
        if (dpl_heap_freed_n < DPL_HEAP_FREED_MAX) dpl_heap_freed[dpl_heap_freed_n++] = p; else ++dpl_heap_freed_lost;
    }
    xv_hle_DplT001DF110Timed(c);
    heap_end(c, t);
}
 
void xv_hle_DplHeap1DF530(xctx *restrict c)
{
    if (!heap_locked()) { xv_hle_DplT001DF530Timed(c); return; }
    const uint32_t *t = heap_begin(c);
    xv_hle_DplT001DF530Timed(c);
    if (heap_snapshot(t)) heap_alloced(c->r[0], 0u);
    heap_end(c, t);
}
 
void xv_hle_DplHeap1DF470(xctx *restrict c)
{
    if (!heap_locked()) { xv_hle_DplT001DF470Timed(c); return; }
    const uint32_t size = c->r[2], from = c->r[1];  /* (ecx != 0: an existing block resized - not a fresh one) */
    const uint32_t *t = heap_begin(c);
    xv_hle_DplT001DF470Timed(c);
    if (heap_snapshot(t) && !from) heap_alloced(c->r[0], size);
    heap_end(c, t);
}
 
void xv_hle_DplHeap1DF030(xctx *restrict c)
{
    if (!heap_locked()) { xv_hle_DplT001DF030Timed(c); return; }
    const uint32_t p = c->r[1];
    const uint32_t *t = heap_begin(c);
    if (heap_snapshot(t) && p) {
        if (dpl_heap_freed_n < DPL_HEAP_FREED_MAX) dpl_heap_freed[dpl_heap_freed_n++] = p; else ++dpl_heap_freed_lost;
    }
    xv_hle_DplT001DF030Timed(c);
    heap_end(c, t);
}
