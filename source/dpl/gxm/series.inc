/* series.inc - DRAW SERIES (gxm69, the GPU-backend session; design research/gpu_bm12_design_1211/DESIGN_bm12_rev2.txt, step A).
 * ONE STATE, MANY SMALL DRAWS: an indexed draw whose program, textures and state equal the draw before it does not get a record of its
 * own. It joins that draw's record (the FIRST member, a normal, complete record held open in the ring) with 28 bytes + the vertex
 * constant rows changed since. The render thread draws the first member as always, and for each later one only: its rows, its inputs,
 * BOUNDS DROP's test, the constants' upload, its indices and sceGxmDraw - no program lookup, textures, state or fragment constants.
 * Every member stays its own draw with its own constants, through the original program, in the original order: the same pixels.
 *
 * Included twice by dpl_render_vgl.c: after gxm/merge.inc (the recording side) and, with SERIES_RT defined, after exec_draw.
 * WHERE: only on the draw core's region thread, while it runs a region (the draw passes). Every other draw is recorded as always: so no
 * record is ever held by a thread that then goes on with something else (ticks, menus, loading).
 * The held record uses merge.inc's rule: g_mg_open makes rq_begin / rq_drain commit it before any other ring record (mg_flush calls
 * se_flush). The renderer's own settings (render scale, depth bias, depth clip, glow targets ...) change only at a present, after a drain or
 * with a target record: "any record closes it" covers them, so they are not compared. DRAW MERGE (g_mg_mode) and a series never run together: with DRAW MERGE on this file does nothing.
 *
 * WHO JOINS: indexed strips / lists (prim 6 / 5) with late inputs (dpl_rec_late 1) and late indices (dpl_rec_lidx 1), and all of this
 * equal to the first member's record (se_match): the vertex program and its key (alpha test, depth clip, flat light), the pixel shader
 * and its 18 constants, the render-state block [cull .. texture_factor] (viewport, stencil, polygon offset, the CLIP PLANES, VAF), fog
 * colour + the five fog states read raw, the constant mode, each texture's header address + 3 words, its SAMPLER states (0..7), a P8 stage's
 * PALETTE copy, the strides, streams 1..3's Data words, the current values of the program's input registers. Not compared: the vertex
 * constants, stream 0's Data word, the index base, the indices (each member brings its own). A row holding an N14 token refuses.
 * xd3d_alpha_test() is made of three words of the render-state block, so it needs no compare of its own.
 *
 * THE DOOR (gxm75, research/gpu_door_1214): xd3d_r_member, for a caller that knows the draw's state to be the one of the draw before it
 * (dpl_drawrun_hle.c: the same material, effect object, shader and polygon offset, in one run). It appends the member without the D3D
 * call, xd3d_r_draw's head and se_match. Not taken = the caller makes its D3D call as always.
 *
 * THE SWITCH (exported, the Port's menu row; initializer = the row's default):
 *   0 OFF     one load + a branch a draw
 *   1 COUNT   nothing changes; the 5 s line says what would join, why not, and the longest run
 *   2 VERIFY  ON's path, checked on both cores (slower). The draw core also builds each member's own full record, aside, and compares it
 *             field by field with the record it joins and with its own 28 bytes + rows. The render thread checks, for each member, its own
 *             words, its indices and all 192 constant rows against the recording side's (a lost row shows at the next member), and, the
 *             short way, the program, the inputs, the render state, and what GXM has bound (textures, fragment values) against what the
 *             member's own request gives.
 *             A difference is a [fail] line; "0 members checked" is not a pass
 *   3 ON
 *
 * SERIES TEXTURE (gxm80, GPU-19 D; the switch dpl_series_tex, the Port's row "sertex"): a draw that differs from its run's first member ONLY in
 * a stage's texture joins too: another header whose format and size words equal the first member's, not P8, not a target of ours (gxm31), not a
 * movie surface (gxm72). The format and size decide everything else the record takes from a texture (the program's swap / cube / linear bits, the
 * rect constants, the glow-shape test); the stage's sampler states are compared as before. The member carries { header, Data word, format word }
 * for each such stage (12 B, in stage order, right after its 32 bytes; its rows after them). The render thread binds them before the member's draw, as
 * the whole way would (bind_texture + exec_tex), and tells the GPU layer to send its texture slots again (xgl_more_tex). A later member with the
 * first member's texture binds that one back. 0 OFF (one load a refused draw), 1 COUNT (nothing changes: the 5 s line counts what the texture
 * test alone would let in), 2 ON, 3 ON + SIZE (gxm104). Checked by DRAW SERIES VERIFY (2): a member's own full record against the run's, its textures against its
 * own words, and on the render thread the bound units against the member's own request.
 *
 * SIZE CARRY (gxm104, BA428; paper research/gpu_sizecarry_1216): with 3 the other texture may have another size and mip count too (the format word's
 * high half), when both are swizzled or compressed (size word 0). What a record takes from a texture comes from the low half (swap / cube / linear) or,
 * for linear textures only, from the size word (rect): both still equal the first's. The size itself is read by bind_texture alone, from the words the
 * member carries. A linear texture of another size stays refused, the colour format always. The glow-shape test runs before se_pre, on every draw. */
#ifndef SERIES_RT
int dpl_draw_series = 3;
int dpl_series_tex = 0;              /* gxm80 SERIES TEXTURE (exported; 0 OFF, 1 COUNT, 2 ON, 3 ON + SIZE; initializer = the menu row's default) */
extern int xgl_more_tex;             /* gxm80 (gxm/xgl_draw.c): the render thread's word, set around a member's short way */
extern unsigned xgl_more_chk, xgl_more_bad;   /* gxm/xgl_draw.c: VERIFY's check of what GXM has bound (so far) */
extern int dpl_atest_elide;          /* gxm46 (dpl_render_vgl.c, below) */
enum { SE_OFF, SE_COUNT, SE_VERIFY, SE_ON };
#define SE_CAP 64u                   /* members after the first, at most */
/* why a draw did not join (the 5 s line's order) */
enum { SE_R_NONE, SE_R_KIND, SE_R_PROG, SE_R_PS, SE_R_TOKEN, SE_R_STREAM, SE_R_STATE, SE_R_FOG, SE_R_TEX, SE_R_SAMP, SE_R_PAL, SE_R_PSC,
       SE_R_CUR, SE_R_ROOM, SE_R_CAP, SE_R_N, SE_JOIN = SE_R_N };
typedef struct {                     /* a later member, then its rows (n x 16 B) */
    const uint16_t *idx;             /* the guest's indices (late: read on the render thread) */
    uint32_t count, base, sdata;     /* their number, the index base, stream 0's Data word */
    uint16_t lo, n;                  /* the constant rows [lo, lo + n) that changed since the draw before */
    uint32_t chk, ichk;              /* VERIFY: a hash of the words above + all 192 rows as they are now (never 0), and of the indices; else 0 */
    uint32_t tm;                     /* gxm80: bit t = stage t has a texture of its own: one { header, Data word, format word } a bit (stage order) follows (gxm104: + format) */
} __attribute__((packed, aligned(4))) se_mem_t;   /* 32 B on the Vita. 4-aligned, the pairs and the rows after it too: nothing here may assume 16 */
#define SE_PC(t_) ((unsigned)(0x4332322132212110ull >> ((t_) & 15u) * 4u) & 15u)   /* gxm80: set bits of a 4-bit mask (no libgcc call) */
#define SE_TP(m_) ((const uint32_t *)(const void *)((m_) + 1))                                     /* gxm80: its textures' words */
#define SE_TW 3u                     /* gxm104: words a stage */
#define SE_ROWS(m_) ((const uint8_t *)(const void *)((m_) + 1) + (size_t)SE_PC((m_)->tm) * (4u * SE_TW))   /* gxm80: its rows */
typedef struct { uint32_t n; } se_head_t;   /* right after the first member's payload: how many se_mem_t follow */
#define SE_AT(d_) (((d_)->qidx_off + 15u) & ~15u)   /* where: a late-index record's payload ends at qidx_off */
static struct {
    const rdraw_t *d;                /* the first member (ON / VERIFY: the ring's held record; COUNT: g_se_first), NULL none */
    uint8_t mode, ring, prim;
    uint32_t res, end, n;            /* ON / VERIFY: the ring bytes reserved, the payload's end; the members so far */
    uint32_t head;                   /* COUNT: g_rq_head after the last record (moved = another kind of record came) */
    uint32_t vs;                     /* gxm75: xd3d_state.vs_program at the first member */
    uint32_t fog_rs[5], fog, cmode;
    uint32_t sr[(MG_R1 - MG_R0) / 4u];
    uint32_t tss[4][8];              /* a bound stage's texture states 0..7 */
    uint32_t th[4], td[4], tf[4];    /* gxm80: each stage's header and Data word (gxm104: format word) of the LAST draw in the record (the door's key) */
} g_se;
static rdraw_t g_se_first;           /* COUNT: the first member's record as it was committed */
static const se_mem_t *g_se_vm;      /* the member just written */
static int g_se_in;                  /* gxm75: the last D3D draw is IN the held record, as its first member or a later one. Not "a record is held": a skipped draw (DSKIP)
                                      * leaves it held. The region thread's, as all of g_se */
