/* gxm78 FLARE TEST (GPU-26, ADD95 AZ15; research/gpu_flare_1214): the game's D3D visibility test, i.e. the sun / moon glow.
 * The game: 0x2651B0 (the draw passes) issues Begin / one 4-vertex quad at depth 0.9999 (only open sky passes) / End(0), at most
 * once in 5 frames and only after the last test's result came; 0x265160 (core 0) reads it with GetVisibilityTestResult each
 * frame and keeps its last count while the result is not ready; 0x25B180 makes every glow quad's alpha = byte x count / 4608 x 0.5.
 * Before gxm78 the eboot ran xd3d.c's weak stubs: "done, 0 pixels" for every read, so the glow was at alpha 0 since the first build.
 * Included by dpl_render_vgl.c after rq_begin / rq_commit; the strong (and the only) xd3d_r_visibility_begin / _end / _result:
 * xd3d.c declares them for DPL and defines no stub (no weak / strong pair).
 * Switch dpl_flare_test (exported, = 1 ON = the menu default since 12-15 (the user, ADD96 BA40), menu FLARE TEST; NOT EXACT: the picture changes when ON):
 *   0 OFF    as before: nothing recorded, every read "done, 0 pixels" (the stubs' answer, word for word)
 *   1 ON     Begin and End become two ring records around the quad; the render thread counts the quad's samples with a GXM
 *            visibility test, the display queue's callback publishes the count in Xbox units (gxm/vis.inc, xgl_core.c). A read
 *            before then is "not ready" (D3DERR_TESTINCOMPLETE) AT ONCE: the game keeps its last count; xd3d.c's Get never waits.
 *            A count that never comes is read as 0 after FL_TIMEOUT_US, with a [fail] line.
 *   2 FULL   check only: every read "done, XGL_VIS_FULL" at once, nothing recorded - the glow as under a clear sky, even
 *            behind buildings (to see the quads at all)
 * Read once a test at its Begin (the recording thread: the region thread or the game thread) and kept to its End; read by
 * core 0 at each Get. Every failure reads 0 = the picture before gxm78: the glow can go off, never flash on.
 * DECIDING WORDS (ADD40), this file's:
 *   dpl_flare_test   the menu writes            the recording thread at Begin (record or not); core 0 at Get (which answer)
 *   g_fl_open/_area  the recording thread only
 *   g_fl_issued[]    the recording thread (rel.) core 0 at Get: the serial whose count is asked for (a GAME value)
 *   g_fl_t[]         the recording thread       core 0 at Get: the timeout (a GAME value)
 *   xgl_vis_out[]    see gxm/vis.inc            core 0 at Get                                                              */
