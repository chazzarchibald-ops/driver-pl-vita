/* refbox.inc - gxm89 REFERENCED BOX for BOUNDS DROP (the GPU-backend session, 2026-12-16; coordinator ADD96 BA162 job 2, BA111's rule met:
 * a drop is worth >= 5 us on core 1, R468 S1 BD-TIME). Paper: research/gpu_refbox_1216 (caecc25ac855), section 6.
 * Included by dpl_render_vgl.c right after gxm/vcache2.inc (with gxm/k0memo.inc). Render thread only: resolve_inputs (rb_resolve) and bd_test
 * (rb_retest), both callers (exec_draw, the series short way), each after bd_draw_begin (which latches g_rb_on and clears g_rb_cur).
 *
 * WHAT: bd_test boxes the vertex cache ENTRY (every vertex in [min index, max index]). When a draw's indices name only part of that range,
 * that box can be too big to prove the draw off screen. The REFERENCED box is the box over the vertices the indices actually name: a draw
 * the entry box keeps (inside or not provable) is tested again with it, by the same rule (bounds_drop_test, the same centre / half extents
 * rounding, the same chain and target). Every referenced vertex lies in that box, so a draw it proves empty is empty.
 * GATED: only draws whose entry holds MORE vertices than the draw has indices (n > count), where a smaller box is possible at all.
 * CACHED frame to frame, under {the index list's host address, count, index base}: the box, the entry it was made from (pointer + its
 * contents' generation, vc2_ent.gen: renewed by every conversion into its buffer), the plane, and a COPY of the indices. A cached box is used
 * only when the entry and generation and plane are the same AND the index words are proven equal to the copy:
 *   - by the index scan itself: resolve_inputs' idx_range becomes rb_scan_eq for a draw with a slot (the same min / max, and every 8 indices
 *     compared with the copy in the same loop);
 *   - or, on a gxm88 K0 DRAW MEMO hit (no scan runs), by the memo's trust rule: the slot was last proven or stored in the memo's current
 *     generation (k0g == g_k0m_gen); the memo's generation moves on every one of its drops (k0's words, a frame without memo draws, a
 *     restore, its 64-frame backstop), so while it holds, k0's index words are the ones the slot was proven against. The memo's own
 *     verify (a slot once in 64 frames) runs the scan, so this compare too: a k0 list found changed while the memo vouched for it is a
 *     [fail] and drops the memo (a second backstop for the memo, which itself compares only the range).
 * A miss makes the box (one gathered float4 an index) and stores it with the copy. No memory: the box is still used for this draw.
 * Switch: int dpl_bd_refbox = 0 (menu row REFERENCED BOX, key bdrefbox): 0 off; 1 drop; 2 COUNT (made and tested, never drops: the A/B arm
 * and the price). Read once a draw (bd_draw_begin), only while BOUNDS DROP is on. The 5 s line "  REFERENCED BOX (gxm89 ...". */

int dpl_bd_refbox = 0;

#define RB_SIZE   1024u                      /* slots (the paper: ~212 gated draws a frame, 31-64 KB of copies) */
#define RB_PROBE  4u
typedef struct {
    const void *ix;                          /* the key: the index list's host address, its count, the index base */
    uint32_t cnt, first;
    const vc2_ent *e;                        /* the box's source: the entry, its contents' generation, the plane */
    uint32_t egen;
    uint8_t j, ok;
    uint32_t k0g;                            /* gxm88's generation when the copy was last proven equal (or stored) */
    uint32_t used;                           /* rt_frame() of the last lookup */
    float box[2][4];
    uint16_t *copy;                          /* the indices the box was made from */
    uint32_t cap;
} rb_slot;
static rb_slot *g_rb;
static uint8_t g_rb_on;                      /* dpl_bd_refbox as THIS draw read it (bd_draw_begin; 0 when BOUNDS DROP is off) */
static rb_slot *g_rb_cur;                    /* this draw's slot (rb_resolve -> rb_retest), or NULL */
static uint8_t g_rb_eq;                      /* its index words proven equal to the copy this draw */
enum { RB_LOOKUP, RB_FOUND, RB_EQ, RB_MEMO, RB_GATED, RB_HIT, RB_MADE, RB_DROP, RB_WOULD, RB_IDX, RB_EVICT, RB_NOMEM, RB_K0FAIL, RB_N };
static unsigned g_rb_n[RB_N];
static uint64_t g_rb_bytes;                  /* bytes of index copies held */