static struct { int armed; uint32_t hash; se_mem_t m; uint32_t tp[4u * SE_TW]; } g_sd;   /* (gxm80: tp, the texture words it foretold) */   /* gxm75 VERIFY: the member the door would have written for the draw that comes now */
enum { SD_OPEN, SD_SET, SD_KIND, SD_KEY, SD_TEX, SD_ROOM, SD_PSC, SD_N };   /* SD_PSC (gxm77): combiner registers written since the last draw */
static unsigned g_sd_n, g_sd_why[SD_N], g_sd_chk, g_sd_bad, g_sd_tot, g_sd_tot_bad, g_sd_told; static uint16_t g_se_si;   /* statistics only */
#define SE_SIDE (16u << 10)
static uint8_t *g_se_side;           /* VERIFY: a member's own full record is built here, never in the ring (SE_SIDE bytes, made once) */
/* STATISTICS ONLY (down to g_ser): the 5 s report reads and zeroes them on the presenting thread, so nothing may decide by them */
static unsigned g_se_why[SE_R_N], g_se_joins, g_se_runs, g_se_first_n, g_se_longest, g_se_rows, g_se_norow;   /* since the 5 s line (the recording side) */
static unsigned g_se_len[4];         /* runs by their members after the first: 1, 2-3, 4-15, 16+ */
static unsigned g_se_chk, g_se_bad, g_se_tot, g_se_tot_bad, g_se_told;                            /* VERIFY, the recording side */
/* the render thread's own, on cache lines of their own (the draw core writes g_se for every join) */
static struct { unsigned xn, xfull, xl, rchk, rbad, rtot, rtot_bad, rtold; uint64_t xus; } __attribute__((aligned(64))) g_ser;   /* members drawn the short
                                        * way, the whole way; profiler on: us over whole series' members (xl of them); VERIFY */
static uint16_t g_se_vs[256];        /* joins by vertex source (dpl_vs_sources' order) */
enum { ST_FMT, ST_SIZE, ST_KIND, ST_OURS, ST_N };   /* gxm80: a texture of its own refused: colour format (the format word's low 16 bits), size / mip count (its
                                                    * high bits, the size word), kind (none / P8 / no request / over a page), ours (target, movie) */
static uint32_t g_st_tf[4];          /* gxm104: as g_st_td, the format word */
static int g_st_szd;                 /* gxm104: the draw se_tex_other just let in has a texture of another size (statistics) */
static unsigned g_st_join_s, g_st_would_s, g_se_rewr;   /* gxm104, STATISTICS ONLY: members joined with another size; COUNT: would join with it; VERIFY: headers rewritten under the draw */
static uint32_t g_st_hw[4][5], g_st_td[4];   /* gxm80 rev 2: a stage's header words, copied ONCE by se_tex_other (every test reads the copy); g_st_td: the Data
                                                    * word se_append carries for a stage of its own - the copy's (se_match) or the one the door compared (g_se.td) */
static struct { unsigned rb, bb, ms; } __attribute__((aligned(64))) g_str;   /* gxm80 rev 2, the RENDER thread's, STATISTICS ONLY: stages bound to a member's own texture,
                                                    * stages bound back to the first's, short ways that had the GPU layer send its slots (xgl_more_tex) */
static unsigned g_st_join, g_st_stages, g_st_would, g_st_fit, g_st_end, g_st_why[ST_N];   /* gxm80, STATISTICS ONLY (the 5 s line zeroes them). fit: the texture
                                                    * may be carried; end: such a draw passed every other compare too (fit - end: refused by samplers, states, fog ...) */
static uint64_t g_se_tus; static unsigned g_se_tn, g_se_tseq;   /* RENDER THREAD PROFILER on: 1 join in 16 timed (the draw core) */
static void exec_series(uint8_t *pl);

static inline void se_run_end(void)
{
    const unsigned n = g_se.n;
    if (!n) return;
    g_se_runs++; g_se_len[n < 2u ? 0 : n < 4u ? 1 : n < 16u ? 2 : 3]++;
    if (n + 1u > g_se_longest) g_se_longest = n + 1u;
}
/* the held record committed: as the normal draw it is, or with its members (mg_flush: before any other ring record) */
static void se_flush(void)
{
    const rdraw_t *d = g_se.d;
    g_se.d = NULL; g_mg_open = NULL;
    if (!d || !g_se.ring) return;
    se_run_end();
    g_rq_res = g_se.res;
    if (g_se.n) {
        ((se_head_t *)(void *)((uint8_t *)(uintptr_t)d + SE_AT(d)))->n = g_se.n;
        g_rq_pending += g_se.n;      /* the wake-up every dpl_rq_wake_every records: the members count */
    }
    rq_commit(g_se.n ? exec_series : exec_draw);
}

/* gxm105 (xd3d_r_vol2s): what is held goes out and the next draw starts a record of its own (COUNT holds none, but remembers its first) */
static void se_cut(void)
{
    if (g_mg_open) mg_flush();
    if (g_se.d && !g_se.ring) se_run_end();
    g_se.d = NULL; g_se.n = 0; g_se_in = 0;
}
/* D3D's own state arrays in guest memory, read in one go instead of through xd3d_texture_state / xd3d_render_state (15 calls a draw):
 * D3D__TextureState, 4 stages x 32 words (xd3d.c's D3D_G_TEXTURESTATE), D3D__RenderState right after it. All of it lies in one guest
 * page. se_raw_check compares them with the two functions at the first record and then every 4096th: a difference = one [fail] line
 * and no draw joins for the rest of the boot. */
#define SE_G_TSS 0x002A3370u
#define SE_G_FOG (SE_G_TSS + 0x200u + 0x5Cu * 4u)   /* D3DRS_FOGENABLE 0x5C, TABLEMODE, START, END, DENSITY 0x60 */
static int g_se_raw;                 /* 1 checked, -1 they differ */
static __attribute__((noinline)) void se_raw_check(void)
{
    static const uint8_t ts[5] = { 0, 1, 3, 4, 5 };
    int ok = 1;
    for (unsigned t = 0; t < 4; ++t) for (unsigned i = 0; i < 5; ++i) ok &= xd3d_texture_state(t, ts[i]) == X_M32(SE_G_TSS + (t * 32u + ts[i]) * 4u);
    for (unsigned i = 0; i < 5; ++i) ok &= xd3d_render_state(0x5Cu + i) == X_M32(SE_G_FOG + i * 4u);
    if (!ok) RLOG("[fail] draw series: D3D's state arrays are not at %08X in this build: no draw joins\n", SE_G_TSS);
    g_se_raw = ok ? 1 : -1;
}
/* the compares, gathered in one vector and tested once (a NEON -> ARM move stalls the A9, so one a draw and not one a field) */
static inline uint32x4_t se_x(uint32x4_t acc, const void *a, const void *b)
{ return vorrq_u32(acc, veorq_u32(vld1q_u32((const uint32_t *)a), vld1q_u32((const uint32_t *)b))); }
static inline uint32x4_t se_xn(uint32x4_t acc, const void *a_, const void *b_, unsigned n)   /* n bytes, n >= 16: the last 16 may overlap */
{
    const uint8_t *a = (const uint8_t *)a_, *b = (const uint8_t *)b_;
    unsigned i = 0;
    for (; i + 64u <= n; i += 64u) { acc = se_x(acc, a + i, b + i); acc = se_x(acc, a + i + 16, b + i + 16); acc = se_x(acc, a + i + 32, b + i + 32); acc = se_x(acc, a + i + 48, b + i + 48); }
    for (; i + 16u <= n; i += 16u) acc = se_x(acc, a + i, b + i);
    return i < n ? se_x(acc, a + n - 16u, b + n - 16u) : acc;
}
static inline int se_zero(uint32x4_t acc)
{ const uint64x2_t q = vreinterpretq_u64_u32(acc); return (vgetq_lane_u64(q, 0) | vgetq_lane_u64(q, 1)) == 0; }
/* the five blocks of the combined compare, one at a time: which one refused (COUNT; ON does not pay for it) */
static __attribute__((noinline)) unsigned se_which(const rdraw_t *h, const uint8_t *g, const float (*cur)[4], uint32_t inputs)
{
    const uint32x4_t z = vdupq_n_u32(0);
    if (!se_zero(se_xn(z, g_se.sr, (const uint8_t *)&xd3d_state + MG_R0, (unsigned)sizeof g_se.sr))) return SE_R_STATE;
    if (!se_zero(se_xn(z, g_se.fog_rs, g + (SE_G_FOG - SE_G_TSS), 20u))) return SE_R_FOG;
    for (unsigned t = 0; t < 4; ++t) if (xd3d_state.texture[t] && !se_zero(se_xn(z, g_se.tss[t], g + t * 128u, 32u))) return SE_R_SAMP;
    if (!se_zero(se_xn(z, g_psc_last, xd3d_state.psc, (unsigned)sizeof g_psc_last))) return SE_R_PSC;
    for (uint32_t m = inputs; m; m &= m - 1u) { const unsigned r = (unsigned)__builtin_ctz(m); if (!se_zero(se_x(z, cur[r], h->l_cur[r]))) return SE_R_CUR; }
    return SE_R_STATE;
}
/* gxm80: the stages in tdif (their header is not the first member's): 1 when each holds a texture SERIES TEXTURE may carry. Reads only. Whether the draw
 * joins is still se_match's: every other compare (samplers and address modes, render states, fog, constants ...) as for any member */
