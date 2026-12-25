/* dpl_offload.h - the draw passes on the render thread: the interface between the port (dpl_offload.c,
 * dpl_render_vgl.c) and the decomp's rows (the coordinator's design, decomp/results/drawrun_offload_design.txt
 * and drawrun_offload_part2.txt).
 *
 * The game thread runs the render frame up to and including the sort; then, with dpl_offload_on, the frame
 * driver row calls dpl_offload_handoff instead of the passes, and the render thread runs the moved region
 * (dpl_region_run: the passes, the draw runs, the present) on its own guest context, dpl_rt_ctx, while the
 * game thread goes on with the traversal (the next frame's records and the game update). Rows the region
 * reaches tell the two apart with DPL_ON_RT(c) and read the frame's inputs from dpl_rt_packet.
 *
 * Packet fields that are 0 mean "read the live global" (the synchronous mode fills none of them). The layout
 * is frozen: a change bumps DPL_RT_PACKET_VERSION and is agreed with the decomp side first. */
#ifndef DPL_OFFLOAD_H
#define DPL_OFFLOAD_H
#include <stdint.h>
#include "xv_x86rt.h"

#define DPL_RT_PACKET_VERSION 1
typedef struct {
    uint32_t frame;                              /* the hand-off's sequence number */
    uint32_t list_storage, list_obj, list_count; /* the sorted draw list the region reads (guest addresses / value) */
    uint32_t mgr_9e0;                            /* [0x3E4268] at the hand-off */
    uint32_t view_snap[4];                       /* guest addresses of the 4 view snapshots (0x490 bytes each) */
} dpl_rt_packet_t;

extern xctx *dpl_rt_ctx;                         /* the render thread's guest context; NULL while it does not exist */
extern const dpl_rt_packet_t *dpl_rt_packet;     /* valid while dpl_rt_ctx runs the region */
#define DPL_ON_RT(c) (dpl_rt_ctx && (c) == dpl_rt_ctx)

/* decomp side (weak references here; the rows are in the decomp's files) */
extern uint32_t dpl_offload_on;                  /* the frame driver hands the passes over (the port sets it) */
extern uint32_t dpl_offload_snapbuf;             /* guest block for the view snapshots: 2 slots x 4 x 0x490 */
void dpl_region_run(xctx *c);                    /* the moved region on context c */
void dpl_offload_prepare(xctx *c, dpl_rt_packet_t *p, int slot);   /* game thread, at the hand-off (overlap mode) */
void dpl_offload_publish(xctx *c);               /* game thread, after the region before it has finished */

/* port side */
void dpl_offload_handoff(xctx *c);               /* game thread, from the frame driver after the sort */
uint32_t dpl_offload_galloc(uint32_t bytes, uint32_t align);   /* guest memory for the second buffers */
void dpl_offload_set_mode(int mode);             /* the menu: 0 off, 1 synchronous (test), 2 overlapped */
int dpl_offload_mode(void);                      /* what runs now (falls back to 1 or 0 when parts are missing) */

#endif
