/* merge.inc - draw merging on the recording thread (the GPU-backend session; included by dpl_render_vgl.c just before
 * xd3d_r_draw). The coordinator's DRAW MERGING track (decomp/results/plan_drawmerge_doless.txt; recchain's screen
 * decomp/results/recchain_drawmerge_screen.txt, 2026-10-26): of ~961 draws a frame in the draw passes, ~87 follow a draw
 * with the same state and the same constants - user-pointer quads of 0x24AA2F's DRV265400 (~38 a frame), indexed
 * strips of one vertex buffer in DR266DD0 (~27) and ~22 more. Such a draw joins the record before it: the same
 * triangles in the same order with the same state, so the same pixels. Its own record (~20 us of the recording thread,
 * xd3d_r_draw's split of 2026-10-25) is not made, and the render thread draws once.
 *
 * Merge (1): a draw record that could take more stays open in the ring (held: reserved, not committed). The next draw
 * joins it when everything its record would hold equals the held one's but the geometry: the vertex source and
 * program key, the pixel shader, the constants (the rows changed since equal to what the held record left; the
 * combiner block), xd3d_state's geometry block (streams, strides, index base, textures, palettes, fog colour) and its
 * render-state block (cull ... texture factor: depth, blend, stencil, viewport, clip planes, VAF), the deferred render
 * states the record reads (fog, alpha test), each texture's header words and sampler states and its palette copy, the
 * bound streams' Data words and the input registers. Only records whose inputs are made on the render thread (late,
 * setup_rt, constants by rows) take part. The geometry is appended:
 *  - user-pointer quad / triangle lists (not indexed): their vertices after the held ones, quads with their rewritten
 *    indices numbered on;
 *  - indexed lists, quads and strips (indices copied into the record): the indices; strips joined by degenerate
 *    triangles - the last index, the first, and the first once more when the strip so far has an odd length, so the
 *    next one keeps its winding (triangles with a repeated vertex draw no pixels).
 * The held record is committed by the next ring record of any kind (rq_begin), by rq_drain, or when a draw does not
 * join it (that draw's rq_begin).
 *
 * Verify (2): every draw is recorded as without merging (the picture is the unmerged one); beside it the merge is made
 * in a side buffer, and each group of two or more draws goes to the render thread as whole copies (every constant,
 * their own combiner block): the original records and the merged one. After the frame's swap the render thread draws
 * the originals into one framebuffer and the merged record into another, both cleared alike (colour 0, depth 1, the
 * stencil to the first draw's reference), reads both back and compares the pixels. A difference is a [fail] line with
 * the first pixel that differs; the 5 s line counts the groups checked, the pixels drawn, the groups that differed.
 * Any record function can be checked this way (instanced draws later). At most one user-pointer group and one indexed
 * group a frame.
 *
 * Switch: int dpl_draw_merge = 0 (1 on, 2 verify, 3 on for indexed joins only, 4 on for user-pointer joins only).
 * rtrig merge=.
 *
 * gxm16 (2026-10-29, r357: the HUD disappeared with DRAW MERGE ON, back with OFF, no [fail]; VERIFY's 256 sampled
 * groups were equal):
 *  - Verify checks EVERY join, not a sample: the joining draw's own record (made anyway in verify) against the group's
 *    first record, field by field (program key, the input capture, textures, state, fog / alpha test, the constants,
 *    the combiner block), and the geometry the join appended against the draw's own (vertices and indices). A
 *    difference: "[fail] draw merge check: ... differs in <field>"; the 5 s line counts the joins checked. The pixel
 *    groups stay a sample.
 *  - Only the thread that holds a record joins it: while the draw passes run on their own thread, another thread's
 *    draw neither joins nor holds (a join used to skip rq_begin's wait for the region).
 *  - A switch change commits a held ring record first (1 -> 2 could join a verify draw into the ring's record).
 *  - A list joins only whole primitives: user-pointer quads / triangles and indexed lists / quads whose vertex or
 *    index counts are whole quads / triangles on both sides.
 *  - 3 / 4 take one class at a time, to find the one that breaks the HUD.
 *
 * gxm27 (2026-11-12, R430: the HUD gone with DRAW MERGE ON and ~5 fps lost; OFF fixed both):
 *  - The cause of both: an indexed join's vertex range. The render thread converts one range a record, from its lowest
 *    to its highest index (resolve_inputs). Strips of one vertex buffer that sit far apart in it made a merged record
 *    whose range held every vertex between them: one stream of ~2.4 MB a frame that the vertex cache had no memory for,
 *    so it was converted every frame (68 ms) into the render thread's repack ring (4 MB a frame). The ring was full by the
 *    time the HUD drew; the HUD's user-pointer vertices always go there, so its draws were dropped ("inputs could not
 *    be made"). (Not checked: why the minimap's two arrows remained; they did not need the ring that late.)
 *  - Now an indexed draw joins only when the merged range is no bigger than its own range plus the held one's
 *    (+ MG_GAP vertices): a merged record never converts more than the draws would have alone. The held range is
 *    found when a draw first tries to join it (the NEON scan), not for every held record. The 5 s line counts
 *    the joins refused this way ("vertex range").
 *  - Verify's check no longer compares vsc_delta: the group's first record is a whole copy (mg_whole, vsc_delta 0 by
 *    design) and every record has it 1, so every join "differed" there and nothing after it was checked. */