/* gxm104: glr_stage_of on the copied header words (one read of the header, as every other test) */
static unsigned se_ours(const uint32_t *w)
{
    if (!dpl_glow_real || !g_glr_n) return 0;
    if (g_glr_rec && (w[1] & 0x03FFFFFFu) == glr_bb_data()) return 1;
    return w[4] ? 0u : glr_find(w[1], 1 << X_FMT_USIZE(w[3]), 1 << X_FMT_VSIZE(w[3]), 1);
}
static __attribute__((noinline)) int se_tex_other(const rdraw_t *h, uint32_t tdif, int sw)   /* sw: dpl_series_tex as se_match read it for this draw */
{
    g_st_szd = 0;
    for (; tdif; tdif &= tdif - 1u) {
        const unsigned t = (unsigned)__builtin_ctz(tdif);
        const uint32_t th = xd3d_state.texture[t];
        const rtex_t *o = &h->tex[t];
        if (!th || o->rq != 1u || o->movie || (th & 0xFFFu) > 0x1000u - 20u) { g_st_why[ST_KIND]++; return 0; }   /* none here or there; a header over a page's end */
        uint32_t *w = g_st_hw[t];
        memcpy(w, X_G(th), 20u);                     /* rev 2: ONE read of the header (the game thread may rewrite it): se_match's words test and se_append use this copy */
        g_st_td[t] = w[1]; g_st_tf[t] = w[3];
        const uint32_t fd = w[3] ^ o->rq_format;
        if (fd & 0xFFFFu) { g_st_why[ST_FMT]++; return 0; }   /* the colour format part (format, cube, dimensions) */
        if ((fd | (w[4] ^ o->rq_size)) != 0u) {      /* size / mip count: carried (gxm104) when both are swizzled or compressed */
            if ((w[4] | o->rq_size) != 0u || sw == 2) { g_st_why[ST_SIZE]++; return 0; }
            if (sw == 1) g_st_why[ST_SIZE]++;        /* COUNT: refused today, counted on */
            g_st_szd = 1;
        }
        if (X_FMT_FORMAT(w[3]) == 0x0Bu) { g_st_why[ST_KIND]++; return 0; }   /* P8: a palette copy of its own */
        uint32_t mw, mh;
        if (w[3] == 0x05610E29u || w[3] == 0x06510E29u) { const uint32_t *vp; uint32_t vf = w[3]; if (dpl_vi_request(w[1], &vf, &vp)) { g_st_why[ST_OURS]++; return 0; } }   /* port (12-24): VITA BUTTON ICONS: tex_request would swap it */
        if (se_ours(w) || shadow_of(w[1], &mw, &mh)) { g_st_why[ST_OURS]++; return 0; }   /* tex_request would make it rq_glr / movie */
    }
    g_st_fit++;
    return 1;
}
/* the draw about to be recorded against g_se.d: SE_JOIN, or why it can't. Reads only (palette_for may copy a changed palette, as the
 * record would). The cheap tests that most draws fail come first; ON reports every refusal of the combined compare as "state" */
static unsigned se_match(const dpl_vs_source *src, uint32_t fnv, uint32_t def, uint32_t prim, int indexed, uint32_t zbit, uint32_t count)
{
    const rdraw_t *h = g_se.d;
    const xd3d_state_t *s = &xd3d_state;
    if (!h) return SE_R_NONE;
    if (!g_se.ring && g_rq_head != g_se.head) return SE_R_NONE;   /* COUNT: another kind of record came between */
    if (h->fnv != fnv || h->vsva != src->va) return SE_R_PROG;
    if (h->def != def) return SE_R_PS;
    if (!indexed || prim != g_se.prim || s->up_draw || !count) return SE_R_KIND;
#if DPL_N14
    if (s->vsc_ntag) return SE_R_TOKEN;
#endif
    uint32_t tdif = 0;                               /* gxm80: the stages whose header is not the first member's */
    for (unsigned t = 0; t < 4; ++t) tdif |= (uint32_t)(s->texture[t] != h->tex[t].rq_h) << t;
    const int stx = tdif ? dpl_series_tex : 0;       /* gxm104: read once a draw */
    if (tdif && (stx <= 0 || !se_tex_other(h, tdif, stx))) return SE_R_TEX;
    if (g_census_on || g_rlog > 0 || dpl_rec_late != 1 || dpl_rec_lidx != 1 || !g_setup_rt || !g_defer_tex || !g_defer_inputs
        || !g_float4_all || !g_vsc_delta || g_vsc_check || g_vsc_full || !g_psc_last_ok) return SE_R_KIND;
    if ((atest_key() | zbit | flat_key()) != h->at) return SE_R_STATE;
    if (s->fog_color != g_se.fog || s->const_mode != g_se.cmode) return SE_R_FOG;
    {   uint32_t dif = 0;
        for (unsigned st = 0; st < 4; ++st) {
            const uint32_t vb = s->stream_vb[st];
            dif |= ((uint32_t)(vb != 0u) ^ ((uint32_t)h->l_sbound >> st & 1u)) | (s->stream_stride[st] ^ h->l_stride[st]);
            if (st && vb) dif |= X_M32(vb + 4) ^ h->l_sdata[st];
        }
        if (dif) return SE_R_STREAM; }
    const uint8_t *g = (const uint8_t *)X_G(SE_G_TSS);
    static const float dflt[16][4] = { { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 },
                                       { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 } };
    const float (*cur)[4] = xd3d_current_attributes();
    if (!cur) cur = dflt;                            /* (as rec_late_capture) */
    uint32x4_t acc = vdupq_n_u32(0);
    uint32_t p8 = 0;
    const int vfy = g_se.mode == SE_VERIFY;
    for (unsigned t = 0; t < 4; ++t) {
        const uint32_t th = s->texture[t];
        if (!th) continue;
        const rtex_t *o = &h->tex[t];
        if (!o->rq || (th & 0xFFFu) > 0x1000u - 20u) return SE_R_TEX;   /* (a header over a page's end: not looked at) */
        const uint32_t *w = tdif >> t & 1u ? g_st_hw[t] : (const uint32_t *)X_G(th);   /* gxm80 rev 2: another header: the words se_tex_other copied */
        if (vfy && !(tdif >> t & 1u)) { memcpy(g_st_hw[t], w, 20u); w = g_st_hw[t]; }   /* gxm104, VERIFY: the words tested are kept for se_check */
        if (((tdif >> t & 1u ? (w[3] ^ o->rq_format) & 0xFFFFu : (w[1] ^ o->rq_data) | (w[3] ^ o->rq_format)) | (w[4] ^ o->rq_size)) != 0u) return SE_R_TEX;   /* gxm80: another header brings its own Data word (gxm104: and size bits, se_tex_other's test) */
        p8 |= (uint32_t)(X_FMT_FORMAT(w[3]) == 0x0Bu) << t;
        acc = se_x(acc, g_se.tss[t], g + t * 128u); acc = se_x(acc, (const uint8_t *)g_se.tss[t] + 16, g + t * 128u + 16u);   /* its states 0..7; the renderer uses 0 1 3 4 5 */
    }
    acc = se_xn(acc, g_se.sr, (const uint8_t *)s + MG_R0, (unsigned)sizeof g_se.sr);
    acc = se_xn(acc, g_se.fog_rs, g + (SE_G_FOG - SE_G_TSS), 20u);
    acc = se_xn(acc, g_psc_last, s->psc, (unsigned)sizeof g_psc_last);
    const uint32_t inputs = src->inputs & 0xFFFFu;
    for (uint32_t m = inputs; m; m &= m - 1u) { const unsigned r = (unsigned)__builtin_ctz(m); acc = se_x(acc, cur[r], h->l_cur[r]); }
    if (!se_zero(acc)) return g_se.ring ? SE_R_STATE : se_which(h, g, cur, inputs);
    for (; p8; p8 &= p8 - 1u) { const unsigned t = (unsigned)__builtin_ctz(p8); if (palette_for(t) != h->tex[t].rq_pal) return SE_R_PAL; }
    if (tdif) {                                      /* gxm80: a texture of its own and every other compare passed */
        g_st_end++;
        if (stx == 1) { if (g_st_szd) g_st_would_s++; else g_st_would++; return SE_R_TEX; }   /* COUNT: as OFF */
    }
    return SE_JOIN;
}
/* VERIFY's hashes: the last step keeps a change of the top bits (signs) from cancelling out */
static inline uint32_t se_h(uint32_t h, uint32_t w) { h = (h ^ w) * 0x01000193u; return h ^ h >> 15; }
static uint32_t se_rows_hash(const float *v, const se_mem_t *m, const uint32_t *tp)   /* all 192 rows, values only (a draw whose rows hold N14 tokens never joins) + the member's
                                                                                   * words + (gxm80) its texture pairs tp */
{
    uint32_t h = 0x811C9DC5u, w;
    for (unsigned i = 0; i < 192u * 4u; ++i) { memcpy(&w, v + i, 4); h = se_h(h, w); }
    h = se_h(se_h(se_h(h, (uint32_t)(uintptr_t)m->idx), m->count), m->base);
    h = se_h(h, m->tm);
    for (unsigned i = 0, n = SE_TW * SE_PC(m->tm); i < n; ++i) h = se_h(h, tp[i]);
    return se_h(se_h(h, m->sdata), m->lo | (uint32_t)m->n << 16) | 1u;
}
static uint32_t se_idx_hash(const uint16_t *ix, uint32_t n) { uint32_t h = 0x811C9DC5u; while (n--) h = se_h(h, *ix++); return h; }
/* the member onto the held record. 0: no room (the ring right after it - a record never wraps - or the size cap) */
static int se_append(const uint16_t *idx, uint32_t count)
{
    xd3d_state_t *s = &xd3d_state;
    const uint32_t lo = s->vsc_dirty_lo, hi = s->vsc_dirty_hi > 192u ? 192u : s->vsc_dirty_hi, nr = lo < hi ? hi - lo : 0u;
    const rdraw_t *h = g_se.d;
    uint32_t tm = 0;                                 /* gxm80: the stages whose header is not the first member's (the caller let them in) */
    for (unsigned t = 0; t < 4; ++t) tm |= (uint32_t)(s->texture[t] != h->tex[t].rq_h) << t;
    const uint32_t np = (uint32_t)SE_PC(tm);
    const uint32_t at0 = g_se.n ? g_se.end : g_se.end + (uint32_t)sizeof(se_head_t), end1 = at0 + (uint32_t)sizeof(se_mem_t) + np * (4u * SE_TW) + nr * 16u;
    const uint32_t need = (RQ_HDR + end1 + 15u) & ~15u, head = g_rq_head, at = head % RQ_SIZE;
    if (end1 > MG_MAX_END || at + need > RQ_SIZE) return 0;
    if (head - g_rq_tail_seen + need + 16u > RQ_SIZE) {   /* rq_begin's own copy: only moves forward, and every record looks at it */
        g_rq_tail_seen = __atomic_load_n(&g_rq_tail, __ATOMIC_ACQUIRE);
        if (head - g_rq_tail_seen + need + 16u > RQ_SIZE) return 0;
    }
    se_mem_t *m = (se_mem_t *)(void *)((uint8_t *)(uintptr_t)g_se.d + at0);
    m->idx = idx; m->count = count; m->base = s->index_base; m->sdata = X_M32(s->stream_vb[0] + 4);
    m->lo = (uint16_t)lo; m->n = (uint16_t)nr; m->chk = m->ichk = 0; m->tm = tm;
    uint32_t *tp = (uint32_t *)(void *)(m + 1);
    uint32_t szd = 0;                                /* gxm104: statistics */
    for (unsigned t = 0; t < 4; ++t) {               /* gxm80: the texture words, and the record's last draw (the door's key) */
        const uint32_t own = tm >> t & 1u, th = s->texture[t], td = own ? g_st_td[t] : h->tex[t].rq_data, tf = own ? g_st_tf[t] : h->tex[t].rq_format;   /* rev 2: the words that were checked, not read again */
        if (own) { tp[0] = th; tp[1] = td; tp[2] = tf; tp += SE_TW; szd |= tf ^ h->tex[t].rq_format; }
        g_se.th[t] = th; g_se.td[t] = td; g_se.tf[t] = tf;
    }
    if (tm) { g_st_join++; g_st_stages += np; g_st_join_s += szd != 0u; }
    g_se_vm = m;
    if (g_se.mode == SE_VERIFY) { m->chk = se_rows_hash(&s->vsc[0][0], m, SE_TP(m)); m->ichk = se_idx_hash(idx, count); }
    float *q = (float *)(void *)tp;
    for (uint32_t r = 0; r < nr; ++r, q += 4) vst1q_f32(q, vld1q_f32(s->vsc[lo + r]));
    g_se.end = end1; g_se.res = need;
    s->vsc_dirty_lo = 192; s->vsc_dirty_hi = 0;   /* sent, as a record's are */
    return 1;
}

