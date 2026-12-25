/* gxm78 FLARE TEST (GPU-26, research/gpu_flare_1214): GXM visibility counts for the game's D3D visibility test (the sun / moon
 * glow: 0x2651B0 issues Begin / one 4-vertex quad at depth 0.9999 / End(0); 0x265160 reads it; 0x25B180 makes the glow quads'
 * alpha from it). The D3D side - the switch dpl_flare_test, the two ring records, the reads - is gxm/flare.inc in the renderer.
 * Included by xgl_core.c (after g_scene_open). Every word here is the render thread's unless the table below says otherwise.
 *
 * HOW. While ARMED (a test record came within VIS_IDLE frames) every scene gets a slice of its own: 4 GPU cores x VIS_STRIDE
 *   bytes, zeroed and given to sceGxmSetVisibilityBuffer right before sceGxmBeginScene (outside a scene, as GXM asks). The test's
 *   Begin record only marks it pending (xgl_vis_begin); the next game draw, after its scene_ready (so the scissor pass's mask
 *   quad and a clear are never counted), takes the scene's next index (0..VIS_IDX-1) and enables the front + back test, op
 *   INCREMENT (xgl_vis_apply, from xgl_draw.c). The End record disables it and queues a ticket for the display queue: the slice,
 *   the index, the scene that owns the slice, the guest viewport's area, the draw's viewport area, the frame. The display queue's
 *   callback for that frame (or a later one) runs only after the frame's rendering is done; scenes finish in the order they
 *   were kicked, so the test's scene is done too: it sums the 4 cores' counters, scales them to the Xbox (2 samples a pixel,
 *   the guest viewport, ADDENDUM_K), clamps at XGL_VIS_FULL and publishes (xgl_vis_publish).
 * NEVER A FLASH. Every way a test can go wrong publishes 0 = the picture before gxm78 (the glow off), with a [fail] line:
 *   VF_NODRAW   no game draw between Begin and End (the quad dropped or skipped: BOUNDS DROP, ring full, an offscreen target ...)
 *   VF_SCENE    the scene changed between the draw and End
 *   VF_NOBUF    the scene had no slice (a failed sceGxmSetVisibilityBuffer)          VF_ALLOC  no buffer memory at all
 *   VF_NOIDX    more than VIS_IDX tests in one scene                                  VF_QFULL  VIS_TICKETS tests not yet shown
 *   VF_BEGIN2   a Begin record while a test is open (its End never came)             VF_ENDONLY an End record without its Begin
 *   VF_FRAME    a frame ended (swap) inside a test                                    VF_REUSED the slice was given to a newer scene
 *   VF_AREA     the draw's viewport area was 0                                        before the count was read
 *   VF_WARM (no [fail]): the first test after arming whose draw is in a scene begun before the arming (no slice): 0, once a time.
 *   A frame that is never shown leaves its ticket queued: core 0 reads 0 after FL_TIMEOUT_US (flare.inc) with its own [fail].
 * REV 2 (12-14, the Port's review AQ6 - every thread held at every gap, tests/rig78.c): (1) a slice is reused only when the
 *   frame that used it last has had its display callback (g_vis_done), so neither the GPU nor the callback can still touch it;
 *   a scene that finds its slice busy gets none (its tests read 0, VF_BUSY). The owner is stored before the slice is zeroed,
 *   and the callback reads the counters between two owner checks with an acquire fence. (2) core 0's timeout puts its 0 only
 *   over an OLDER serial, never over the same test's count published in the gap.
 * DECIDING WORDS (ADD40). Render thread only: g_vis_t, g_vis_sc, g_vis_armed, g_vis_idle, xgl_vis_pend, g_vis_scene_seq, the
 *   queue's head index and contents as written. Across threads (all decide a GAME value, the count; none decides what is drawn
 *   or recorded):
 *     g_vis_q[] + g_vis_qh   render thread writes (head with release)       display queue thread reads: which tickets to finish
 *     g_vis_qt               display queue thread writes (release)          render thread reads: room for a ticket (else 0 at once)
 *     g_vis_owner[]          render thread writes at each scene begin        display queue thread: count kept or VF_REUSED (0)
 *     g_vis_done             display queue thread, after a callback's reads  render thread: may a slice be reused (else the
 *                            (release)                                       scene gets no slice: a COUNT, never a pixel)
 *     the slices' counters   the GPU                                         display queue thread, after the frame's callback
 *     xgl_vis_out[]          display queue thread; render thread (QFULL);    core 0 (flare.inc's read)
 *                            core 0 (timeout) - via xgl_vis_publish's CAS
 *   The frame a callback stands for is copied into the display queue's own callback data (disp_cb_t.frame), not a shared word.
 *   No profiler or 5 s counter steers anything: the g_vis_n* / xgl_vis_c0 counts are only printed (vis_report). */
