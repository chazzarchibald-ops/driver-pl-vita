/* recside.inc - the record side's cuts on the recording thread (the GPU-backend session; included by dpl_render_vgl.c
 * after its ring). The recording thread is the draw-pass region (core 2 since r288).
 *
 * 1. Combiner constants (gxm4). A draw record is ~2.2 KB of ring (rdraw_t 1,660 bytes, the vertex constants changed,
 *    288 bytes of combiner constants, the indices). The combiner constants (psc, 18 float4) rarely change between
 *    draws (g010, busy street: ~70 of ~1,190 records a frame bring a new block): a record whose block equals the last
 *    one recorded says so (psc_mode 2) instead of copying it; the render thread keeps the last block it was given and
 *    puts it back in place before the draw runs.
 *    psc_mode: 0 none recorded (the program has no psc), 1 copied (new), 2 the same as the last copied.
 *    Switch: int dpl_psc_dedup = 1 (0: always copied, as before).
 * 2. Exact cuts (gxm7), from r292's VM profiler (the region thread's real pcs inside xd3d_r_draw, 2026-10-22):
 *    - palette_for: a P8 stage's palette checked against a cached copy with NEON (same_1k) instead of hashed with
 *      tex_hash over its 1 KB on every bind (~7% of xd3d_r_draw). Exact where the 32-bit hash was not.
 *    - state_capture: the viewport's four lroundf calls inline (round_half_away; ~4%), and the depth-clip window taken
 *      from the head's zclip_pre instead of worked out again (zclip_window was ~3%).
 *    - setup_attributes / tex_request: the VAF entries and a texture header read through one translated pointer
 *      (guest_span) instead of a page-table lookup a word (the VAF reads were ~40% of setup_attributes).
 *    - (gxm9) the combiner-constant dedup's compare (288 bytes a draw) with NEON (same_16n) instead of memcmp: r293's
 *      call chains put ~550 memcmp samples under xd3d_r_draw, ~0.7% of the region thread (~1 ms a frame).
 *    Same bytes in every record. Switch: int dpl_rec_fast = 1 (0: the old code, for the A/B). rtrig recfast=.
 * 3. The render thread's wake: rq_commit signals it every dpl_rq_wake_every records (dpl_render_vgl.c, next to the
 *    ring; 128 since gxm7, 32 before). sceKernelSignalSema was ~5% of xd3d_r_draw (~20 us a call on the device); the
 *    render thread also wakes every 2 ms by itself and at every present. rtrig rqwake=.
 * Measured on g019 (2026-10-22, busy street, standing still, profiler off, region us a draw): cuts on 71.8 / 72.6 /
 * 72.6, off 73.4 (~1.1 us a draw, ~1.3 ms a frame at 1,200 draws); wake every 128 72.0 against 72.6 (~0.7 ms a frame).
 * 4. The vertex inputs on the render thread (B1, M2_record_side.txt): with dpl_rec_late on, a deferred float4 draw whose
 *    program is chosen on the render thread records only the VAF pointer, the program's inputs, the streams' Data
 *    words and strides and the current attribute registers (rec_late_capture); exec_draw makes its attribute records
 *    (late_attributes, dpl_render_vgl.c) before setup_on_rt - setup_attributes off the recording thread (r292: ~550
 *    samples, ~1.9% of the region). Read later than before: only the VAF entries (the vertex declaration's table).
 *    g025/g026 (2026-10-23): the region ~1.5 us a draw less (66.3 / 66.8 off, 64.7 / 65.5 on), the render thread
 *    +2.8 ms a frame; verify (2) on 561,673 draws while driving: 0 different.
 *    Switch: int dpl_rec_late = 1 (0: off, as before; 2: verify - recorded as before, the late ones built aside on the render
 *    thread and compared field by field, [fail] lines for a difference). rtrig reclate=.
 * 5. LATE INDICES (gxm45, #8b of the research plan): an indexed draw (not a quad list, not a user-pointer draw, not merged,
 *    inputs deferred) records the guest index pointer instead of copying count * 2 bytes into the record; the render thread
 *    reads them there: resolve_inputs' index range and the GXM direct executor's copy into frame memory (dpl_gxd.inc,
 *    idx_copy), which it did from the record's copy before. Read later than before: the index buffer (the same window as
 *    the vertex data resolve_inputs already reads late).
 *    Switch: int dpl_rec_lidx = 1 (0: off, as before; 1: on, the default from R453; 2: verify - copied at the call as before, and the guest's
 *    indices compared with that copy on the render thread, [fail] lines for a difference). rtrig reclidx=.
 * (A ring prefetch was tried too, g009: the producer's 72 preloads a draw cost ~8 us on the A9 - removed. A state
 *  memo and a smaller ring span, g015: no measurable change - not kept.) */