static __attribute__((noinline)) void sd_say(const char *what, unsigned a, unsigned b)
{
    g_sd_bad++; g_sd_tot_bad++;
    if (g_sd_told++ < 16) RLOG("[fail] draw series door: %s (%08X, %08X; vs program %08X, frame %u)\n", what, a, b, xd3d_state.vs_program, g_frame);
}
/* VERIFY: the door had said yes and foretold the member; se_pre has now decided the same draw by itself */
static __attribute__((noinline)) void sd_check(unsigned why)
{
    const se_mem_t *m = g_se_vm, *p = &g_sd.m;
    g_sd.armed = 0; g_sd_chk++; g_sd_tot++;
    if (why == SE_R_ROOM || why == SE_R_CAP) return;   /* the door asks for the same room when it appends */
    if (why != SE_JOIN) { sd_say("today's path does not join this draw (reason, held vs)", why, g_se.vs); return; }
    if (m->idx != p->idx || m->count != p->count || m->base != p->base || m->sdata != p->sdata) sd_say("the member's own words", p->count, m->count);
    else if (m->lo != p->lo || m->n != p->n) sd_say("the range of the rows", p->lo | (uint32_t)p->n << 16, m->lo | (uint32_t)m->n << 16);
    else if (m->tm != p->tm || memcmp(SE_TP(m), g_sd.tp, (size_t)SE_PC(m->tm) * (4u * SE_TW))) sd_say("its own textures (gxm80)", p->tm, m->tm);
    else if (se_rows_hash(&xd3d_state.vsc[0][0], m, SE_TP(m)) != g_sd.hash || memcmp(SE_ROWS(m), &xd3d_state.vsc[m->lo & 255u][0], (size_t)m->n * 16u)) sd_say("the constant rows", m->lo, m->n);
}
/* THE DOOR. The caller is dpl_drawrun_hle.c's run loop, in place of 0x269DF0: prim, data and count are what that would give DrawIndexedVertices. The caller
 * answers for the state (the same key as the draw before it in the same run, nothing else set in between); this looks at what the key does not hold - the draw's
 * own words, the buffer, the textures' contents (streamed by the game thread while the region runs) - and at a few words that the key does hold: a difference
 * there is a [fail] line, the key is wrong. Combiner registers written since the last draw (D3DDevice_SetPixelShaderConstant between two members: the game does
 * that) are no fault, gxm77: refused and counted, the D3D call sends them. 1: the draw is done. 0: nothing happened, the caller makes its D3D call. VERIFY: always 0, and that call is compared */