#include "xgl_vis.h"

#define VIS_SLICES 64u                       /* scenes in flight at most before a slice is reused: ~3 frames x ~6 scenes in use */
#define VIS_STRIDE 64u                       /* bytes a GPU core (16 indices; 64-byte aligned) */
#define VIS_SLICE (4u * VIS_STRIDE)          /* the SGX543MP4's 4 cores */
#define VIS_IDX 4u                           /* tests a scene */
#define VIS_TICKETS 16u
#define VIS_IDLE 600u                        /* frames without a test record: disarmed (no slices; the switch is OFF or the game stopped testing) */
#define VIS_BYTES (5u * 4096u)               /* VIS_SLICES + 1 (the dump slice, given to the context at a disarm) slices, in 4 KB pages */
_Static_assert((VIS_SLICES + 1u) * VIS_SLICE <= VIS_BYTES, "vis: the slices fit");
enum { VF_OK, VF_NODRAW, VF_SCENE, VF_NOBUF, VF_ALLOC, VF_NOIDX, VF_QFULL, VF_BEGIN2, VF_ENDONLY, VF_FRAME, VF_REUSED, VF_AREA, VF_WARM, VF_BUSY, VF_N };
static const char *const k_vf_why[VF_N] = {
    "counted", "no game draw between Begin and End (the quad dropped or skipped)", "the scene changed inside the test",
    "its scene had no visibility buffer", "no visibility buffer memory", "more than 4 tests in one scene", "16 tests not yet shown",
    "a Begin while a test is open (its End never came)", "an End without its Begin", "the frame ended inside the test",
    "its slice went to a newer scene before the count was read", "the draw's viewport area was 0", "the first test after arming (no slice yet)",
    "every slice still in flight (more than 64 scenes since the last shown frame)" };

uint32_t xgl_vis_out[XGL_VIS_IDS];
uint32_t xgl_vis_c0[XGL_VC0_N];
int xgl_vis_pend;                            /* render thread: a Begin record waits for its draw (xgl_draw.c tests it after scene_ready) */
static SceUID g_vis_uid = -1;
static uint32_t *g_vis_mem;                  /* the slices, then the dump slice (USER_RW_UNCACHE, mapped for the GPU) */
static int g_vis_state;                      /* 0 not tried, 1 ready, -1 failed (stays: one [fail], every test VF_ALLOC) */
static int g_vis_armed, g_vis_dump_owed;
static uint32_t g_vis_idle, g_vis_scene_seq;
static uint32_t g_vis_owner[VIS_SLICES];
static uint32_t g_vis_slice_frame[VIS_SLICES];   /* render thread: the frame that used the slice last */
static uint32_t g_vis_done;                  /* display queue thread (release): 1 + the last frame whose callback has read its tickets */
static struct { uint32_t seq, slice; uint8_t buf, tests, busy; } g_vis_sc;   /* the scene being recorded into */
static struct { uint8_t on, applied, idx, warm, busy; uint32_t seq, slice, varea; } g_vis_t;   /* applied: 0 not yet, 1 on, 2 no slice, 3 no index */
typedef struct { uint32_t id, serial, slice, owner, idx, garea, varea, frame, why; } vis_ticket_t;
static vis_ticket_t g_vis_q[VIS_TICKETS];
static uint32_t g_vis_qh, g_vis_qt;
static uint32_t g_vis_nr[VF_N], g_vis_nd[VF_N];   /* figures only: by reason, [r] render thread, [d] display queue thread */
static uint32_t g_vis_last, g_vis_max;       /* display queue thread: the last count published, the largest (figures only) */
static uint32_t g_vis_frame0;                /* vis_report's */