static rb_slot *rb_find(const void *ix, uint32_t cnt, uint32_t first, int make)
{
    if (!g_rb) {
        if (!make) return NULL;
        if (!(g_rb = (rb_slot *)calloc(RB_SIZE, sizeof *g_rb))) { g_rb_n[RB_NOMEM]++; return NULL; }
    }
    const unsigned home = ((uint32_t)(uintptr_t)ix * 2654435761u ^ cnt * 40503u ^ first * 97u) & (RB_SIZE - 1u);
    rb_slot *victim = NULL;
    for (unsigned q = 0; q < RB_PROBE; ++q) {
        rb_slot *c = &g_rb[(home + q) & (RB_SIZE - 1u)];
        if (c->ok && c->ix == ix && c->cnt == cnt && c->first == first) return c;
        if (!victim || (victim->ok && (!c->ok || c->used < victim->used))) victim = c;
    }
    if (!make) return NULL;
    if (victim->ok) g_rb_n[RB_EVICT]++;
    victim->ok = 0; victim->ix = ix; victim->cnt = cnt; victim->first = first; victim->e = NULL;
    return victim;
}

/* idx_range with the copy compared in the same pass: 1 = every index equal to copy[] */
static int rb_scan_eq(const uint16_t *ix, const uint16_t *copy, uint32_t cnt, uint16_t *lo_out, uint16_t *top_out)
{
    uint16_t lo = 0xFFFF, top = 0, df = 0;
    uint32_t i = 0;
    if (cnt >= 8) {
        uint16x8_t mn = vdupq_n_u16(0xFFFF), mx = vdupq_n_u16(0), d8 = vdupq_n_u16(0);
        for (; i + 8 <= cnt; i += 8) {
            const uint16x8_t v = vld1q_u16(ix + i), c = vld1q_u16(copy + i);
            mn = vminq_u16(mn, v); mx = vmaxq_u16(mx, v); d8 = vorrq_u16(d8, veorq_u16(v, c));
        }
        uint16x4_t a = vmin_u16(vget_low_u16(mn), vget_high_u16(mn)), b = vmax_u16(vget_low_u16(mx), vget_high_u16(mx));
        uint16x4_t o = vorr_u16(vget_low_u16(d8), vget_high_u16(d8));
        a = vpmin_u16(a, a); a = vpmin_u16(a, a);
        b = vpmax_u16(b, b); b = vpmax_u16(b, b);
        o = vpmax_u16(o, o); o = vpmax_u16(o, o);    /* any nonzero lane -> nonzero */
        lo = vget_lane_u16(a, 0); top = vget_lane_u16(b, 0); df = vget_lane_u16(o, 0);
    }
    for (; i < cnt; ++i) { if (ix[i] > top) top = ix[i]; if (ix[i] < lo) lo = ix[i]; df |= (uint16_t)(ix[i] ^ copy[i]); }
    *lo_out = lo; *top_out = top;
    return df == 0;
}

/* resolve_inputs, an indexed draw, refbox on: the index range (unless the memo gave it: memo_hit), and this draw's slot and proof */
static void rb_resolve(const uint16_t *ix, uint32_t cnt, uint32_t first, int memo_hit, uint16_t *lo, uint16_t *top)
{
    rb_slot *const s = cnt ? rb_find(ix, cnt, first, 0) : NULL;
    g_rb_n[RB_LOOKUP]++;
    g_rb_cur = s; g_rb_eq = 0;
    if (s) { s->used = rt_frame(); g_rb_n[RB_FOUND]++; }
    if (memo_hit) {                          /* gxm88: no scan; the memo's generation stands for the compare */
        if (s && s->k0g == g_k0m_gen) { g_rb_eq = 1; g_rb_n[RB_MEMO]++; }
        return;
    }
    if (!s) { idx_range(ix, cnt, lo, top); return; }
    g_rb_eq = (uint8_t)rb_scan_eq(ix, s->copy, cnt, lo, top);
    if (g_rb_eq) { s->k0g = g_k0m_gen; g_rb_n[RB_EQ]++; }
    else if (dpl_k0memo && g_k0m_cur && s->ok && s->k0g == g_k0m_gen) {   /* a k0 memo draw (its verify or fill): the memo vouched for
                                                                            * these words since the copy was proven, and they changed */
        if (g_k0m_fails++ < 16)
            RLOG("[fail] K0 DRAW MEMO (gxm88), seen by the REFERENCED BOX (gxm89): a k0 index list changed under the memo (%u indices, base %u); "
                 "the memo is dropped\n", cnt, first);
        k0m_drop(K0C_D_VERIFY);
        g_rb_n[RB_K0FAIL]++;
    }
}