#include <malloc.h>
int dpl_draw_merge = 0;

#define MG_G0 offsetof(xd3d_state_t, vs_handle)
#define MG_G1 offsetof(xd3d_state_t, vsc)
#define MG_R0 offsetof(xd3d_state_t, cull)
#define MG_R1 (offsetof(xd3d_state_t, texture_factor) + sizeof(uint32_t))
#define MG_MAX_END (256u << 10)      /* a merged record's payload at most */
#define MG_MAX_GROUP 16u             /* verify: draws in a group at most */
#define MG_GAP 32u                   /* gxm27: vertices a merged indexed range may hold beyond the two ranges it joins */
static void idx_range(const uint16_t *ix, uint32_t cnt, uint16_t *lo_out, uint16_t *top_out);   /* gxm/vcache2.inc */
static struct {
    rdraw_t *d;                      /* the record a draw may join (= g_mg_open): the ring's held one (mode 1) or g_mg_side */
    uint8_t ring, prim, up;
    uint32_t res;                    /* mode 1: the ring bytes reserved for it (rq_begin's g_rq_res) */
    uint32_t end, up_bytes;          /* its payload's end, its user-pointer vertex bytes */
    uint32_t at_raw, fog_rs[5];      /* xd3d_alpha_test(), render states 0x5C..0x60, as its record read them */
    uint16_t ilo, itop;              /* gxm27: an indexed record's index range (lowest, highest), once irange */
    uint8_t irange;
    uint8_t sg[MG_G1 - MG_G0], sr[MG_R1 - MG_R0];
} g_mg;
static float g_vsc_last[192][4];     /* the vertex constants as the records so far leave them (merging on) */
static int g_mg_mode = 0;            /* dpl_draw_merge as last seen by xd3d_r_draw (0..4; 2 verify, else on) */
static int g_mg_cls = 3;             /* the classes that join: 1 user-pointer, 2 indexed */
static struct { uint32_t ix, up, v0, pre; } g_mg_ck;   /* where mg_append put the last draw's geometry (verify's check) */
static unsigned g_mc_n, g_mc_bad, g_mc_tot, g_mc_tot_bad;   /* verify: joins checked / differed (5 s, so far) */
static unsigned g_mg_n_up, g_mg_n_idx, g_mg_n_room, g_mg_n_rec;   /* since the 5 s line: joined (user-pointer, indexed), no room, records */
static unsigned g_mg_n_far;          /* gxm27: indexed joins refused for the vertex range they would add */
/* verify: the group being made - the merged record (g_mg_side) and the originals' whole copies (g_mg_orig: entries of a
 * 16-byte head [bytes] and the record) */
static uint8_t *g_mg_side, *g_mg_orig;
static uint32_t g_mg_side_cap, g_mg_orig_cap, g_mg_orig_used, g_mg_norig;
static unsigned g_mg_vg_frame, g_mg_vg_sent[2];
static int g_mg_join_open;           /* verify: a draw joined the side group and has not reached mg_commit (dropped since?) */
static unsigned g_vf_groups, g_vf_draws, g_vf_bad, g_vf_skipped, g_vf_tot_groups, g_vf_tot_bad;
static double g_vf_drawn;

static void se_flush(void);          /* gxm69 (gxm/series.inc) */
static void mg_flush(void)           /* the held record committed (rq_begin, rq_drain); verify: the group stops taking draws */
{
    if (g_mg_open && !g_mg.d) { se_flush(); return; }   /* gxm69: what is held is a series' first record (never both: series.inc) */
    if (!g_mg.d) return;
    if (g_mg.ring) { g_rq_res = g_mg.res; rq_commit(exec_draw); }
    g_mg.d = NULL; g_mg_open = NULL;
}

/* the record can take more draws: inputs made on the render thread, constants by rows, a geometry kind that appends */
static int mg_kind(const rdraw_t *d, uint32_t prim, int indexed)
{
    if (d->late != 1 || !d->setup_rt || !d->defer || d->vchk_off || !d->vsc_delta) return 0;
    if (xd3d_state.up_draw) return !indexed && d->up_off && (prim == 5u || prim == 8u);
    return indexed && d->dkind == 2 && !d->up_off && (prim == 5u || prim == 6u || prim == 8u);
}
static void mg_key_save(const rdraw_t *d, uint32_t prim, uint32_t end, uint32_t up_bytes)
{
    g_mg.prim = (uint8_t)prim; g_mg.up = xd3d_state.up_draw != 0;
    g_mg.end = end; g_mg.up_bytes = up_bytes; g_mg.irange = 0;
    memcpy(g_mg.sg, (const uint8_t *)&xd3d_state + MG_G0, sizeof g_mg.sg);
    memcpy(g_mg.sr, (const uint8_t *)&xd3d_state + MG_R0, sizeof g_mg.sr);
    g_mg.at_raw = xd3d_alpha_test();
    for (unsigned i = 0; i < 5; ++i) g_mg.fog_rs[i] = xd3d_render_state(0x5Cu + i);
    (void)d;
}

/* The draw about to be recorded joins g_mg.d: everything its record would hold equals the held record's but the
 * geometry (the list above). Reads only; palette_for may copy a changed palette (the record would have). */