static void vis_say(unsigned why, unsigned id, uint32_t serial, uint32_t n)
{   /* the first 4 of a reason, then one in 256: a test is at most one every 5 frames, a reason that repeats stays visible */
    if (n <= 4u || !(n & 255u))
        XFAIL("FLARE TEST (gxm78): test %u serial %u read as 0 (the glow stays off): %s (%u so far)\n", id, serial, k_vf_why[why], n);
}
void xgl_vis_publish(unsigned id, uint32_t serial, uint32_t pixels, int over_same)
{
    if (id >= XGL_VIS_IDS || !serial) return;
    const uint32_t w = (serial & 0xFFFFu) << 16 | (pixels > XGL_VIS_FULL ? XGL_VIS_FULL : pixels);
    uint32_t cur = __atomic_load_n(&xgl_vis_out[id], __ATOMIC_ACQUIRE);
    do {   /* never an older serial over a newer one (serials step by 1 and wrap at 16 bits, never 0) */
        if ((cur >> 16) && (int16_t)(uint16_t)((cur >> 16) - (serial & 0xFFFFu)) > (over_same ? 0 : -1)) return;   /* rev 2 */
    } while (!__atomic_compare_exchange_n(&xgl_vis_out[id], &cur, w, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
}
static int vis_alloc(void)
{
    g_vis_state = -1;
    void *p = NULL;
    const SceUID u = sceKernelAllocMemBlock("xgl_vis", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, VIS_BYTES, NULL);
    if (u < 0) { XFAIL("FLARE TEST (gxm78): no visibility buffer (memblock 0x%08X): every test reads 0, the glow stays off\n", (unsigned)u); return 0; }
    int r = sceKernelGetMemBlockBase(u, &p);
    if (r >= 0 && p) r = sceGxmMapMemory(p, VIS_BYTES, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (r < 0 || !p) {
        sceKernelFreeMemBlock(u);
        XFAIL("FLARE TEST (gxm78): visibility buffer not mapped (0x%08X): every test reads 0, the glow stays off\n", (unsigned)r);
        return 0;
    }
    memset(p, 0, VIS_BYTES);
    g_vis_uid = u; g_vis_mem = (uint32_t *)p; g_vis_state = 1;
    XLOG("FLARE TEST (gxm78): visibility buffer %u KB: %u slices of %u B (4 cores x %u B), one a scene while tests come\n",
         VIS_BYTES / 1024u, VIS_SLICES, VIS_SLICE, VIS_STRIDE);
    return 1;
}
/* xgl_scene: right before sceGxmBeginScene */
static void vis_scene_begin(void)
{
    g_vis_scene_seq++;
    g_vis_sc.seq = g_vis_scene_seq; g_vis_sc.buf = 0; g_vis_sc.tests = 0; g_vis_sc.busy = 0;
    if (!g_vis_armed) {
        if (g_vis_dump_owed) {   /* disarmed: the context's last slice is handed back; later scenes write (if at all) into the dump slice */
            g_vis_dump_owed = 0;
            if (g_vis_mem) sceGxmSetVisibilityBuffer(gxm_context, g_vis_mem + VIS_SLICES * (VIS_SLICE / 4u), VIS_STRIDE);
        }
        return;
    }
    if (g_vis_state != 1) return;
    const uint32_t s = g_vis_scene_seq % VIS_SLICES;
    uint32_t *p = g_vis_mem + s * (VIS_SLICE / 4u);
    /* rev 2: reused only after the callback of the frame that used it last has read it (then the GPU is done with it too) */
    if (g_vis_owner[s] && (int32_t)(g_vis_slice_frame[s] - __atomic_load_n(&g_vis_done, __ATOMIC_ACQUIRE)) >= 0) { g_vis_sc.busy = 1; return; }
    __atomic_store_n(&g_vis_owner[s], g_vis_scene_seq, __ATOMIC_RELAXED);   /* rev 2: the owner first, then the zeros */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_vis_slice_frame[s] = g_xframe;
    for (unsigned i = 0; i < VIS_SLICE / 4u; ++i) __atomic_store_n(&p[i], 0u, __ATOMIC_RELAXED);
    const int r = sceGxmSetVisibilityBuffer(gxm_context, p, VIS_STRIDE);
    if (r < 0) { XONCE("FLARE TEST (gxm78): sceGxmSetVisibilityBuffer 0x%08X: tests in such scenes read 0\n", (unsigned)r); return; }
    g_vis_sc.slice = s; g_vis_sc.buf = 1;
}
static void vis_test_off(void)
{
    sceGxmSetFrontVisibilityTestEnable(gxm_context, SCE_GXM_VISIBILITY_TEST_DISABLED);
    sceGxmSetBackVisibilityTestEnable(gxm_context, SCE_GXM_VISIBILITY_TEST_DISABLED);
}
/* xgl_scene: after a successful sceGxmBeginScene - no test is on at a scene's start, whatever the context kept */
static void vis_scene_started(void) { if (g_vis_armed) vis_test_off(); }
static void vis_ticket(unsigned id, uint32_t serial, unsigned why, uint32_t garea)
{
    const uint32_t h = g_vis_qh;
    if (h - __atomic_load_n(&g_vis_qt, __ATOMIC_ACQUIRE) >= VIS_TICKETS) {
        const uint32_t n = __atomic_add_fetch(&g_vis_nr[VF_QFULL], 1u, __ATOMIC_RELAXED);
        vis_say(VF_QFULL, id, serial, n);
        xgl_vis_publish(id, serial, 0u, 1);
        return;
    }
    vis_ticket_t *k = &g_vis_q[h % VIS_TICKETS];
    k->id = id; k->serial = serial; k->why = why; k->frame = g_xframe;
    k->slice = g_vis_t.slice; k->owner = g_vis_t.seq; k->idx = g_vis_t.idx; k->varea = g_vis_t.varea; k->garea = garea;
    __atomic_store_n(&g_vis_qh, h + 1u, __ATOMIC_RELEASE);
}
void xgl_vis_begin(void)
{
    g_vis_idle = 0;
    if (g_vis_t.on) {   /* the open test's End never came: its state off; its serial (if one was ever issued) is the End's business */
        const uint32_t n = __atomic_add_fetch(&g_vis_nr[VF_BEGIN2], 1u, __ATOMIC_RELAXED);
        vis_say(VF_BEGIN2, 0u, 0u, n);
        if (g_vis_t.applied == 1 && g_scene_open) vis_test_off();
    }
    int warm = 0;
    if (!g_vis_armed) {
        g_vis_armed = 1; g_vis_dump_owed = 0; warm = 1;
        if (g_vis_state == 0) vis_alloc();
    }
    memset(&g_vis_t, 0, sizeof g_vis_t);
    g_vis_t.on = 1; g_vis_t.warm = (uint8_t)warm;
    xgl_vis_pend = 1;
}
/* xgl_draw.c, a game draw after its scene_ready (xgl_vis_pend set): the test on for this draw and any after it until End */
void xgl_vis_apply(uint32_t varea)
{
    xgl_vis_pend = 0;
    if (!g_vis_t.on || g_vis_t.applied) return;
    g_vis_t.seq = g_vis_sc.seq; g_vis_t.slice = g_vis_sc.slice; g_vis_t.varea = varea; g_vis_t.busy = g_vis_sc.busy;
    if (!g_scene_open || !g_vis_sc.buf) { g_vis_t.applied = 2; return; }   /* warm: a scene begun before the arming has no slice */
    if (g_vis_sc.tests >= VIS_IDX) { g_vis_t.applied = 3; return; }
    g_vis_t.idx = g_vis_sc.tests++;
    sceGxmSetFrontVisibilityTestIndex(gxm_context, g_vis_t.idx);
    sceGxmSetBackVisibilityTestIndex(gxm_context, g_vis_t.idx);
    sceGxmSetFrontVisibilityTestOp(gxm_context, SCE_GXM_VISIBILITY_TEST_OP_INCREMENT);
    sceGxmSetBackVisibilityTestOp(gxm_context, SCE_GXM_VISIBILITY_TEST_OP_INCREMENT);
    sceGxmSetFrontVisibilityTestEnable(gxm_context, SCE_GXM_VISIBILITY_TEST_ENABLED);
    sceGxmSetBackVisibilityTestEnable(gxm_context, SCE_GXM_VISIBILITY_TEST_ENABLED);
    g_vis_t.applied = 1;
}
void xgl_vis_end(unsigned id, uint32_t serial, uint32_t guest_area)
{
    unsigned why = VF_OK;
    xgl_vis_pend = 0;
    if (!g_vis_t.on) why = VF_ENDONLY;
    else if (!g_vis_t.applied) why = VF_NODRAW;
    else if (g_vis_t.applied == 2) why = g_vis_t.warm ? VF_WARM : g_vis_state < 0 ? VF_ALLOC : g_vis_t.busy ? VF_BUSY : VF_NOBUF;
    else if (g_vis_t.applied == 3) why = VF_NOIDX;
    else {
        if (g_scene_open) vis_test_off();
        if (!g_scene_open || g_vis_sc.seq != g_vis_t.seq) why = VF_SCENE;
        else if (!g_vis_t.varea) why = VF_AREA;
    }
    if (why != VF_OK) {
        const uint32_t n = __atomic_add_fetch(&g_vis_nr[why], 1u, __ATOMIC_RELAXED);
        if (why == VF_WARM) { if (n == 1u) XLOG("FLARE TEST (gxm78): armed; the first test reads 0 (its scene began before), the next ones count\n"); }
        else vis_say(why, id, serial, n);
    }
    /* every outcome goes through the queue, so the display queue publishes in order (a failure never overtakes an older count) */
    vis_ticket(id, serial, why, guest_area);
    memset(&g_vis_t, 0, sizeof g_vis_t);
}
/* vglSwapBuffers, before the display queue entry */
static void vis_swap(void)
{
    if (g_vis_t.on) {
        const uint32_t n = __atomic_add_fetch(&g_vis_nr[VF_FRAME], 1u, __ATOMIC_RELAXED);
        vis_say(VF_FRAME, 0u, 0u, n);
        memset(&g_vis_t, 0, sizeof g_vis_t);
        xgl_vis_pend = 0;   /* the scene is ended already (xgl_scene_end); vis_scene_started turns the test off in the next */
    }
    if (g_vis_armed && ++g_vis_idle > VIS_IDLE) {
        g_vis_armed = 0; g_vis_dump_owed = 1;
        XLOG("FLARE TEST (gxm78): no test for %u frames: disarmed (no visibility slices until the next test)\n", VIS_IDLE);
    }
}
/* the display queue thread (display_cb): every ticket of a frame up to `frame` - that frame's rendering is done */
static void vis_complete(uint32_t frame)
{
    uint32_t t = g_vis_qt;
    const uint32_t h = __atomic_load_n(&g_vis_qh, __ATOMIC_ACQUIRE);
    while (t != h) {
        const vis_ticket_t *k = &g_vis_q[t % VIS_TICKETS];
        if ((int32_t)(k->frame - frame) > 0) break;
        uint32_t px = 0u;
        unsigned why = k->why;
        if (why == VF_OK) {
            const uint32_t *p = g_vis_mem + k->slice * (VIS_SLICE / 4u) + k->idx;
            uint64_t raw = 0u;
            if (__atomic_load_n(&g_vis_owner[k->slice], __ATOMIC_ACQUIRE) != k->owner) why = VF_REUSED;
            else {
                for (unsigned c = 0; c < 4u; ++c) raw += __atomic_load_n(&p[c * (VIS_STRIDE / 4u)], __ATOMIC_RELAXED);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);   /* rev 2: the counters before the second owner check */
                if (__atomic_load_n(&g_vis_owner[k->slice], __ATOMIC_RELAXED) != k->owner) why = VF_REUSED;   /* reused while read */
            }
            if (why == VF_OK) {
                const uint64_t v = raw * (uint64_t)k->garea * 2u / k->varea;
                px = v > XGL_VIS_FULL ? XGL_VIS_FULL : (uint32_t)v;
                __atomic_store_n(&g_vis_last, px, __ATOMIC_RELAXED);
                if (px > __atomic_load_n(&g_vis_max, __ATOMIC_RELAXED)) __atomic_store_n(&g_vis_max, px, __ATOMIC_RELAXED);
                __atomic_add_fetch(&g_vis_nd[VF_OK], 1u, __ATOMIC_RELAXED);
            } else vis_say(why, k->id, k->serial, __atomic_add_fetch(&g_vis_nd[why], 1u, __ATOMIC_RELAXED));
        }
        xgl_vis_publish(k->id, k->serial, px, 1);
        t++;
        __atomic_store_n(&g_vis_qt, t, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_vis_done, frame + 1u, __ATOMIC_RELEASE);   /* rev 2: this frame's slices are read: they may be reused */
}
/* the 5 s line (sc_report, render thread): figures only, and only while tests come or come late */
static void vis_report(void)
{
    const unsigned fr = g_xframe - g_vis_frame0;
    g_vis_frame0 = g_xframe;
    uint32_t r[VF_N], d[VF_N], c0[XGL_VC0_N], any = 0, fails = 0;
    for (unsigned i = 0; i < VF_N; ++i) {
        r[i] = __atomic_exchange_n(&g_vis_nr[i], 0u, __ATOMIC_RELAXED); d[i] = __atomic_exchange_n(&g_vis_nd[i], 0u, __ATOMIC_RELAXED);
        any |= r[i] | d[i];
        if (i != VF_OK && i != VF_WARM) fails += r[i] + d[i];
    }
    for (unsigned i = 0; i < XGL_VC0_N; ++i) { c0[i] = __atomic_exchange_n(&xgl_vis_c0[i], 0u, __ATOMIC_RELAXED); any |= c0[i]; }
    if (!any || !fr) return;
    const uint32_t mx = __atomic_exchange_n(&g_vis_max, 0u, __ATOMIC_RELAXED);
    XLOG("FLARE TEST (gxm78, %u frames): tests %u issued, %u counted (last %u, largest %u of %u), %u read as 0 by a failure (%u warm-up); "
         "reads %u, %u of them not ready yet, %u timed out, %u forced FULL; %s\n", fr, c0[XGL_VC0_ISSUED], d[VF_OK],
         __atomic_load_n(&g_vis_last, __ATOMIC_RELAXED), mx, XGL_VIS_FULL, fails, r[VF_WARM], c0[XGL_VC0_READS], c0[XGL_VC0_PENDING],
         c0[XGL_VC0_TIMEOUT], c0[XGL_VC0_FORCED], g_vis_armed ? "armed" : "not armed");
}