#include "xgl_vis.h"                             /* beside this file (dpl/gxm/) */
#define FL_INCOMPLETE 0x88760828u                /* D3DERR_TESTINCOMPLETE: the game's `jl` keeps its last count */
#define FL_TIMEOUT_US 500000u                    /* a count not published by then is read as 0 (15+ frames; a shown frame takes ~2) */
int dpl_flare_test = 1;                         /* default GPU (the user 12-15, ADD96 BA40) = the FLARE TEST row's default */
static uint8_t g_fl_open;                        /* 0 no test open, else 1 + the mode at its Begin */
static uint32_t g_fl_area;
static uint32_t g_fl_issued[XGL_VIS_IDS], g_fl_t[XGL_VIS_IDS];
static uint32_t g_fl_nsay[4];
enum { FLS_ENDONLY, FLS_ID, FLS_BEGIN2, FLS_TIMEOUT };   /* the [fail] lines' own counts (core 0 / the recording thread) */
static void fl_say(unsigned k, const char *what, unsigned id)
{
    const uint32_t n = ++g_fl_nsay[k];
    if (n <= 4u || !(n & 255u)) RLOG("[fail] FLARE TEST (gxm78): %s (id %u; %u so far)\n", what, id, n);
}
static void exec_fl_begin(uint8_t *pl) { (void)pl; xgl_vis_begin(); }
typedef struct { uint32_t id, serial, area; } rflend_t;
static void exec_fl_end(uint8_t *pl) { const rflend_t *e = (const rflend_t *)pl; xgl_vis_end(e->id, e->serial, e->area); }
void xd3d_r_visibility_begin(uint32_t w, uint32_t h)
{
    if (g_fl_open) fl_say(FLS_BEGIN2, "a Begin while a test is open (recorded): the first one is dropped, nothing was issued for it", 0u);
    const int v = g_on ? dpl_flare_test : 0;
    const int mode = v == 1 || v == 2 ? v : 0;
    g_fl_open = (uint8_t)(1 + mode);
    if (mode != 1) return;
    g_fl_area = w && h && w <= 4096u && h <= 4096u ? w * h : 640u * 480u;   /* the guest viewport (640 x 480 in the game) */
    (void)rq_begin(0);
    rq_commit(exec_fl_begin);
}
uint32_t xd3d_r_visibility_end(uint32_t id)
{
    const unsigned open = g_fl_open;
    g_fl_open = 0;
    if (!open) { fl_say(FLS_ENDONLY, "an End without its Begin (recorded): nothing issued", id); return 0; }
    if (open != 2) return 0;                     /* OFF / FULL: nothing issued, the reads answer by themselves */
    if (id >= XGL_VIS_IDS) { fl_say(FLS_ID, "a test id of 8 or more: not counted, its reads say done, 0", id); return 0; }
    uint32_t s = (g_fl_issued[id] + 1u) & 0xFFFFu;
    if (!s) s = 1u;
    __atomic_store_n(&g_fl_t[id], (uint32_t)sceKernelGetProcessTimeWide(), __ATOMIC_RELAXED);
    __atomic_store_n(&g_fl_issued[id], s, __ATOMIC_RELEASE);
    __atomic_add_fetch(&xgl_vis_c0[XGL_VC0_ISSUED], 1u, __ATOMIC_RELAXED);
    rflend_t *e = (rflend_t *)rq_begin(sizeof *e);
    e->id = id; e->serial = s; e->area = g_fl_area;
    rq_commit(exec_fl_end);
    return 0;
}
uint32_t xd3d_r_visibility_result(uint32_t id, uint32_t *pixels)
{
    const int mode = dpl_flare_test;
    *pixels = 0u;
    if (mode == 2) { __atomic_add_fetch(&xgl_vis_c0[XGL_VC0_FORCED], 1u, __ATOMIC_RELAXED); *pixels = XGL_VIS_FULL; return 0; }
    if (mode != 1 || id >= XGL_VIS_IDS) return 0;
    const uint32_t s = __atomic_load_n(&g_fl_issued[id], __ATOMIC_ACQUIRE);
    if (!s) return 0;                            /* nothing issued while ON: the old answer */
    __atomic_add_fetch(&xgl_vis_c0[XGL_VC0_READS], 1u, __ATOMIC_RELAXED);
    const uint32_t w = __atomic_load_n(&xgl_vis_out[id], __ATOMIC_ACQUIRE);
    if ((w >> 16) == s) { *pixels = w & 0xFFFFu; return 0; }
    const uint32_t now = (uint32_t)sceKernelGetProcessTimeWide(), t = __atomic_load_n(&g_fl_t[id], __ATOMIC_RELAXED);
    if (now - t < FL_TIMEOUT_US) { __atomic_add_fetch(&xgl_vis_c0[XGL_VC0_PENDING], 1u, __ATOMIC_RELAXED); return FL_INCOMPLETE; }
    xgl_vis_publish(id, s, 0u, 0);               /* rev 2: only over an older serial, never over this test's count; a late count may still replace it */
    __atomic_add_fetch(&xgl_vis_c0[XGL_VC0_TIMEOUT], 1u, __ATOMIC_RELAXED);
    const uint32_t n = ++g_fl_nsay[FLS_TIMEOUT];   /* core 0 only */
    if (n <= 4u || !(n & 255u))
        RLOG("[fail] FLARE TEST (gxm78): test %u serial %u: no count after %u ms (its frame never shown?): read as 0, the glow stays off\n",
             id, s, FL_TIMEOUT_US / 1000u);
    const uint32_t w2 = __atomic_load_n(&xgl_vis_out[id], __ATOMIC_ACQUIRE);
    if ((w2 >> 16) == s) *pixels = w2 & 0xFFFFu;
    return 0;
}