static int mg_match(const dpl_vs_source *src, uint32_t fnv, uint32_t def, uint32_t prim, int indexed, uint32_t zbit, const uint8_t *up_src)
{
    const rdraw_t *h = g_mg.d;
    if (!h || prim != g_mg.prim || (xd3d_state.up_draw != 0) != g_mg.up || h->fnv != fnv || h->def != def) return 0;
    if (g_mg.up ? (indexed || !up_src) : !indexed) return 0;
    if (g_census_on || g_rlog > 0 || dpl_rec_late != 1 || !g_setup_rt || !g_defer_tex || !g_defer_inputs || !g_float4_all
        || !xd3d_state.vaf || !g_vsc_delta || g_vsc_check || g_vsc_full) return 0;
    {   int c_rec = 192; unsigned si = (unsigned)(src - dpl_vs_sources);
        if (si < sizeof g_src_cn && g_src_cn[si]) c_rec = g_src_cn[si] - 1;
        if (c_rec != h->c_rec) return 0; }
    if ((atest_key() | zbit | flat_key()) != h->at) return 0;
    {   const uint32_t lo = xd3d_state.vsc_dirty_lo, hi = xd3d_state.vsc_dirty_hi > 192u ? 192u : xd3d_state.vsc_dirty_hi;
        if (lo < hi && !same_16n((const uint8_t *)&xd3d_state.vsc[lo][0], (const uint8_t *)&g_vsc_last[lo][0], (hi - lo) * 16u)) return 0; }
    if (!g_psc_last_ok || !same_16n((const uint8_t *)g_psc_last, (const uint8_t *)xd3d_state.psc, (unsigned)sizeof g_psc_last)) return 0;
    if (memcmp(g_mg.sg, (const uint8_t *)&xd3d_state + MG_G0, sizeof g_mg.sg) || memcmp(g_mg.sr, (const uint8_t *)&xd3d_state + MG_R0, sizeof g_mg.sr)) return 0;
    if (xd3d_alpha_test() != g_mg.at_raw) return 0;
    for (unsigned i = 0; i < 5; ++i) if (xd3d_render_state(0x5Cu + i) != g_mg.fog_rs[i]) return 0;
    for (unsigned t = 0; t < 4; ++t) {
        const uint32_t th = xd3d_state.texture[t];
        if (!th) continue;
        const rtex_t *o = &h->tex[t];
        const uint8_t *hh = (const uint8_t *)guest_span(th, 20);
        if (!o->rq || !hh) return 0;
        uint32_t w[3]; memcpy(&w[0], hh + 4, 4); memcpy(&w[1], hh + 12, 4); memcpy(&w[2], hh + 16, 4);
        if (w[0] != o->rq_data || w[1] != o->rq_format || w[2] != o->rq_size) return 0;
        static const unsigned ts[5] = { 0, 1, 3, 4, 5 };
        for (unsigned i = 0; i < 5; ++i) if (xd3d_texture_state(t, ts[i]) != o->rq_ts[i]) return 0;
        if (X_FMT_FORMAT(w[1]) == 0x0B && palette_for(t) != o->rq_pal) return 0;
    }
    for (unsigned st = 0; st < 4; ++st)              /* the streams' Data words (a user-pointer draw's stream 0 is copied) */
        if ((h->l_sbound & (1u << st)) && !(g_mg.up && st == 0) && X_M32(xd3d_state.stream_vb[st] + 4) != h->l_sdata[st]) return 0;
    const float (*cur)[4] = xd3d_current_attributes();
    static const float dflt[4] = { 0, 0, 0, 1 };
    for (unsigned r = 0; r < 16; ++r) if ((src->inputs & (1u << r)) && memcmp(cur ? cur[r] : dflt, h->l_cur[r], 16)) return 0;
    return 1;
}

/* room for the record to grow to `end` payload bytes: the ring right after it (mode 1; it never wraps) or the side buffer */
static int mg_room(uint32_t end)
{
    if (end > MG_MAX_END) return 0;
    if (!g_mg.ring) {
        if (end > g_mg_side_cap) {
            uint32_t cap = g_mg_side_cap * 2u > end ? g_mg_side_cap * 2u : end + 16384u;
            uint8_t *p = (uint8_t *)realloc(g_mg_side, cap);
            if (!p) return 0;
            g_mg_side = p; g_mg_side_cap = cap; g_mg.d = (rdraw_t *)p; g_mg_open = p;
        }
        return 1;
    }
    const uint32_t need = (RQ_HDR + end + 15u) & ~15u, head = g_rq_head, at = head % RQ_SIZE;
    if (at + need > RQ_SIZE) return 0;
    const uint32_t tail = __atomic_load_n(&g_rq_tail, __ATOMIC_ACQUIRE);
    if (head - tail + need + 16u > RQ_SIZE) return 0;   /* gxm70: as a sum, like rq_begin */
    g_mg.res = need;
    return 1;
}

