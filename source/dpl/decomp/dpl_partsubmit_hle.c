/* dpl_partsubmit_hle.c - a particle builder's geometry build 0x252B00 as a row; in tick mode 2 the batch's builds are
 * queued and replayed on core 0 at the join (results/tick_partsubmit.txt), as DplMeshSubmit does for the mesh streams.
 *
 * 0x252B00 (the particle builder's vtbl +0x38 / +0x3C, vtable 0x2F8F88; thiscall ecx = the builder; stack: desc;
 * (the game's instructions are left out here)
 *   desc: +0 the emitter's ring slot, +4 the particle count n, +8 the key (its low 16 bits index the format's block
 *   table - the block's base vertex, 0x26C7A0; the build masks them off for the stream write, so the stream is
 *   always 0), +0xC the particles (n records of 0x68 bytes, read up to 0x68 when [V+0x10] is 1 and up to 0x5C when
 *   it is 0); the callers pass one record on their stack, rebuilt in place for every particle: the tick's 0x131A50
 *   (ebp-0x80) and 0x132440 (ebp-0x78, an effect start's ring clear: zeroed records into every slot; dev-tools,
 *   results/tick_particles_defer.txt);
 *   block = 0x24CEA0(n * [V+0xC] * 0x38, 1): the arena's free space at base + used (0x3E5080 / 0x3E5088 - the used
 *     offset is NOT advanced), the arena locked (0x3E5094 = 1: other allocations fail meanwhile);
 *   0x26C6F0(V; desc, block): the particles' vertices into the block ([V+0xC] = 4 or 2 vertices of 0x38 bytes each);
 *   0x26C7A0 / 0x2636C0 -> 0x26A910(B; {vertices, block, key & ~0xFFFF}, the first vertex): the stream's count
 *     B+0x1C += vertices (stream 0), and the vertices from the block into the builder's buffer at the slot
 *     ([V's block base for the key] + slot * [V+0xC]) * [B+0x22C] (0x26C86C -> 0x255390); in the
 *     arena mode ([B+0x23C] == 9) through a second free-space block first;
 *   0x24CF00: the arena unlocked. The caller does not use eax.
 * So a build appends to a stream (no build replaces another) and leaves nothing in the arena: the free space is its
 * scratch. The tick builds (0x132EE6 -> 0x131A50 -> 0x131370 fills the record, vita_2: 2 builds a frame) before the
 * frame does (0x128920's 0x1299FB: 42 on vita_2) and the frame draws them.
 * In mode 2 the batch's build used the arena's free space and lock while the frame allocates in the same arena (the
 * model's conflicts at the used offset 0x3E5088's page and in the free space). So on the tick context during a snapshot
 * batch (c->xpt != g_xpt) the row copies the descriptor and its n particle records and queues the build;
 * dpl_part_replay(c), called by the scheduler on core 0 after the join and the merge, before the frame (beside
 * dpl_mesh_replay), makes the queued builds in order - the records back on core 0's stack, the build exact - where
 * the original makes them (the ticks run before the frame). A build the queue cannot hold (more than PS_RECS records
 * or the queue full) runs in the batch as before and is counted (dpl_part_inline / dpl_part_full), and in the
 * scheduler's dpl_tick_inline_builds (src/dpl_ticksched_hle.c): a change there is a miss, so that batch and the next
 * stay serial (an inline build builds into the frame's arena: with the batch overlapping the frame it would race).
 * PS_MAX 1024 (recchain 17: r255x's busy scenes passed 128 a batch, 14 inline of 1960).
 * The build reads stale stack below its caller's esp: 0x26C0B0 builds the 0x38-byte vertex template on its stack
 * and leaves some of its bytes unwritten (+0..3, +6..7, +0xE..0xF, ...), and 0x26C360 copies the template into the
 * vertices - so the original's vertices carry whatever the caller's earlier calls left there. The queue keeps the
 * PS_DEAD bytes below the caller's esp with each build and the replay puts them back below its own (hand-off 9b;
 * the coordinator's SCHED=5 model found it: 128 buffer dwords on vita_2). PS_DEAD covers the deepest stale byte the
 * build reads (results/tick_partsubmit.txt, PartDepth252B00: E-0x78 on every case of vita_2..5) with a margin:
 * 0x100 (recchain 17; it was 0x400), gated by PartQueuePoison252B00 (the replay over a poisoned stack). */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

void xv_hle_DplPartBuild(xctx *c);              /* src/dpl_partbuild_hle.c: 0x252B00 exact (tools/ssa.py) */

