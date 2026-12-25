/* gxm/textab.inc (GPU backend 12-23, gxm95 TEXTURE TABLE, research/gpu_textab_1223; the Port's finding of 12-23, R479): which slot of g_tex a guest texture has, and giving
 * unused copies back. The render thread (bind_texture, exec_present).
 *
 * WHAT WAS WRONG. The first slot was ((data >> 6) ^ (format * K)) % 4096: page-aligned textures of one format had 64 first slots, so at most 512 of the 4096 slots. When the
 * 8 places looked at were taken, the first was thrown out even if this frame used it: textures in view evicted each other and were copied again every frame, more the longer
 * the session (~180 KB a frame, 5.8 ms of core 1 at the start spot after 70 minutes). And the search ended at a free slot, so a texture behind one was copied a second time.
 * NOW. The first slot mixes every bit; all 8 places are looked at before a new one is taken; a free one first, else the one unused for longest, never one this frame
 * has used unless all 8 are. The table no longer empties itself by accident, so tex_sweep gives back copies unused for a time once video memory (or names, or slots) runs low. */
static uint32_t g_tex_frame = 1;             /* frames the render thread has shown: g_frame is the game's, and moves on in the middle of a rendered frame */
static unsigned g_tt_replaced, g_tt_inuse, g_tt_again, g_tt_back;   /* for the 5 s line: entries replaced; of those, used by this frame; copies made again unchanged; given back */
static unsigned g_tt_held, g_tt_held_kb;     /* copies held, counted by the last whole sweep */
static uint32_t g_tt_gone[1024][2];          /* copies dropped not long ago: their key and their texels' hash */
static inline uint32_t tex_mix(uint32_t data, uint32_t format) { return (data * 0x9E3779B1u ^ format * 0x85EBCA6Bu) * 0xC2B2AE35u; }
static void tt_gone(const tex_t *t)          /* its copy goes: remembered, so a copy made again unchanged shows in the log */
{
    if (!t->copy || !t->data) return;
    const uint32_t k = tex_mix(t->data, t->format);
    g_tt_gone[k >> 22][0] = k; g_tt_gone[k >> 22][1] = t->hash;
}
static void tt_made(const tex_t *t)          /* a new copy, its hash known */
{
    const uint32_t k = tex_mix(t->data, t->format);
    if (g_tt_gone[k >> 22][0] == k && g_tt_gone[k >> 22][1] == t->hash) { g_tt_again++; g_tt_gone[k >> 22][0] = 0u; }
}
/* the entry of a guest texture (*same = 1), or the slot for it: free, or taken from the entry unused for longest */
static tex_t *tex_slot(uint32_t data, uint32_t format, uint32_t size, int *same)
{
    const unsigned home = tex_mix(data, format) >> 20;       /* TEX_HASH = 4096 */
    tex_t *hole = NULL, *old = NULL;
    for (unsigned k = 0; k < 8u; ++k) {
        tex_t *s = &g_tex[(home + k) % TEX_HASH];
        if (!s->data) { if (!hole) hole = s; continue; }
        if (s->name && s->data == data && s->format == format && s->size == size) { *same = 1; s->used = g_tex_frame; return s; }
        if (!old || g_tex_frame - s->used > g_tex_frame - old->used) old = s;
    }
    *same = 0;
    return hole ? hole : old;
}
/* the slot is about to be filled (bind_texture, a new copy or a changed texture) */
static void tex_claim(tex_t *t, int same)
{
    if (!same && t->data) { g_tt_replaced++; if (t->used == g_tex_frame) g_tt_inuse++; tt_gone(t); }
    t->used = g_tex_frame;
}
static void gpu_free_later(void *p);
/* once a rendered frame: a few slots; a copy unused for `age` frames goes back when memory, names or slots run low, with its names. At most 4 a frame */
static void tex_sweep(void)
{
    static unsigned pos, n, kb;
    ++g_tex_frame;
    const unsigned cd = (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 20), names = TEX_NAMES - g_tex_names_used;
    unsigned age = cd < 12u ? 90u : cd < 20u ? 300u : cd < 32u ? 1800u : ~0u;
    if ((names < 1024u || g_tt_held > 3584u) && age > 300u) age = 300u;
    else if ((names < 3072u || g_tt_held > 3072u) && age > 1800u) age = 1800u;
    for (unsigned k = 0, freed = 0; k < (age <= 300u ? 32u : 16u) && freed < 4u; ++k) {
        tex_t *t = &g_tex[pos];
        if (++pos == TEX_HASH) { g_tt_held = n; g_tt_held_kb = kb; n = kb = pos = 0; }
        if (!t->copy) continue;
        n++; kb += t->bytes >> 10;
        if (t->data && g_tex_frame - t->used <= age) continue;      /* (no data: tex_drop_p8 or a re-point left the copy behind) */
        tt_gone(t);
        gpu_free_later(t->copy);
        t->copy = NULL; t->data = 0; t->name = 0;
        for (unsigned s = 0; s < 4u; ++s) if (t->sname[s]) { g_tex_names[--g_tex_names_used] = t->sname[s]; t->sname[s] = 0; }
        g_tt_back++; freed++;
    }
}
static void tex_table_report(void)
{
    RLOG("  TEXTURE TABLE (gxm95): %u copies held (%u MB) of %u; in 5 s: copied again unchanged %u, replaced %u (%u of them used by the same frame), given back %u; "
         "names left %u, CDRAM free %u MB\n", g_tt_held, g_tt_held_kb >> 10, TEX_HASH, g_tt_again, g_tt_replaced, g_tt_inuse, g_tt_back, TEX_NAMES - g_tex_names_used,
         (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 20));
    if (g_tt_inuse) RLOG("[fail] TEXTURE TABLE: %u textures were replaced in a frame that had used them\n", g_tt_inuse);
    g_tt_again = g_tt_replaced = g_tt_inuse = g_tt_back = 0;
}