/* The draw's geometry onto g_mg.d (mg_match said yes). 0: not done (no room, or past 16-bit indices). */
static int mg_append(uint32_t prim, int indexed, uint32_t count, uint32_t data, const uint8_t *up_src, uint32_t up_bytes)
{
    rdraw_t *d = g_mg.d;
    const uint32_t n0 = (uint32_t)d->n;
    const uint16_t *idx = NULL;
    uint32_t add = 0, ulo = 0, utop = 0;
    if (g_mg.up) {
        if (prim == 8u) add = count / 4u * 6u;
        if (d->vcount + count > 65535u || !count) return 0;
        if (prim == 8u ? ((count | d->vcount) & 3u) : (count % 3u || d->vcount % 3u)) return 0;   /* whole quads / triangles */
    } else {
        idx = (const uint16_t *)guest_span(data, count * 2u);
        if (!idx || !count || !n0) return 0;
        if ((prim == 5u && (count % 3u || n0 % 3u)) || (prim == 8u && (count & 3u))) return 0;
        {   /* gxm27: the merged vertex range no bigger than the two apart (+ MG_GAP) */
            if (!g_mg.irange) { idx_range((const uint16_t *)((const uint8_t *)d + d->qidx_off), n0, &g_mg.ilo, &g_mg.itop); g_mg.irange = 1; }
            uint16_t lo = 0xFFFF, top = 0;
            idx_range(idx, count, &lo, &top);
            ulo = lo < g_mg.ilo ? lo : g_mg.ilo; utop = top > g_mg.itop ? top : g_mg.itop;
            if (utop - ulo + 1u > (uint32_t)(g_mg.itop - g_mg.ilo + 1u) + (uint32_t)(top - lo + 1u) + MG_GAP) { g_mg_n_far++; return 0; }
        }
        add = prim == 5u ? count : prim == 8u ? count / 4u * 6u : count + 2u + (n0 & 1u);
    }
    const uint32_t ib1 = d->dkind == 2 ? (n0 + add) * 2u : 0u;
    uint32_t up_off1 = 0, end1;
    if (g_mg.up) { up_off1 = (d->qidx_off + ib1 + 15u) & ~15u; end1 = up_off1 + g_mg.up_bytes + up_bytes; }
    else end1 = d->qidx_off + ib1;
    if (!mg_room(end1)) { g_mg_n_room++; return 0; }
    d = g_mg.d;
    uint8_t *b = (uint8_t *)d;
    uint16_t *ix = (uint16_t *)(b + d->qidx_off);
    g_mg_ck.ix = n0; g_mg_ck.up = g_mg.up_bytes; g_mg_ck.v0 = d->vcount; g_mg_ck.pre = 0;
    if (g_mg.up) {
        if (up_off1 != d->up_off) memmove(b + up_off1, b + d->up_off, g_mg.up_bytes);
        memcpy(b + up_off1 + g_mg.up_bytes, up_src, up_bytes);
        d->up_off = up_off1;
        if (prim == 8u) {                              /* the quads' triangles, numbered on from the vertices held */
            const uint32_t v0 = d->vcount;
            for (uint32_t q = 0; q < count / 4u; ++q) {
                const uint16_t a = (uint16_t)(v0 + 4u * q);
                uint16_t *o = ix + n0 + 6u * q;
                o[0] = a; o[1] = (uint16_t)(a + 1u); o[2] = (uint16_t)(a + 2u); o[3] = a; o[4] = (uint16_t)(a + 2u); o[5] = (uint16_t)(a + 3u);
            }
            d->n = (GLsizei)(n0 + add);
        } else d->n = (GLsizei)(n0 + count);           /* a triangle list drawn as arrays */
        d->vcount += count;
        g_mg.up_bytes += up_bytes;
        g_mg_n_up++;
    } else {
        uint16_t *o = ix + n0;
        if (prim == 5u) memcpy(o, idx, count * 2u);
        else if (prim == 8u) quad_indices(o, idx, count / 4u);
        else {                                         /* strips: degenerate triangles between them, the winding kept */
            unsigned k = 0;
            o[k++] = ix[n0 - 1u]; o[k++] = idx[0];
            if (n0 & 1u) o[k++] = idx[0];
            g_mg_ck.pre = k;
            memcpy(o + k, idx, count * 2u);
        }
        d->n = (GLsizei)(n0 + add);
        g_mg.ilo = (uint16_t)ulo; g_mg.itop = (uint16_t)utop;   /* gxm27: joined, the held range is the merged one */
        g_mg_n_idx++;
    }
    g_mg.end = end1;
    return 1;
}

