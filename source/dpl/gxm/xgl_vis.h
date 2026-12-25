/* xgl_vis.h - gxm78 FLARE TEST: the GPU layer's visibility counts (gxm/vis.inc, inside xgl_core.c) as the renderer's D3D side
 * (gxm/flare.inc, inside dpl_render_vgl.c) sees them. Plain declarations, one definition each: no weak symbol. */
#ifndef XGL_VIS_H
#define XGL_VIS_H
#include <stdint.h>

#define XGL_VIS_IDS 8u                       /* D3D test ids counted (the game uses id 0 only) */
#define XGL_VIS_FULL 6144u                   /* the Xbox count of the whole test quad: 64 x 48 pixels x 2 samples (ADDENDUM_K) */

/* one word an id: (serial << 16) | Xbox pixels (0..XGL_VIS_FULL); serial 1..65535, 0 = never. Writers: the display queue's
 * callback (a count, or 0 for a failed test), the render thread (0, only when the ticket queue is full), core 0 (0, after
 * FL_TIMEOUT_US); all through xgl_vis_publish, which never puts an older serial over a newer one. Reader: core 0 (Get). */
extern uint32_t xgl_vis_out[XGL_VIS_IDS];
void xgl_vis_publish(unsigned id, uint32_t serial, uint32_t pixels, int over_same);   /* over_same 0: only over an older serial (rev 2) */

/* the render thread, from the test's two ring records (flare.inc exec_fl_begin / exec_fl_end) */
void xgl_vis_begin(void);
void xgl_vis_end(unsigned id, uint32_t serial, uint32_t guest_area);

/* inside the GPU layer: xgl_draw.c's game draws, after scene_ready, while a Begin waits for its draw (render thread) */
extern int xgl_vis_pend;
void xgl_vis_apply(uint32_t viewport_area);

/* the recording thread's and core 0's counts (flare.inc writes them, relaxed: ISSUED the recording thread, the rest core 0; printed on the GPU layer's 5 s line, figures only) */
enum { XGL_VC0_READS, XGL_VC0_PENDING, XGL_VC0_TIMEOUT, XGL_VC0_FORCED, XGL_VC0_ISSUED, XGL_VC0_N };
extern uint32_t xgl_vis_c0[XGL_VC0_N];
#endif