/* bd_test, a draw the entry's box kept: 1..5 = the plane the referenced box is wholly outside of, 0 = kept (or not gated) */
static int rb_retest(const rdraw_t *d, const rattr_t *pa, const vc2_ent *e, unsigned j, const float a[3][4], const float ab[3][4], const float ext[4])
{
    const uint32_t cnt = (uint32_t)d->n;
    if (!d->indexed || !cnt || cnt >= e->n) return 0;   /* the gate: only a range bigger than the index list can shrink */
    g_rb_n[RB_GATED]++;
    const uint16_t *ix = d->lidx == 1 ? (const uint16_t *)d->idx : (const uint16_t *)((const uint8_t *)d + d->qidx_off);
    rb_slot *s = g_rb_cur;
    float box[2][4];
    if (s && g_rb_eq && s->ok && s->e == e && s->egen == e->gen && s->j == j) {
        memcpy(box, s->box, sizeof box); g_rb_n[RB_HIT]++;
    } else {
        const float *p = (const float *)pa->ptr;          /* indices count from `first`: ptr already points at vertex 0 */
        float32x4_t lo4 = vld1q_f32(p + 4u * ix[0]), hi4 = lo4;
        for (uint32_t i = 1; i < cnt; ++i) { const float32x4_t x = vld1q_f32(p + 4u * ix[i]); lo4 = vminq_f32(lo4, x); hi4 = vmaxq_f32(hi4, x); }
        vst1q_f32(box[0], lo4); vst1q_f32(box[1], hi4);
        g_rb_n[RB_MADE]++; g_rb_n[RB_IDX] += cnt;
        if (!s) s = rb_find(ix, cnt, d->first, 1);
        if (s) {
            if (s->cap < cnt) {
                uint16_t *c = (uint16_t *)realloc(s->copy, (size_t)cnt * 2u);
                if (!c) { g_rb_n[RB_NOMEM]++; s->ok = 0; s = NULL; }
                else { g_rb_bytes += (uint64_t)(cnt - s->cap) * 2u; s->copy = c; s->cap = cnt; }
            }
            if (s) {
                memcpy(s->copy, ix, (size_t)cnt * 2u);
                memcpy(s->box, box, sizeof box);
                s->e = e; s->egen = e->gen; s->j = (uint8_t)j; s->k0g = g_k0m_gen; s->used = rt_frame(); s->ok = 1;
            }
        }
    }
    const float c[4] = { (box[0][0] + box[1][0]) * 0.5f, (box[0][1] + box[1][1]) * 0.5f, (box[0][2] + box[1][2]) * 0.5f, (box[0][3] + box[1][3]) * 0.5f };
    float h[4];                              /* as bd_test: the half extents rounded up past the box */
    for (unsigned k = 0; k < 4; ++k) { const float u = box[1][k] - c[k], l = c[k] - box[0][k]; h[k] = (u > l ? u : l) * 1.0000002f; }
    const int r = bounds_drop_test(c, h, a, ab, ext);
    if (r) g_rb_n[g_rb_on == 1 ? RB_DROP : RB_WOULD]++;
    return r;
}

static void rb_report(double fr)             /* the BOUNDS DROP block, every 5 s */
{
    unsigned any = 0;
    for (unsigned i = 0; i < RB_N; ++i) any |= g_rb_n[i];
    if (fr <= 0 || (!dpl_bd_refbox && !any)) return;
    const unsigned *c = g_rb_n;
    RLOG("  REFERENCED BOX (gxm89, %s): gated %.1f draws a frame (kept by the entry's box, more vertices than indices): %s %.1f; boxes from "
         "the cache %.1f, made %.1f (%.0f indices a frame); index lists looked up %.1f, with a slot %.1f, proven by the scan %.1f, by the K0 "
         "memo %.1f (k0 lists found changed under the memo %u); slots evicted %u; index copies %u KB%s\n", dpl_bd_refbox == 1 ? "drop" : dpl_bd_refbox == 2 ? "COUNT" : "off",
         c[RB_GATED] / fr, dpl_bd_refbox == 1 ? "dropped" : "would drop", (c[RB_DROP] + c[RB_WOULD]) / fr, c[RB_HIT] / fr, c[RB_MADE] / fr,
         c[RB_IDX] / fr, c[RB_LOOKUP] / fr, c[RB_FOUND] / fr, c[RB_EQ] / fr, c[RB_MEMO] / fr, c[RB_K0FAIL], c[RB_EVICT], (unsigned)(g_rb_bytes >> 10),
         c[RB_NOMEM] ? " [fail] no memory for some slots or copies (their boxes made every time)" : "");
    if (dpl_bd_refbox && !dpl_bounds_drop) RLOG("  [fail] REFERENCED BOX is %d but BOUNDS DROP is off: nothing is tested\n", dpl_bd_refbox);
    memset(g_rb_n, 0, sizeof g_rb_n);
}