int dpl_series_door = 2;                 /* SERIES DOOR (exported; 0 OFF, 1 VERIFY, 2 ON; the Port's menu row). The caller looks at it too, before it gets the index pointer */
int xd3d_r_member(uint32_t prim, uint32_t data, uint32_t count)
{
    const int sw = dpl_series_door;
    if (!sw) return 0;
    const rdraw_t *h = g_se.d;
    xd3d_state_t *s = &xd3d_state;
    if (!dpl_render_rg_busy || !rg_thread()) return 0;
    if (__builtin_expect(g_sd.armed, 0)) { g_sd.armed = 0; if (dpl_draw_series >= SE_VERIFY) { g_sd_chk++; g_sd_tot++; sd_say("the draw it foretold was never recorded", g_sd.m.count, 0); } }
    if (!h || !g_se_in || !g_se.ring) { g_sd_why[SD_OPEN]++; return 0; }
    {   const int ds = dpl_draw_series;              /* gxm81: the held record must be of the mode the switch names now (se_pre's mapping); with the switch
                                                    * OFF xd3d_r_draw records without se_pre: no member, and no VERIFY check left armed for it */
        if (ds <= 0 || (ds >= SE_ON ? SE_ON : ds == SE_VERIFY ? SE_VERIFY : SE_COUNT) != g_se.mode) { g_sd_why[SD_SET]++; return 0; } }
    if (g_census_on || g_rlog > 0 || dpl_draw_merge != g_mg_mode || g_vsc_full || g_draw_index >= g_draw_hi) { g_sd_why[SD_SET]++; return 0; }
    {   const uint32_t key = (s->vs_program ^ g_se.vs) | (s->ps_def ^ h->def) | (s->texture[0] ^ g_se.th[0]) | (s->texture[1] ^ g_se.th[1])   /* gxm80: the last draw's */
                           | (s->texture[2] ^ g_se.th[2]) | (s->texture[3] ^ g_se.th[3]);
        if (__builtin_expect((key | (uint32_t)(s->ps_dirty != 0)) != 0u, 0)) {
            if (!key) { g_sd_why[SD_PSC]++; return 0; }
            g_sd_why[SD_KEY]++; sd_say("the caller's key holds, the state differs (tripwire: def, texture 0)", s->ps_def ^ h->def, s->texture[0] ^ h->tex[0].rq_h); return 0; } }
    if (prim != g_se.prim || !count || !s->stream_vb[0] || ((s->stream_stride[0] ^ h->l_stride[0]) | (s->vaf ^ h->l_vaf) | (h->l_sbound & 0xEu))   /* (a buffer brings its stride and its format; streams 1..3: not here) */
#if DPL_N14
        || s->vsc_ntag
#endif
        ) { g_sd_why[SD_KIND]++; return 0; }
    uint32_t dif = 0, p8 = 0;
    for (unsigned t = 0; t < 4; ++t) {
        const uint32_t th = s->texture[t];
        if (!th) continue;
        const rtex_t *o = &h->tex[t];
        const uint32_t *w = (const uint32_t *)X_G(th);   /* (the first member was held: its header lies in one page, se_match's rule, or no draw joins it) */
        if (!o->rq || (th & 0xFFFu) > 0x1000u - 20u) { dif = 1; break; }
        dif |= (w[1] ^ g_se.td[t]) | (w[3] ^ g_se.tf[t]) | (w[4] ^ o->rq_size);   /* gxm80: g_se.td / tf = the first's Data and format words, or the member's own that let this header in */
        p8 |= (uint32_t)(X_FMT_FORMAT(w[3]) == 0x0Bu) << t;
    }
    for (; p8 && !dif; p8 &= p8 - 1u) { const unsigned t = (unsigned)__builtin_ctz(p8); dif = palette_for(t) != h->tex[t].rq_pal; }
    if (dif) { g_sd_why[SD_TEX]++; return 0; }
    const uint16_t *idx = (const uint16_t *)guest_span(data, count * 2u);
    if (!idx) { g_sd_why[SD_KIND]++; return 0; }
    const uint32_t hi = s->vsc_dirty_hi > 192u ? 192u : s->vsc_dirty_hi, nr = s->vsc_dirty_lo < hi ? hi - s->vsc_dirty_lo : 0u;
    if (__builtin_expect(sw == 1, 0)) {
        se_mem_t *m = &g_sd.m;
        m->idx = idx; m->count = count; m->base = s->index_base; m->sdata = X_M32(s->stream_vb[0] + 4);
        m->lo = (uint16_t)s->vsc_dirty_lo; m->n = (uint16_t)nr; m->chk = m->ichk = 0; m->tm = 0;
        for (unsigned t = 0, k = 0; t < 4; ++t) if (s->texture[t] != h->tex[t].rq_h) { m->tm |= 1u << t; g_sd.tp[k++] = s->texture[t]; g_sd.tp[k++] = g_se.td[t]; g_sd.tp[k++] = g_se.tf[t]; }   /* gxm80 */
        g_sd.hash = se_rows_hash(&s->vsc[0][0], m, g_sd.tp); g_sd.armed = 1;
        return 0;
    }
    for (unsigned t = 0; t < 4; ++t) { g_st_td[t] = g_se.td[t]; g_st_tf[t] = g_se.tf[t]; }   /* gxm80 rev 2: se_append carries the words the door compared (w[1] == g_se.td, w[3] == g_se.tf), not read again */
    if (g_se.n >= SE_CAP || !se_append(idx, count)) { g_sd_why[SD_ROOM]++; return 0; }
    g_se.n++; g_sd_n++;
    g_se_joins++; g_se_rows += nr; g_se_norow += nr == 0u;      /* from here on the counts xd3d_r_draw and se_pre keep for a joined draw */
    if (g_se_si < 256u && g_se_vs[g_se_si] != 0xFFFFu) g_se_vs[g_se_si]++;
    g_draw_index++; g_stats_draws++; g_stats_tris += count / 3u;
    g_lidx_late++; g_lidx_bytes += count * 2u; g_rec_late++; g_psc_same++;
    return 1;
}

/* xd3d_r_draw before its record (switch on): -1 the draw joined (done: no record of its own), else what se_commit gets: 0 not a draw
 * this file may look at, 1 a record that may become a first member, 2 COUNT: it would have joined, 3 VERIFY: it joined, and its own full
 * record is built in g_se_side (xd3d_r_draw asks se_begin for the memory) */
static int se_pre(const dpl_vs_source *src, uint32_t fnv, uint32_t def, uint32_t prim, int indexed, uint32_t zbit, uint32_t count, uint32_t data)
{
    if (g_mg_mode || !g_rthread || rt_direct() || !dpl_render_rg_busy || !rg_thread()) return 0;   /* the region thread, in a region: the only
                                                       * thread that records then, so nobody else's draw can land in its held record */
    const uint8_t mode = dpl_draw_series >= SE_ON ? SE_ON : dpl_draw_series == SE_VERIFY ? SE_VERIFY : SE_COUNT;
    if (mode == SE_VERIFY && !g_se_side && !(g_se_side = (uint8_t *)malloc(SE_SIDE))) { RONCE("[fail] draw series verify: no %u B: nothing joins\n", SE_SIDE); return 0; }
    if (mode != g_se.mode) { if (g_se.d && g_se.ring) se_flush(); g_se.d = NULL; g_se.n = 0; g_se.mode = mode; g_sd.armed = 0; }
    const uint64_t t0 = dpl_gxm_prof && mode == SE_ON && !(++g_se_tseq & 15u) ? sceKernelGetProcessTimeWide() : 0u;
    unsigned why = se_match(src, fnv, def, prim, indexed, zbit, count);
    const uint16_t *idx = NULL;
    const uint32_t hi = xd3d_state.vsc_dirty_hi > 192u ? 192u : xd3d_state.vsc_dirty_hi, nr = xd3d_state.vsc_dirty_lo < hi ? hi - xd3d_state.vsc_dirty_lo : 0u;   /* (se_append clears them) */
    if (why == SE_JOIN) {
        if (g_se.n >= SE_CAP) why = SE_R_CAP;
        else if (!(idx = (const uint16_t *)guest_span(data, count * 2u)) || !xd3d_state.stream_vb[0]) why = SE_R_KIND;
        else if (mode != SE_COUNT && !se_append(idx, count)) why = SE_R_ROOM;
    }
    if (__builtin_expect(g_sd.armed, 0)) sd_check(why);     /* gxm75 VERIFY */
    g_se_si = (uint16_t)(src - dpl_vs_sources);
    if (why != SE_JOIN) { g_se_why[why]++; return 1; }
    g_se_in = 1;                     /* gxm75 (COUNT holds nothing in the ring: the door looks at that) */
    g_se.n++; g_se_joins++; g_se_rows += nr; g_se_norow += nr == 0u;
    {   const unsigned si = (unsigned)(src - dpl_vs_sources); if (si < 256u && g_se_vs[si] != 0xFFFFu) g_se_vs[si]++; }
    if (mode != SE_ON) return mode == SE_COUNT ? 2 : 3;
    g_lidx_late++; g_lidx_bytes += count * 2u; g_rec_late++;   /* recside.inc's counts, as its own record's */
    g_psc_same++;
    g_zcl_pre.ok = 0;                /* the head's depth window: taken by state_capture when there is a record */
    if (t0) { g_se_tus += sceKernelGetProcessTimeWide() - t0; g_se_tn++; }
    return -1;
}

/* a record other draws may join */
static int se_kind(const rdraw_t *d, uint32_t prim, int indexed)
{
    if (!indexed || (prim != 5u && prim != 6u) || d->late != 1 || d->lidx != 1 || d->dkind != 2 || !d->setup_rt || !d->defer || d->vchk_off
        || !d->vsc_delta || d->up_off || !(d->l_sbound & 1u) || g_census_on || g_rlog > 0) return 0;
    return !(d->tex[0].rq_glr | d->tex[1].rq_glr | d->tex[2].rq_glr | d->tex[3].rq_glr);   /* gxm31's targets: never */
}
static int g_se_now;                 /* se_pre's answer for the draw being recorded; 0 again when it is done (se_commit, DSKIP, joined). A global and not a local of
                                      * xd3d_r_draw: with the switch OFF the draw path then only loads it */