/* verify: a record made whole (every constant of its window, its own combiner block) at o; returns its payload's end */
static uint32_t mg_whole_size(const rdraw_t *d, uint32_t up_bytes)
{
    const uint32_t ib = d->dkind == 2 ? (uint32_t)d->n * 2u : 0u;
    return ((((uint32_t)sizeof(rdraw_t) + 15u) & ~15u) + (uint32_t)d->c_rec * 16u + 288u + ib + 15u + up_bytes + 15u) & ~15u;
}
static uint32_t mg_whole(uint8_t *o, const rdraw_t *d, uint32_t up_bytes)
{
    rdraw_t *c = (rdraw_t *)o;
    memcpy(c, d, sizeof *c);
    const uint32_t rows = (uint32_t)d->c_rec;
    c->vsc_delta = 0; c->vsc_lo = c->vsc_n = 0; c->vchk_off = 0;
    c->vsc_tok_n = 0; c->vsc_tok_off = 0;                          /* gxm47 N14: a whole copy holds values, no entries */
    c->vsc_off = ((uint32_t)sizeof(rdraw_t) + 15u) & ~15u;
#if DPL_N14
    xd3d_vsc_values((float *)(o + c->vsc_off), 0, rows);           /* gxm47 N14: the rows as values (tokens evaluated) */
#else
    memcpy(o + c->vsc_off, &xd3d_state.vsc[0][0], rows * 16u);   /* the rows the delta records leave on the render thread */
#endif
    c->psc_off = c->vsc_off + rows * 16u;
    if (d->psc_mode) { memcpy(o + c->psc_off, &xd3d_state.psc[0][0], 288u); c->psc_mode = 1; }
    c->qidx_off = c->psc_off + 288u;
    const uint32_t ib = d->dkind == 2 ? (uint32_t)d->n * 2u : 0u;
    memcpy(o + c->qidx_off, (const uint8_t *)d + d->qidx_off, ib);
    uint32_t end = c->qidx_off + ib;
    if (d->up_off) { c->up_off = (end + 15u) & ~15u; memcpy(o + c->up_off, (const uint8_t *)d + d->up_off, up_bytes); end = c->up_off + up_bytes; }
    return end;
}
static int mg_orig_add(const rdraw_t *d, uint32_t up_bytes)
{
    const uint32_t need = 16u + mg_whole_size(d, up_bytes);
    if (g_mg_orig_used + need > g_mg_orig_cap) {
        uint32_t cap = (g_mg_orig_used + need) * 2u;
        uint8_t *p = (uint8_t *)realloc(g_mg_orig, cap);
        if (!p) return 0;
        g_mg_orig = p; g_mg_orig_cap = cap;
    }
    uint8_t *e = g_mg_orig + g_mg_orig_used;
    const uint32_t end = mg_whole(e + 16, d, up_bytes);
    memcpy(e, &end, 4);
    g_mg_orig_used += 16u + ((end + 15u) & ~15u);
    g_mg_norig++;
    return 1;
}

/* verify, every join: the joining draw's own record d against the group's first (g_mg_side), all but the geometry, and
 * the geometry mg_append put into the merged one against d's. Returns the first field that differs (NULL: none). */
static const char *mg_check(const rdraw_t *d, uint32_t prim, uint32_t up_bytes)
{
    const rdraw_t *s = (const rdraw_t *)g_mg_side;
    const uint8_t *sb = g_mg_side, *db = (const uint8_t *)d;
#define MC(f) if (memcmp(&s->f, &d->f, sizeof d->f)) return #f
    MC(setup_rt); MC(fnv); MC(def); MC(vsva); MC(at); MC(c_rec); MC(late); MC(l_sbound); MC(l_inputs); MC(l_vaf); MC(l_stride);
    MC(st); MC(fog); MC(fogp); MC(atest); MC(rect); MC(mode); MC(dkind); MC(defer); MC(indexed); MC(bgra); MC(odd); MC(first);
    /* not vsc_delta: s is a whole copy (mg_whole sets it 0), d a delta record; the constants are compared whole below */
#undef MC
    for (unsigned t = 0; t < 4; ++t) {
        const rtex_t *a = &s->tex[t], *b = &d->tex[t];
        if (a->rq != b->rq || a->rq_h != b->rq_h || a->rq_data != b->rq_data || a->rq_format != b->rq_format || a->rq_size != b->rq_size
            || memcmp(a->rq_ts, b->rq_ts, sizeof a->rq_ts) || a->rq_pal != b->rq_pal) return "texture";
    }
    for (unsigned st = 0; st < 4; ++st)
        if ((s->l_sbound & (1u << st)) && !(g_mg.up && st == 0) && s->l_sdata[st] != d->l_sdata[st]) return "stream data";
    for (unsigned r = 0; r < 16; ++r) if ((d->l_inputs & (1u << r)) && memcmp(s->l_cur[r], d->l_cur[r], 16)) return "input register";
#if DPL_N14
    {   static float vv[192 * 4];                                  /* gxm47 N14: against values (s is a whole copy of values) */
        xd3d_vsc_values(vv, 0, (unsigned)s->c_rec);
        if (memcmp(sb + s->vsc_off, vv, (size_t)s->c_rec * 16u)) return "vertex constants"; }
#else
    if (memcmp(sb + s->vsc_off, &xd3d_state.vsc[0][0], (size_t)s->c_rec * 16u)) return "vertex constants";
#endif
    if (s->psc_mode && memcmp(sb + s->psc_off, &xd3d_state.psc[0][0], 288u)) return "combiner constants";
    /* the geometry: what this draw added to the merged record (mg_append) against its own */
    const uint16_t *mi = (const uint16_t *)(sb + s->qidx_off) + g_mg_ck.ix, *di = (const uint16_t *)(db + d->qidx_off);
    if (g_mg.up) {
        if (memcmp(sb + s->up_off + g_mg_ck.up, db + d->up_off, up_bytes)) return "vertices";
        if (prim == 8u) for (uint32_t k = 0; k < (uint32_t)d->n; ++k) if (mi[k] != (uint16_t)(di[k] + g_mg_ck.v0)) return "quad indices";
    } else {
        if (prim == 6u && (mi[0] != ((const uint16_t *)(sb + s->qidx_off))[g_mg_ck.ix - 1u] || mi[1] != di[0])) return "strip join";
        if (memcmp(mi + g_mg_ck.pre, di, (size_t)d->n * 2u)) return "indices";
    }
    return NULL;
}