#ifndef PS_DEAD_BYTES
#define PS_DEAD_BYTES 0x100u
#endif
enum { PS_MAX = 1024u, PS_RECS = 4u, PS_REC = 0x68u, PS_DEAD = PS_DEAD_BYTES };
#if defined(DPL_PART_MUT)                       /* the harness's self-test copy: the main copy's */
extern uint32_t dpl_part_calls, dpl_part_calls_snap, dpl_part_queued, dpl_part_replayed, dpl_part_inline, dpl_part_full;
extern int dpl_part_force_queue;
#else
uint32_t dpl_part_calls, dpl_part_calls_snap;   /* statistics: row calls; of them on a snapshot context */
uint32_t dpl_part_queued, dpl_part_replayed, dpl_part_inline, dpl_part_full;   /* statistics */
#if defined(XH_HARNESS)
int dpl_part_force_queue;                       /* harness only: queue as on a snapshot context (the queue's own test) */
#endif
#endif
static struct { uint32_t builder, ret, desc[3], n, bytes; uint8_t rec[PS_RECS * PS_REC]; uint8_t dead[PS_DEAD + 1u]; } g_ps[PS_MAX];
static uint32_t g_psn;

/* the bytes of one particle record for the builder's vertex format (0: a format 0x26C6F0 makes no vertices for) */
static uint32_t part_rec_bytes(DPL_BASES_PARAMS, uint32_t builder)
{
    DPL_BASES_USED();
    const uint32_t V = X_M32(builder + 0x2Cu + 0x3D8u);
    if (!V) return 0;
    const uint32_t mode = X_M32(V + 0x10u);
    return mode == 1u ? 0x68u : mode == 0u ? 0x5Cu : 0u;
}

void xv_hle_DplPartSubmit(xctx *restrict c)
{
    ++dpl_part_calls;
    int snap = 0;
#if defined(XV_CTX_XPT)
    snap = c->xpt != (const uint32_t *)g_xpt;                       /* the tick context, in a snapshot batch */
#endif
#if defined(XH_HARNESS)
    snap |= dpl_part_force_queue;
#endif
    if (snap) {
        ++dpl_part_calls_snap;
        DPL_LOCAL_BASES(c);
        const uint32_t E = c->r[4], builder = c->r[1], d = DPL_SM32(E + 4u), n = X_M32(d + 4u);
        const uint32_t per = part_rec_bytes(DPL_BASES, builder);
        if (n <= PS_RECS && g_psn < PS_MAX) {
            const uint32_t k = g_psn++, bytes = n * per, rec = X_M32(d + 0xCu);
            g_ps[k].builder = builder; g_ps[k].ret = DPL_SM32(E); g_ps[k].n = n; g_ps[k].bytes = bytes;
            g_ps[k].desc[0] = X_M32(d); g_ps[k].desc[1] = n; g_ps[k].desc[2] = X_M32(d + 8u);
            for (uint32_t o = 0; o < bytes; ++o) g_ps[k].rec[o] = X_M8(rec + o);
            for (uint32_t o = 0; o < PS_DEAD; ++o) g_ps[k].dead[o] = X_M8(E - PS_DEAD + o);   /* the stale stack */
            ++dpl_part_queued;
            c->r[0] = 1u; c->r[4] = E + 8u;                          
            return;
        }
        if (g_psn >= PS_MAX) ++dpl_part_full;
        ++dpl_part_inline;
        { extern uint32_t dpl_tick_inline_builds; ++dpl_tick_inline_builds; }   /* (src/dpl_ticksched_hle.c: a miss) */
    }
    xv_hle_DplPartBuild(c);
}

/* core 0, after the join and the merge, before the frame: the queued builds, in order. Each one's records and
 * descriptor go below the stack pointer (where the caller's frame held them), then the build runs on them, with the
 * caller's return address and, below it, the dead stack the caller left. */
void dpl_part_replay(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t sp = c->r[4];
    const uint32_t rec = (sp - 0x800u) & ~0xFu, desc = rec - 0x20u;
    for (uint32_t k = 0; k < g_psn; ++k) {
        for (uint32_t o = 0; o < g_ps[k].bytes; ++o) X_W8(rec + o) = g_ps[k].rec[o];
        X_W32(desc) = g_ps[k].desc[0]; X_W32(desc + 4u) = g_ps[k].desc[1]; X_W32(desc + 8u) = g_ps[k].desc[2];
        X_W32(desc + 0xCu) = rec;
        c->r[4] = desc - 0x40u;
        X_PUSH32(desc);
        X_PUSH32(g_ps[k].ret);                                     /* the caller's return address, as it called */
        for (uint32_t o = 0; o < PS_DEAD; ++o) X_W8(c->r[4] - PS_DEAD + o) = g_ps[k].dead[o];   /* its dead stack */
        c->r[1] = g_ps[k].builder;
        xv_hle_DplPartBuild(c);                                    /* ret 4: esp back at desc - 0x40 */
        ++dpl_part_replayed;
    }
    g_psn = 0;
    c->r[4] = sp;
}