static const char *se_check(const rdraw_t *d);
static const char se_rewr[] = "the game rewrote a texture header under the draw";   /* gxm104: se_check's answer, not a fault of the join */
/* xd3d_r_draw's record memory: the ring's, or VERIFY's side buffer for a member (a late-index record is < 6 KB) */
static inline uint8_t *se_begin(int se, uint32_t bytes) { return se == 3 && bytes <= SE_SIDE ? g_se_side : rq_begin(bytes); }
/* xd3d_r_draw's end in place of rq_commit */
static __attribute__((noinline)) void se_commit(rdraw_t *d, uint32_t prim, int indexed)
{
    const int se = g_se_now;
    g_se_now = 0;
    if (se == 3) {                                     /* VERIFY: it joined; d is its own record, built aside: compared, not committed */
        const char *why = (uint8_t *)d != g_se_side ? "its size" : se_check(d);
        g_se_chk++; g_se_tot++;
        if (why == se_rewr) {                          /* gxm104: the member holds the words that were checked; its own record, made later, the new ones. Counted apart */
            static unsigned told;
            if (told++ < 4) RLOG("draw series verify: member %u (vs %08X, frame %u): %s (between the check and the draw's own record; not a fault of the join)\n", g_se.n, d->vsva, g_frame, why);
            g_se_rewr++;
        } else if (why) {
            g_se_bad++; g_se_tot_bad++;
            if (g_se_told++ < 16)
                RLOG("[fail] draw series verify: member %u (prim %u, %u indices, vs %08X, ps %08X, frame %u) differs in %s: it must not join\n",
                     g_se.n, (unsigned)prim, (unsigned)d->n, d->vsva, d->def, g_frame, why);
        }
        return;
    }
    if (se == 2) { rq_commit(exec_draw); g_se.head = g_rq_head; return; }   /* COUNT: it would have joined; its own record goes as always */
    if (!g_se.ring) se_run_end();
    g_se.d = NULL; g_se.n = 0; g_se_in = 0;
    static unsigned rawn;                              /* its own count: the 5 s report zeroes the g_se_* statistics */
    if (g_se_raw >= 0 && !(rawn++ & 4095u)) se_raw_check();
    if (g_se_raw < 0 || !se_kind(d, prim, indexed)) { rq_commit(exec_draw); return; }
    g_se.prim = (uint8_t)prim; g_se.ring = g_se.mode != SE_COUNT; g_se_first_n++;
    memcpy(g_se.sr, (const uint8_t *)&xd3d_state + MG_R0, sizeof g_se.sr);
    {   const uint8_t *g = (const uint8_t *)X_G(SE_G_TSS);
        for (unsigned t = 0; t < 4; ++t) if (d->tex[t].rq_h) {
            vst1q_u32(&g_se.tss[t][0], vld1q_u32((const uint32_t *)(const void *)(g + t * 128u))); vst1q_u32(&g_se.tss[t][4], vld1q_u32((const uint32_t *)(const void *)(g + t * 128u + 16u))); }
        memcpy(g_se.fog_rs, g + (SE_G_FOG - SE_G_TSS), sizeof g_se.fog_rs); }
    g_se.fog = xd3d_state.fog_color; g_se.cmode = xd3d_state.const_mode;
    for (unsigned t = 0; t < 4; ++t) { g_se.th[t] = d->tex[t].rq_h; g_se.td[t] = d->tex[t].rq_data; g_se.tf[t] = d->tex[t].rq_format; }   /* gxm80 */
    if (g_se.ring) { g_se.d = d; g_mg_open = d; g_se.res = g_rq_res; g_se.end = SE_AT(d); g_se.vs = xd3d_state.vs_program; g_se_in = 1; return; }   /* held */
    memcpy(&g_se_first, d, sizeof g_se_first); g_se.d = &g_se_first;   /* before the commit: after it the render thread writes the record */
    rq_commit(exec_draw);
    g_se.head = g_rq_head;
}
/* VERIFY: the draw's own full record d against the first member's (still held, not yet the render thread's) and against its 24 bytes + rows. The first field
 * that differs (NULL: none) */
static const char *se_check(const rdraw_t *d)
{
    const rdraw_t *s = g_se.d;
    const se_mem_t *m = g_se_vm;
    if (!s) return "nothing held";
#define SC(f) if (memcmp(&s->f, &d->f, sizeof d->f)) return #f
    SC(setup_rt); SC(fnv); SC(def); SC(vsva); SC(at); SC(late); SC(lidx); SC(l_sbound); SC(l_inputs); SC(l_vaf); SC(l_stride);
    SC(st); SC(fog); SC(fogp); SC(atest); SC(rect); SC(mode); SC(dkind); SC(defer); SC(indexed); SC(bgra); SC(odd); SC(up_off); SC(vsc_delta);
#undef SC
    const uint32_t *tp = SE_TP(m);
    for (unsigned t = 0; t < 4; ++t) {
        const rtex_t *a = &s->tex[t], *b = &d->tex[t];
        uint32_t ah = a->rq_h, ad = a->rq_data, af = a->rq_format;   /* gxm80: a stage of its own: the member's words */
        if (m->tm >> t & 1u) { ah = tp[0]; ad = tp[1]; af = tp[2]; tp += SE_TW; }
        {   const uint32_t *w = g_st_hw[t];          /* gxm104: the header's words se_match tested for this draw. They are what the member stands on, and the header changed since: */
            if (ah && ah == b->rq_h && ad == w[1] && af == w[3] && a->rq_size == w[4] && ((ad ^ b->rq_data) | (af ^ b->rq_format) | (w[4] ^ b->rq_size)) != 0u) return se_rewr; }
        if (a->rq != b->rq || a->rq_glr != b->rq_glr || ah != b->rq_h || ad != b->rq_data || af != b->rq_format
            || a->rq_size != b->rq_size || (b->movie != NULL) != (a->movie != NULL)) return "texture";
        if (memcmp(a->rq_ts, b->rq_ts, sizeof a->rq_ts)) return "sampler";
        if (a->rq_pal != b->rq_pal) return "palette";
    }
    for (unsigned st = 1; st < 4; ++st) if ((s->l_sbound & (1u << st)) && s->l_sdata[st] != d->l_sdata[st]) return "stream data";
    for (unsigned r = 0; r < 16; ++r) if ((d->l_inputs & (1u << r)) && memcmp(s->l_cur[r], d->l_cur[r], 16)) return "input register";
    if (d->vsc_tok_n) return "n14 token";
    if (d->psc_mode != 2 && memcmp((const uint8_t *)d + d->psc_off, g_psc_last, sizeof g_psc_last)) return "combiner constants";
    if (m->idx != d->idx || m->count != (uint32_t)d->n) return "member indices";
    if (m->base != d->first) return "member index base";
    if (m->sdata != d->l_sdata[0]) return "member stream 0";
    if (m->n != d->vsc_n || (d->vsc_n && m->lo != d->vsc_lo)) return "member row range";
    if (memcmp(SE_ROWS(m), (const uint8_t *)d + d->vsc_off, (size_t)d->vsc_n * 16u)) return "member rows";
    return NULL;
}