#include <arm_neon.h>
int dpl_psc_dedup = 1;
int dpl_rec_fast = 1;
int dpl_rec_late = 1;
static unsigned g_psc_new, g_psc_same, g_rec_late, g_rec_late_bad, g_rec_late_checked, g_rec_late_mism;
int dpl_rec_lidx = 1;                         /* item 5 (gxm45): the menu row's default (ON from R453: B6, R452-OFF 11-21) */
static unsigned g_lidx_late, g_lidx_checked, g_lidx_diff;   /* late (recording thread, per 5 s); verify (render thread, so far) */
static uint64_t g_lidx_bytes;

/* the producer's last combiner block as recorded (updated at the commit of a record that carried one) */
static float g_psc_last[18][4];
static int g_psc_last_ok;
/* the render thread's: what psc_mode 2 puts back */
static float g_psc_rt[18][4];

/* n bytes the same, n a multiple of 16 (NEON, no early exit: these blocks are nearly always equal) */
static int same_16n(const uint8_t *a, const uint8_t *b, unsigned n)
{
    uint8x16_t acc = vdupq_n_u8(0);
    unsigned i = 0;
    for (; i + 64u <= n; i += 64u) {
        acc = vorrq_u8(acc, veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
        acc = vorrq_u8(acc, veorq_u8(vld1q_u8(a + i + 16u), vld1q_u8(b + i + 16u)));
        acc = vorrq_u8(acc, veorq_u8(vld1q_u8(a + i + 32u), vld1q_u8(b + i + 32u)));
        acc = vorrq_u8(acc, veorq_u8(vld1q_u8(a + i + 48u), vld1q_u8(b + i + 48u)));
    }
    for (; i < n; i += 16u) acc = vorrq_u8(acc, veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
    const uint64x2_t q = vreinterpretq_u64_u8(acc);
    return (vgetq_lane_u64(q, 0) | vgetq_lane_u64(q, 1)) == 0;
}
/* 1 KB the same (a P8 palette against its cached copy) */
static int same_1k(const uint8_t *a, const uint8_t *b) { return same_16n(a, b, 1024u); }
/* lroundf (half away from zero) for |x| < 2^23, where x - trunc(x) is exact: the viewport's pixels */
static inline int round_half_away(float x)
{
    const float t = (float)(int)x, d = x - t;
    return (int)t + (d >= 0.5f) - (d <= -0.5f);
}

static void mg_report(double fr);             /* gxm/merge.inc (included later) */
static void vc2_report(double fr);            /* gxm/vcache2.inc (included later; gxm17) */
static void cache_pages_report(double fr);    /* gxm/vcache2.inc (gxm19) */
static void rs_report(double fr)
{
    mg_report(fr);
    vc2_report(fr);
    cache_pages_report(fr);
    if (fr <= 0 || (!g_psc_new && !g_psc_same)) return;
    RLOG("  records: combiner blocks %.1f copied, %.1f the same as the last a frame (psc dedup %s); exact cuts %s, "
         "render thread woken every %d records; inputs made on the render thread %.1f a frame (late %s)\n", g_psc_new / fr,
         g_psc_same / fr, dpl_psc_dedup ? "on" : "off", dpl_rec_fast ? "on" : "off", dpl_rq_wake_every, g_rec_late / fr,
         dpl_rec_late == 2 ? "verify" : dpl_rec_late ? "on" : "off");
    if (g_rec_late_checked) RLOG("  records: late inputs verified on %u draws, %u differed (so far)\n", g_rec_late_checked, g_rec_late_mism);
    if (dpl_rec_lidx || g_lidx_late)   /* item 5 (gxm45) */
        RLOG("  records: LATE INDICES %s: %.1f draws a frame read their indices on the render thread (%.1f KB a frame not copied)\n",
             dpl_rec_lidx == 2 ? "verify" : dpl_rec_lidx ? "on" : "off", g_lidx_late / fr, (double)g_lidx_bytes / 1024.0 / fr);
    if (g_lidx_checked) RLOG("  records: late indices verified on %u draws, %u differed (so far)\n", g_lidx_checked, g_lidx_diff);
    g_psc_new = g_psc_same = g_rec_late = 0;
    g_lidx_late = 0; g_lidx_bytes = 0;
}