/* verify: the group's copies for the render thread (exec_vgroup) - [n, prim, up, pad] then entries of [bytes, pad]
 * and the record, the originals then the merged one */
static void exec_vgroup(uint8_t *pl);
static void mg_group_close(void)
{
    g_mg.d = NULL; g_mg_open = NULL;
    if (g_mg_norig >= 2u) {
        if (g_mg_vg_frame != g_frame) { g_mg_vg_frame = g_frame; g_mg_vg_sent[0] = g_mg_vg_sent[1] = 0; }
        const unsigned k = g_mg.up ? 0u : 1u;
        const uint32_t mend = g_mg.end, bytes = 16u + g_mg_orig_used + 16u + ((mend + 15u) & ~15u);
        if (!g_mg_vg_sent[k] && bytes < (1u << 20)) {
            g_mg_vg_sent[k]++;
            uint8_t *p = rq_begin(bytes);
            const uint32_t hd[4] = { g_mg_norig, g_mg.prim, g_mg.up, bytes };
            memcpy(p, hd, 16);
            memcpy(p + 16, g_mg_orig, g_mg_orig_used);
            uint8_t *e = p + 16 + g_mg_orig_used;
            memcpy(e, &mend, 4);
            memcpy(e + 16, g_mg_side, mend);
            rq_commit(exec_vgroup);
        } else g_vf_skipped++;
    }
    g_mg_norig = 0; g_mg_orig_used = 0;
}

/* xd3d_r_draw's head: the switch as it was; turned on, the next record sends every constant (g_vsc_last made again) */
static void mg_mode_check(void)
{
    if (dpl_draw_merge == g_mg_mode) return;
    if (g_mg.d && g_mg.ring && (!dpl_render_rg_busy || rg_thread())) mg_flush();   /* the held record committed as it is */
    if (g_mg_mode == 2) { g_mg_norig = 0; g_mg_orig_used = 0; g_mg.d = NULL; g_mg_open = NULL; g_mg_join_open = 0; }
    if (dpl_draw_merge) g_vsc_full = 1;
    g_mg_mode = dpl_draw_merge < 0 || dpl_draw_merge > 4 ? 0 : dpl_draw_merge;
    g_mg_cls = g_mg_mode == 3 ? 2 : g_mg_mode == 4 ? 1 : 3;
}

/* xd3d_r_draw before its record (after the head, the up-pointer range): 1 = the draw joined the held record (mode 1:
 * done, no record of its own). Verify: *joined = it joined the side group (it is recorded as well); a draw that does
 * not join closes the group (sent, if two or more). */
static int mg_pre(const dpl_vs_source *src, uint32_t fnv, uint32_t def, uint32_t prim, int indexed, uint32_t zbit, uint32_t count,
                  uint32_t data, const uint8_t *up_src, uint32_t up_bytes, int *joined)
{
    *joined = 0;
    if (!g_mg_mode || !g_rthread || rt_direct()) return 0;
    if ((dpl_render_rg_busy | dpl_render_s_watch) && !rg_thread()) return 0;   /* the passes' thread holds the record (or may):
                                                       * not ours to join. B3: while the S window is open, the held record may be
                                                       * region N-1's last draw; joining it would skip rq_begin's join and land
                                                       * ahead of the deferred Clear */
    if (g_mg_open && !g_mg.d) mg_flush();              /* gxm69: a held series' record goes first (VERIFY's mg_group_close forgets g_mg_open) */
    if (g_mg_mode != 2) {
        if (!g_mg.d || !g_mg.ring || !(g_mg_cls & (xd3d_state.up_draw ? 1 : 2)) || !mg_match(src, fnv, def, prim, indexed, zbit, up_src)
            || !mg_append(prim, indexed, count, data, up_src, up_bytes)) return 0;
        xd3d_state.vsc_dirty_lo = 192; xd3d_state.vsc_dirty_hi = 0;   /* the rows changed equal what the record left */
        return 1;
    }
    if (g_mg_join_open) { g_mg_norig = 0; g_mg_orig_used = 0; g_mg.d = NULL; g_mg_open = NULL; g_mg_join_open = 0; }   /* a joined draw was dropped: the group with it */
    if (g_mg_norig < MG_MAX_GROUP && g_mg.d && !g_mg.ring && mg_match(src, fnv, def, prim, indexed, zbit, up_src)
        && mg_append(prim, indexed, count, data, up_src, up_bytes)) { *joined = 1; g_mg_join_open = 1; return 0; }
    mg_group_close();
    return 0;
}

/* xd3d_r_draw's end, in place of rq_commit: the record held (mode 1), or committed; verify: its whole copy goes into
 * the group it joined (joined = mg_match said yes and mg_append made the merged one), or it starts the next group */