static __attribute__((noinline)) void se_report(double fr)     /* from mg_report (recside.inc's 5 s lines) */
{
    if (fr > 0 && (dpl_series_door == 1 || (g_sd_n | g_sd_chk | g_sd_why[SD_OPEN] | g_sd_why[SD_SET] | g_sd_why[SD_KIND] | g_sd_why[SD_KEY] | g_sd_why[SD_TEX] | g_sd_why[SD_ROOM] | g_sd_why[SD_PSC]) != 0u)) {   /* gxm75: first, so that it shows with DRAW SERIES idle too */
        RLOG("  DRAW SERIES DOOR: %.1f members a frame through it; back to the D3D call: no open series %.1f, settings %.1f, own words or buffer %.1f, THE KEY %.1f%s, texture rewritten %.1f, no room %.1f, pixel constant set %.1f\n",
             g_sd_n / fr, g_sd_why[SD_OPEN] / fr, g_sd_why[SD_SET] / fr, g_sd_why[SD_KIND] / fr, g_sd_why[SD_KEY] / fr, g_sd_why[SD_KEY] ? " [fail]" : "", g_sd_why[SD_TEX] / fr, g_sd_why[SD_ROOM] / fr, g_sd_why[SD_PSC] / fr);
        if (dpl_series_door == 1 || g_sd_chk) RLOG("  DRAW SERIES DOOR VERIFY: %u members checked, %u differences; so far %u, %u differences%s\n", g_sd_chk, g_sd_bad, g_sd_tot, g_sd_tot_bad, g_sd_chk ? "" : " [nothing checked: not a pass]");
        memset(g_sd_why, 0, sizeof g_sd_why); g_sd_n = g_sd_chk = g_sd_bad = 0;
    }
    if (fr > 0 && ((dpl_series_tex && dpl_draw_series > 0) || g_st_join || g_st_would || g_st_would_s || g_st_fit || g_str.rb || g_str.ms)) {   /* gxm80 (rev 2: not while DRAW SERIES is OFF) */
        static const char *const tn[4] = { "OFF", "COUNT", "ON", "ON + SIZE" };
        RLOG("  SERIES TEXTURE (gxm80) %s: %.1f members a frame with a texture of their own (%.1f stages; %.1f members with another size, gxm104); COUNT would let in %.1f, and %.1f more with another size; a texture it could carry %.1f, of those refused by"
             " another compare (samplers / states / fog ...) %.1f; texture refused: colour format %.1f, size / mips %.1f, kind %.1f, ours (target / movie) %.1f;"
             " render thread: stages bound to a member's texture %.1f, bound back %.1f, short ways that sent the slots %.1f\n",
             tn[dpl_series_tex & 3], g_st_join / fr, g_st_stages / fr, g_st_join_s / fr, g_st_would / fr, g_st_would_s / fr, g_st_fit / fr,
             (g_st_fit > g_st_end ? g_st_fit - g_st_end : 0u) / fr, g_st_why[ST_FMT] / fr, g_st_why[ST_SIZE] / fr, g_st_why[ST_KIND] / fr, g_st_why[ST_OURS] / fr,
             g_str.rb / fr, g_str.bb / fr, g_str.ms / fr);
        g_st_join = g_st_stages = g_st_would = g_st_fit = g_st_end = g_st_join_s = g_st_would_s = 0; memset(g_st_why, 0, sizeof g_st_why);
        g_str.rb = g_str.bb = g_str.ms = 0;           /* (the render thread's counts: zeroed here as g_ser's are, statistics only) */
    }
    if (fr <= 0 || (dpl_draw_series != SE_VERIFY && !g_se_first_n && !g_se_joins && !g_ser.xn && !g_ser.xfull)) return;
    static const char *const mn[4] = { "OFF", "COUNT", "VERIFY", "ON" };
    RLOG("  DRAW SERIES %s (gxm69, the draw core's regions): %.1f draws a frame %s the one before, in %.1f runs (after the first: 1 %.1f, 2-3 %.1f, 4-15 %.1f, 16+ %.1f; "
         "longest run %u), %.1f first members, %.1f constant rows a join, %.1f joins with none\n", mn[g_se.mode & 3u], g_se_joins / fr, g_se.mode != SE_COUNT ? "joined" : "would join",
         g_se_runs / fr, g_se_len[0] / fr, g_se_len[1] / fr, g_se_len[2] / fr, g_se_len[3] / fr, g_se_longest, g_se_first_n / fr,
         g_se_joins ? (double)g_se_rows / g_se_joins : 0.0, g_se_norow / fr);
    RLOG("  DRAW SERIES, not joined a frame: nothing held %.1f, kind %.1f, program %.1f, pixel shader %.1f, token %.1f, stream %.1f, state %.1f, "
         "fog / mode %.1f, texture %.1f, sampler %.1f, palette %.1f, combiner constants %.1f, input register %.1f, no room %.1f, cap of %u %.1f\n",
         g_se_why[SE_R_NONE] / fr, g_se_why[SE_R_KIND] / fr, g_se_why[SE_R_PROG] / fr, g_se_why[SE_R_PS] / fr, g_se_why[SE_R_TOKEN] / fr,
         g_se_why[SE_R_STREAM] / fr, g_se_why[SE_R_STATE] / fr, g_se_why[SE_R_FOG] / fr, g_se_why[SE_R_TEX] / fr, g_se_why[SE_R_SAMP] / fr,
         g_se_why[SE_R_PAL] / fr, g_se_why[SE_R_PSC] / fr, g_se_why[SE_R_CUR] / fr, g_se_why[SE_R_ROOM] / fr, SE_CAP, g_se_why[SE_R_CAP] / fr);
    char line[320]; unsigned o = (unsigned)snprintf(line, sizeof line, "  DRAW SERIES, joins a frame by vertex program:"), any = 0;
    for (unsigned k = 0; k < 8u && o + 32u < sizeof line; ++k) {
        unsigned b = 0;
        for (unsigned i = 1; i < 256u; ++i) if (g_se_vs[i] > g_se_vs[b]) b = i;
        if (!g_se_vs[b]) break;
        o += (unsigned)snprintf(line + o, sizeof line - o, " %08X %.1f", (unsigned)dpl_vs_sources[b].va, g_se_vs[b] / fr);
        g_se_vs[b] = 0; any = 1;
    }
    if (any) RLOG("%s\n", line);
    if (g_ser.xn || g_ser.xfull)
        RLOG("  DRAW SERIES, render thread: %.1f members a frame the short way, %.1f the whole way (the run's draw before it was dropped or not ready)%s\n", g_ser.xn / fr, g_ser.xfull / fr,
             dpl_atest_elide ? " (ALPHA TEST ELISION is on: always the whole way)" : "");
    if (g_se_tn || g_ser.xl)
        RLOG("  DRAW SERIES, timed (profiler on): a join %.2f us of the draw core (1 in 16), a member %.2f us of the render thread (clock reads included)\n",
             g_se_tn ? (double)g_se_tus / g_se_tn : 0.0, g_ser.xl ? (double)g_ser.xus / g_ser.xl : 0.0);
    if (dpl_draw_series == SE_VERIFY || g_se_chk || g_ser.rchk) {   /* one line: what VERIFY checked and how many differences all three checks found */
        static unsigned lay_chk, lay_bad;            /* the GPU layer's counts at the last line (only VERIFY moves them) */
        const unsigned lc = xgl_more_chk, lb = xgl_more_bad, bad = g_se_bad + g_ser.rbad + (lb - lay_bad), tot = g_se_tot_bad + g_ser.rtot_bad + lb;
        RLOG("  DRAW SERIES VERIFY: %u members checked, %u differences; so far %u / %u checked (draw core / render thread), %u differences%s; the short way %u (checked / differences: draw core %u / %u, render thread %u / %u, GPU layer %u / %u)\n",
             g_se_chk, bad, g_se_tot, g_ser.rtot, tot, !g_se_chk || !g_ser.rchk ? " [nothing checked: not a pass]" : lc == lay_chk ? " [no member went the short way: not a pass]" : "", lc - lay_chk, g_se_chk, g_se_bad, g_ser.rchk, g_ser.rbad, lc - lay_chk, lb - lay_bad);
        lay_chk = lc; lay_bad = lb;
        if (g_se_rewr) RLOG("  DRAW SERIES VERIFY: %u members whose texture header the game rewrote under the draw (not a fault of the join, not in the counts above)\n", g_se_rewr);   /* gxm104 */
        g_se_rewr = 0;
    }
    memset(g_se_why, 0, sizeof g_se_why); memset(g_se_len, 0, sizeof g_se_len); memset(g_se_vs, 0, sizeof g_se_vs);
    g_se_joins = g_se_runs = g_se_first_n = g_se_longest = g_se_rows = g_se_norow = g_se_chk = g_se_bad = g_ser.rchk = g_ser.rbad = g_se_tn = g_ser.xn = g_ser.xfull = g_ser.xl = 0;
    g_se_tus = g_ser.xus = 0;
}

#else   /* SERIES_RT: the render thread, after exec_draw */

/* the member's fields into the first member's record (its rows are in g_vsc_rt already) */
static void se_take(rdraw_t *d, const se_mem_t *m)
{
    d->idx = m->idx; d->n = (GLsizei)m->count; d->vcount = m->count; d->first = m->base; d->l_sdata[0] = m->sdata;
}
/* VERIFY, the render thread: what the whole way would have. One [fail] line a difference */
static void se_rt_say(const rdraw_t *d, const char *why)
{
    g_ser.rbad++; g_ser.rtot_bad++;
    if (g_ser.rtold++ < 16) RLOG("[fail] draw series verify, render thread: a member (vs %08X, %u indices) differs in %s\n", d->vsva, (unsigned)d->n, why);
}
/* after its rows were taken and its fields put into d */
static __attribute__((noinline)) void se_rt_check(const rdraw_t *d, const se_mem_t *m, uint32_t key0, const rtex_t *tex0, int shortway)   /* (gxm80: tex0 = the member's own requests) */
{
    g_ser.rchk++; g_ser.rtot++;
    if (d->idx != m->idx || (uint32_t)d->n != m->count || d->first != m->base || d->l_sdata[0] != m->sdata) se_rt_say(d, "its own fields");
    if (se_rows_hash(&g_vsc_rt[0][0], m, SE_TP(m)) != m->chk) se_rt_say(d, "its words or the constant rows");
    if (se_idx_hash(m->idx, m->count) != m->ichk) se_rt_say(d, "indices (the game wrote them since the call)");
    if (!shortway) return;
    const program_t *p = draw_prog(d);                 /* the run's own entry, not a look-up: that would ask the switches of now */
    if (!p || p->prog != d->prog || p->vs_fnv != d->fnv || p->ps_va != d->def || p->bgra != d->bgra || p->swap != d->swap_rt || p->odd != d->odd || p->at != key0) se_rt_say(d, "program");
    if (d->tex[0].rq | d->tex[1].rq | d->tex[2].rq | d->tex[3].rq) se_rt_say(d, "textures (this run's were never bound)");   /* bind_texture clears rq */
    {   const rstate_t *o = &d->st;                    /* what state_apply last gave the GPU layer */
        if (!g_gs.valid || g_gs.blend != o->blend || (o->blend && (g_gs.bsrc != o->bsrc || g_gs.bdst != o->bdst || g_gs.beq != o->beq)) || g_gs.depth != o->depth
            || (o->depth && g_gs.dfunc != o->dfunc) || g_gs.dmask != o->dmask || g_gs.cmask != o->cmask || g_gs.cull != o->cull || (o->cull && g_gs.front != o->front)
            || g_gs.po != o->po || (o->po && (g_gs.pof != o->pof || g_gs.pou != o->pou)) || g_gs.stencil != o->stencil
            || (o->stencil && (g_gs.sfunc != o->sfunc || g_gs.sref != o->sref || g_gs.srmask != o->srmask || g_gs.swmask != o->swmask || memcmp(g_gs.sop, o->sop, sizeof o->sop) || g_gs.two != o->two))   /* gxm105: two */
            || memcmp(g_gs.vp, o->vp, sizeof o->vp) || g_gs.dr[0] != o->dr[0] || g_gs.dr[1] != o->dr[1]) se_rt_say(d, "render state"); }
    for (unsigned t = 0; t < 4; ++t) {                 /* its own request bound again, as a full draw would: the unit must hold the same descriptor already. The GPU */
        rtex_t c = tex0[t];                            /* layer then compares the units with the slots GXM has (more_check) */
        if (c.rq) bind_texture(t, &c);
        const GLenum tg = c.kind ? c.target : GL_TEXTURE_2D;
        glActiveTexture(GL_TEXTURE0 + t);
        const SceGxmTexture was = *vglGetGxmTexture(tg);
        exec_tex(t, &c);
        glActiveTexture(GL_TEXTURE0 + t);
        if (memcmp(&was, vglGetGxmTexture(tg), sizeof was)) se_rt_say(d, "a texture unit (it held another texture)");
    }
    glActiveTexture(GL_TEXTURE0);
}
/* the short way's inputs, right before resolve_inputs, against late_build's own */
static void se_rt_inputs(const rdraw_t *d)
{
    rattr_t t[16]; uint8_t n = 0;
    int ok = late_build(d, t, &n) && n == d->nattr;
    for (unsigned i = 0; ok && i < n; ++i) {
        const rattr_t *a = &d->attr[i], *b = &t[i];
        ok = a->kind == b->kind && a->r == b->r && (a->kind == 1 ? !memcmp(a->v, b->v, sizeof a->v)
             : a->gaddr == b->gaddr && a->stride == b->stride && a->offset == b->offset && a->gfmt == b->gfmt && a->stream == b->stream);
    }
    if (!ok) se_rt_say(d, "inputs");
}
/* one later member the short way: the draw right before it was submitted directly with the same program, textures and state. at0 / n0:
 * the inputs as late_build made them (kind 1 / 4). 0: not submitted - the caller draws it the whole way */
