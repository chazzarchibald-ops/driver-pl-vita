/* dpl_img_live.h - our C's image accesses (X_IMG8 / 16 / 32) in XV_CTX_XPT builds: the port's image_live pages through the
 * context's page table, like the lift's X_LM / X_LW (2026-10-21; results/tick_on_imglive.txt).
 *
 * X_IMG* is the flat image path (g_img_base + address, constant addresses): no page table. The lift reaches the
 * profile's image_live_pages through the table instead (X_LM / X_LW, --ctx-xpt), so that tick mode 2's snapshot can map
 * them to its shadows on the batch's context. Our rows, typed units and timed copies were written before that and kept
 * X_IMG: in a batch they read and wrote those pages LIVE while the lift went to the shadow - r264x: the record at
 * 0x3965E0 (src/dpl_ticksplit_hle.c's X_IMG32 stores; the lift's through T) was put back by the merge every second
 * batch, the world's geometry went and a batch never ended. Here X_IMG* takes the table (X_GW: the context's - T on the
 * batch's, the global one on core 0 - stamped as a write in the checked builds, so the learning sees it) for a page in
 * dpl_img_live_bits, the flat path otherwise. The bits are the port's own list, set by dpl_snap_set_img_live
 * (src/dpl_snap_hle.c; before that the built-in nine), so they cannot disagree with the lift.
 * Include it after the last definition of X_IMG* in a file (dpl_guest.h does at its end; a timed copy right after its
 * prelude's); it may come more than once. Other builds: nothing changes. */
#if defined(XV_CTX_XPT)
#include <stdint.h>
extern uint32_t dpl_img_live_bits[64];       /* bit p: guest page p (0x000..0x7FF) is image_live */
extern uint8_t *g_img_base;
#undef DPL_IMG_LIVE
#undef DPL_IMG_P
#define DPL_IMG_LIVE(a) ((dpl_img_live_bits[((uint32_t)(a) >> 17) & 63u] >> (((uint32_t)(a) >> 12) & 31u)) & 1u)
#define DPL_IMG_P(a)    (DPL_IMG_LIVE(a) ? (uint8_t *)X_GW(a) : g_img_base + (uint32_t)(a))
#undef X_IMG8
#undef X_IMG16
#undef X_IMG32
#define X_IMG8(a)  (*(uint8_t *)DPL_IMG_P(a))
#define X_IMG16(a) (*(xu16_u  *)DPL_IMG_P(a))
#define X_IMG32(a) (*(xu32_u  *)DPL_IMG_P(a))
#endif