static void mg_commit(rdraw_t *d, uint32_t prim, int indexed, uint32_t end, uint32_t up_bytes, int joined)
{
    g_mg_n_rec++;
    const int ring_ok = g_rthread && !rt_direct() && (!dpl_render_rg_busy || rg_thread());
    if (g_mg_mode != 2 && ring_ok && (g_mg_cls & (xd3d_state.up_draw ? 1 : 2)) && mg_kind(d, prim, indexed)) {
        g_mg.d = d; g_mg_open = d; g_mg.ring = 1; g_mg.res = g_rq_res;
        mg_key_save(d, prim, end, up_bytes);
        return;
    }
    if (g_mg_mode == 2 && ring_ok) {                  /* copies first: the render thread may take the record once committed */
        g_mg_join_open = 0;
        if (joined) {
            const char *why = mg_check(d, prim, up_bytes);
            g_mc_n++; g_mc_tot++;
            if (why) {
                g_mc_bad++; g_mc_tot_bad++;
                static unsigned told;
                if (told++ < 16)
                    RLOG("[fail] draw merge check: a %s join (prim %u, %u, vs %08X, frame %u) differs in %s from the record it joined\n",
                         g_mg.up ? "user-pointer" : "indexed", (unsigned)prim, (unsigned)d->n, d->vsva, g_frame, why);
            }
            mg_orig_add(d, up_bytes);
            g_mg.d = (rdraw_t *)g_mg_side; g_mg_open = g_mg_side;
        } else if (mg_kind(d, prim, indexed)) {
            const uint32_t sz = mg_whole_size(d, up_bytes);
            if (sz + 4096u > g_mg_side_cap) { uint8_t *p = (uint8_t *)realloc(g_mg_side, sz + 65536u); if (p) { g_mg_side = p; g_mg_side_cap = sz + 65536u; } }
            if (g_mg_side && sz <= g_mg_side_cap) {
                const uint32_t mend = mg_whole(g_mg_side, d, up_bytes);
                g_mg.ring = 0;
                mg_key_save(d, prim, mend, up_bytes);
                g_mg.d = (rdraw_t *)g_mg_side; g_mg_open = g_mg_side;
                mg_orig_add(d, up_bytes);
            }
        }
    }
    rq_commit(exec_draw);
}