static int se_short(rdraw_t *d, uint8_t *pl, const rattr_t *at0, unsigned n0, int check)
{
    GP_DRAW_BEGIN();
    g_sp_on = 0;                                       /* gxm62: members are not sub-split (no setup stage of their own) */
    const float *vc = &g_vsc_rt[0][0];
    bd_draw_begin();
    for (unsigned i = 0; i < n0; ++i) {                /* the last member's made inputs back to "to make" */
        if (at0[i].kind != 4) continue;
        rattr_t *a = &d->attr[i];
        a->kind = 4; a->offset = at0[i].offset; a->ptr = NULL; a->size = 0;
        a->gaddr = at0[i].stream == 0 ? 0x80000000u | d->l_sdata[0] : at0[i].gaddr;
    }
    if (check) se_rt_inputs(d);
    GP_T(GP_SETUP);
    if (!resolve_inputs(d)) { g_fs[1]++; return 1; }
    GP_T(GP_INPUTS);
    if (g_bd_on && bd_test(d, vc)) {
        if (g_bd_on == 1) { g_fs[2]++; return 1; }
        if (g_bd_on == 2 && dpl_bd_wdtime) wd_start(1);   /* gxm85 WOULD-DROP TIME (COUNT) */
    }
    GP_T(GP_TEXMAKE);
    if (!gxd_xgl(d, vc, pl, check ? 2 : 1)) { if (g_wd_t0) { g_wd_t0 = 0; g_wd_lost++; } return 0; }   /* (gxm85: given back) */
    if (g_vcd_on && d->u_c >= 0 && d->c_n > 0) vcd_fold(vc, d->c_n);
    if (dpl_gxm_prof && d->u_c >= 0 && d->c_n > 0) { const program_t *pp = draw_prog(d); vu_draw(d->prog, pp && prog_um(pp) ? prog_um(pp) : d->c_n); }
    GP_T(GP_SUBMIT); GP_DRAWN(1);
    wd_end();                                          /* gxm85 */
    return 1;
}
/* gxm80: the member's own requests: the first member's, with its own words over theirs (VERIFY and the whole way) */
static void se_mtex(rtex_t *mt, const rtex_t *tex0, const se_mem_t *m)
{
    memcpy(mt, tex0, 4u * sizeof *mt);
    const uint32_t *tp = SE_TP(m);
    for (uint32_t b = m->tm; b; b &= b - 1u, tp += SE_TW) { const unsigned t = (unsigned)__builtin_ctz(b); mt[t].rq_h = tp[0]; mt[t].rq_data = tp[1]; mt[t].rq_format = tp[2]; }
}
/* gxm80: before a member's short way: each stage whose bound texture is not the member's own is bound as the whole way would (bind_texture +
 * exec_tex). *bm / bw: the stages bound to a member's own texture (not the first member's) and its words. 1: something was bound. tex0: the first
 * member's requests; only the stages that are bound are copied (gxm104) */
static int se_rebind(const rtex_t *tex0, const se_mem_t *m, uint32_t *bm, uint32_t (*bw)[SE_TW])
{
    int any = 0;
    const uint32_t *tp = SE_TP(m);
    for (uint32_t b = m->tm | *bm; b; b &= b - 1u) {
        const unsigned t = (unsigned)__builtin_ctz(b);
        const uint32_t own = m->tm >> t & 1u, was = *bm >> t & 1u, *w = tp;
        if (own) tp += SE_TW;
        if (own && was && bw[t][0] == w[0] && bw[t][1] == w[1] && bw[t][2] == w[2]) continue;
        rtex_t c = tex0[t];
        if (own) { c.rq_h = w[0]; c.rq_data = w[1]; c.rq_format = w[2]; }
        if (c.rq) bind_texture(t, &c);
        exec_tex(t, &c);
        if (own) { *bm |= 1u << t; bw[t][0] = w[0]; bw[t][1] = w[1]; bw[t][2] = w[2]; g_str.rb++; } else { *bm &= ~(1u << t); g_str.bb++; }
        any = 1;
    }
    if (any) glActiveTexture(GL_TEXTURE0);
    return any;
}
static void exec_series(uint8_t *pl)
{
    rdraw_t *d = (rdraw_t *)pl;
    const uint32_t at = SE_AT(d), n = ((const se_head_t *)(const void *)(pl + at))->n, key0 = d->at;
    const uint8_t *q = pl + at + sizeof(se_head_t);
    rtex_t tex0[4]; memcpy(tex0, d->tex, sizeof tex0);   /* the requests: bind_texture replaces them by what it bound */
    uint32_t bm = 0, bw[4][SE_TW];                     /* gxm80: the stages bound to a member's own texture, and its words */
    int tx_run = 0;                                    /* gxm80: a texture was bound in this run: from then on every short member has the GPU layer send its slots (only
                                                        * the changed ones go out). Not just the member that bound: one dropped after its bind (BOUNDS DROP) never reached them */
    rattr_t at0[16]; uint8_t n0 = 0;
    const int can = g_gxd && xgl_exec_draw && !dpl_atest_elide && dpl_wall_lights && dpl_floor_lights && !g_garbcheck;
    g_wd_last = 0;                                     /* gxm85: set by exec_draw when the head is found empty in COUNT */
    xgl_drew = 0;                                      /* the layer's own flag, written by this thread only (the profiler's counters are zeroed by the
                                        * presenting thread's 5 s report at any moment: never a signal) */
    exec_draw(pl);
    if (g_wd_last && dpl_bd_wdtime) { g_wd_heads++; g_wd_hmem += n; }   /* gxm85: with DROP its members would go the whole way */
    int sent = can && xgl_drew && d->at == key0 && late_build(d, at0, &n0);   /* the draw before reached sceGxmDraw: its state is set, its
                                        * textures bound (the layer itself knows whether it really drew: xgl_exec_draw's `more`). key0: not elided */
    const uint64_t t0 = dpl_gxm_prof && sent ? sceKernelGetProcessTimeWide() : 0u;
    int whole = 0;                                     /* (its own count: the report zeroes g_ser) */
    for (uint32_t k = 0; k < n; ++k) {
        const se_mem_t *m = (const se_mem_t *)(const void *)q;
        q += sizeof *m + (size_t)SE_PC(m->tm) * (4u * SE_TW);   /* (gxm80: its textures' words) */
        if (m->n) memcpy(&g_vsc_rt[m->lo][0], q, (size_t)m->n * 16u);   /* first of all, as exec_draw: drawn or not */
        q += (size_t)m->n * 16u;
        g_vsc_rows += m->n;
        if (dpl_gxm_prof) vu_span(m->lo, m->n);
        se_take(d, m);
        const int rb = sent && (m->tm | bm) && se_rebind(tex0, m, &bm, bw);   /* gxm80 */
        if (__builtin_expect(m->chk != 0u, 0)) { rtex_t mt[4]; se_mtex(mt, tex0, m); se_rt_check(d, m, key0, mt, sent); }   /* VERIFY: against its own requests */
        tx_run |= rb; xgl_more_tex = tx_run;
        if (sent && se_short(d, pl, at0, n0, m->chk != 0)) { g_str.ms += (unsigned)xgl_more_tex; xgl_more_tex = 0; g_vsc_recs++; g_ser.xn++; continue; }
        xgl_more_tex = 0;
        /* the whole way: the first member was not submitted (its program not ready, dropped by BOUNDS DROP ...), or this one could not go
         * the short way. The record as xd3d_r_draw would have made it: the requests and the key back, its rows taken already */
        se_mtex(d->tex, tex0, m); d->at = key0;
        bm = m->tm; { const uint32_t *tp = SE_TP(m); for (uint32_t b = bm; b; b &= b - 1u, tp += SE_TW) { const unsigned t = (unsigned)__builtin_ctz(b); bw[t][0] = tp[0]; bw[t][1] = tp[1]; bw[t][2] = tp[2]; } }   /* gxm80: what it binds */
        d->vsc_lo = d->vsc_n = 0; d->vsc_tok_n = 0;
        xgl_drew = 0;
        exec_draw(pl);                                 /* (counts g_vsc_recs) */
        sent = can && xgl_drew && d->at == key0 && (n0 || late_build(d, at0, &n0));
        g_ser.xfull++; whole++;
    }
    if (t0 && !whole) { g_ser.xus += sceKernelGetProcessTimeWide() - t0; g_ser.xl += n; }
}
#endif