/* ---- the render thread: the groups checked after the frame's swap (exec_present) ---- */
#define VF_MAX 4
static uint8_t *g_vf_q[VF_MAX];
static unsigned g_vf_qn;
static void exec_vgroup(uint8_t *pl)
{
    uint32_t bytes; memcpy(&bytes, pl + 12, 4);
    if (g_vf_qn >= VF_MAX) { g_vf_skipped++; return; }
    uint8_t *c = (uint8_t *)memalign(16, bytes);
    if (!c) { RLOG("[fail] draw merge verify: no memory for a group (%u bytes)\n", (unsigned)bytes); return; }
    memcpy(c, pl, bytes);
    g_vf_q[g_vf_qn++] = c;
}
static GLuint g_vf_fbo[2], g_vf_tex[2], g_vf_rb[2];
static int g_vf_w, g_vf_h;
static uint32_t *g_vf_px[2];
static uint8_t *g_vf_scr;
static uint32_t g_vf_scr_cap;
static int vf_targets(void)
{
    if (g_vf_w == g_tw && g_vf_h == g_th && g_vf_px[0] && g_vf_px[1]) return 1;
    if (g_vf_w) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(2, g_vf_fbo); glDeleteRenderbuffers(2, g_vf_rb); glDeleteTextures(2, g_vf_tex);
        free(g_vf_px[0]); free(g_vf_px[1]); g_vf_px[0] = g_vf_px[1] = NULL;
    }
    g_vf_w = g_tw; g_vf_h = g_th;
    for (int i = 0; i < 2; ++i) {                     /* as fbo_create: a colour texture and a depth-stencil */
        glGenTextures(1, &g_vf_tex[i]);
        glBindTexture(GL_TEXTURE_2D, g_vf_tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_vf_w, g_vf_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glGenFramebuffers(1, &g_vf_fbo[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, g_vf_fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_vf_tex[i], 0);
        glGenRenderbuffers(1, &g_vf_rb[i]);
        glBindRenderbuffer(GL_RENDERBUFFER, g_vf_rb[i]);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, g_vf_w, g_vf_h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_vf_rb[i]);
        g_vf_px[i] = (uint32_t *)malloc((size_t)g_vf_w * (size_t)g_vf_h * 4u);
    }
    if (!g_vf_px[0] || !g_vf_px[1]) { RLOG("[fail] draw merge verify: no memory for %dx%d read-backs\n", g_vf_w, g_vf_h); return 0; }
    RLOG("draw merge verify: two %dx%d framebuffers (FBO %u, %u)\n", g_vf_w, g_vf_h, g_vf_fbo[0], g_vf_fbo[1]);
    return 1;
}
static void vf_exec(const uint8_t *e)                /* one copy drawn (exec_draw writes into its record: a scratch copy) */
{
    uint32_t end; memcpy(&end, e, 4);
    if (end > g_vf_scr_cap) { free(g_vf_scr); g_vf_scr_cap = end + 65536u; g_vf_scr = (uint8_t *)memalign(16, g_vf_scr_cap); }
    if (!g_vf_scr) { g_vf_scr_cap = 0; return; }
    memcpy(g_vf_scr, e + 16, end);
    exec_draw(g_vf_scr);
}
static void vf_side(int i, const uint8_t *e0, uint32_t ne, GLint sref)
{
    glBindFramebuffer(GL_FRAMEBUFFER, g_vf_fbo[i]);
    sc_off(); glViewport(0, 0, g_vf_w, g_vf_h);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); glDepthMask(GL_TRUE); glStencilMask(0xFF);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f); glClearDepthf(1.0f); glClearStencil(sref);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    gs_invalidate();
    const uint8_t *e = e0;
    for (uint32_t k = 0; k < ne; ++k) { uint32_t end; memcpy(&end, e, 4); vf_exec(e); e += 16u + ((end + 15u) & ~15u); }
    glReadPixels(0, 0, g_vf_w, g_vf_h, GL_RGBA, GL_UNSIGNED_BYTE, g_vf_px[i]);   /* ends the scene, waits for the GPU */
}
static void vf_group(const uint8_t *g)
{
    uint32_t hd[4]; memcpy(hd, g, 16);
    const uint8_t *e = g + 16, *m;
    for (uint32_t k = 0; k < hd[0]; ++k) { uint32_t end; memcpy(&end, e, 4); e += 16u + ((end + 15u) & ~15u); }
    m = e;
    const rdraw_t *d0 = (const rdraw_t *)(g + 32);
    const GLint sref = d0->st.stencil ? d0->st.sref : 0;
    vf_side(0, g + 16, hd[0], sref);
    vf_side(1, m, 1, sref);
    const uint32_t *a = g_vf_px[0], *b = g_vf_px[1], np = (uint32_t)g_vf_w * (uint32_t)g_vf_h;
    uint32_t drawn = 0, diff = 0, first = ~0u;
    for (uint32_t p = 0; p < np; ++p) {
        drawn += a[p] != 0u || b[p] != 0u;
        if (a[p] != b[p]) { if (!diff) first = p; diff++; }
    }
    g_vf_groups++; g_vf_tot_groups++; g_vf_draws += hd[0]; g_vf_drawn += drawn;
    if (diff) {
        g_vf_bad++; g_vf_tot_bad++;
        static unsigned told;
        if (told++ < 16)
            RLOG("[fail] draw merge verify: a group of %u (prim %u, %s, vs %08X) differs in %u of %u pixels drawn; first at %u,%u: %08X merged %08X\n",
                 (unsigned)hd[0], (unsigned)hd[1], hd[2] ? "user pointer" : "indexed", d0->vsva, (unsigned)diff, (unsigned)drawn,
                 (unsigned)(first % (uint32_t)g_vf_w), (unsigned)(first / (uint32_t)g_vf_w), (unsigned)a[first], (unsigned)b[first]);
    }
}
static void mg_vf_run(void)                          /* exec_present, after the swap: the groups this frame sent */
{
    if (!g_vf_qn) return;
    float psc[18][4];
    memcpy(psc, g_psc_rt, sizeof psc);               /* the copies bring their own blocks: the stream's is put back */
    if (vf_targets()) for (unsigned i = 0; i < g_vf_qn; ++i) vf_group(g_vf_q[i]);
    for (unsigned i = 0; i < g_vf_qn; ++i) free(g_vf_q[i]);
    g_vf_qn = 0;
    memcpy(g_psc_rt, psc, sizeof psc);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo_on ? g_fbo : 0);
    gs_invalidate();
}

static void se_report(double fr);                    /* gxm69 (gxm/series.inc) */
static void mg_report(double fr)                     /* recside.inc's 5 s lines */
{
    se_report(fr);
    if (fr <= 0 || (!g_mg_mode && !g_mg_n_up && !g_mg_n_idx && !g_vf_groups)) return;
    static const char *const mn[5] = { "off", "on", "verify", "on, indexed only", "on, user-pointer only" };
    RLOG("  draw merge (%s): %.1f draws a frame joined the one before (%.1f user-pointer, %.1f indexed) of %.1f records; "
         "%.1f could not (no room), %.1f not let (vertex range)\n", mn[g_mg_mode >= 0 && g_mg_mode <= 4 ? g_mg_mode : 0],
         (g_mg_n_up + g_mg_n_idx) / fr, g_mg_n_up / fr, g_mg_n_idx / fr, g_mg_n_rec / fr, g_mg_n_room / fr, g_mg_n_far / fr);
    if (g_mc_n || g_mc_tot)
        RLOG("  draw merge check (verify, every join): %u joins checked, %u differed; so far %u, %u differed\n", g_mc_n, g_mc_bad, g_mc_tot, g_mc_tot_bad);
    g_mc_n = g_mc_bad = 0;
    if (g_vf_groups || g_vf_skipped)
        RLOG("  draw merge verify: %u groups checked (%u draws, %.0f pixels drawn a group), %u differed; %u not sent; so far %u groups, %u differed\n",
             g_vf_groups, g_vf_draws, g_vf_groups ? g_vf_drawn / g_vf_groups : 0.0, g_vf_bad, g_vf_skipped, g_vf_tot_groups, g_vf_tot_bad);
    g_mg_n_up = g_mg_n_idx = g_mg_n_room = g_mg_n_rec = g_mg_n_far = 0;
    g_vf_groups = g_vf_draws = g_vf_bad = g_vf_skipped = 0; g_vf_drawn = 0;
}
