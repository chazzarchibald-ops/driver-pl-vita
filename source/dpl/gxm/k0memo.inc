/* k0memo.inc - gxm88 K0 DRAW MEMO (the GPU-backend session, 2026-12-16; coordinator ADD96 BA160, the user's "yes" via the Port).
 * Paper: research/gpu_core1_next_1212/NEXT_core1_1212.txt item 1 + ADDENDUM_k0_memo_1212.txt (HH4's trust rule).
 * Included by gxm/vcache2.inc right before vc2_resolve. Render thread only (resolve_inputs, both callers: exec_draw and the series short way).
 *
 * gxm103 (2026-12-24, ADD96 BA427 6): BOTH CITIES. The 2006 city's block has its own row in k_k0m, picked by its size.
 *
 * WHAT: the far city and much of the near world are drawn out of the city's model block (container k0) whose index lists and vertex
 * buffers never change while it is loaded (1978, M6-15: 1,899 meshes, 0 bytes over 74 snapshots; 2006: 2 snapshots; in both eras the
 * two zones in memory are, byte for byte, the game's disc file: research/gpu_k0memo06_1224). For such a draw the memo keeps,
 * under {the index list's host address, its count, the index base}, the index range (lowest, highest index) and, a stream at a time,
 * the vertex cache entry and conversion vc2_get gave it. A hit skips the index scan (idx_range), guest_span, the entry's probe and
 * its check: what the draw gets is the same entry and the same conversion. Nothing else changes: the indices are still read where they
 * were, the inputs are still pointed and the BOUNDS DROP entries still set by vc2_resolve's own input loop.
 *
 * TRUST (HH4; every word named with its writer):
 *   - container table entry 0 at 0x39FDB8: the container object's address; the object's +4 k (0), +8 size (0x45D000 = the 1978 city
 *     only, 0x470000 = the 2006 city only, out of the disc's 799 model blocks: bm7_pair_k0_1211; any other size: the memo is off),
 *     +10h loaded (byte, 1), +1Ch base. Written by the game's own code: the load
 *     method 263C80 (base and k first, loaded = 1 its last store), the wrapper's step 24D3D0 (lists the block after that), the unload
 *     24D390 (loaded = 0 first) and 263EC0 (removes the entry, base = 0). All guest code runs on the game thread (core 0: the four
 *     guest threads are fibers there); the offload threads run draw passes and vehicle jobs, not these steps [read, not traced store
 *     by store]. The render thread reads the words once a frame (k0m_frame), at its first memo draw of the frame: one or more frames
 *     AFTER the game thread recorded those draws, the same lag every late-index draw already reads the guest's indices with.
 *   - a memo draw: its index list lies wholly in k0's index buffer (1978: base +6B640 .. +D19E3; k_k0m has each city's zones; in host
 *     memory: guest_span of that zone, one contiguous host range, also re-read once a frame), and the stream's vertices lie wholly in
 *     its vertex buffers (1978: +D2000 .. +2C9DFF, by guest address). Anything else is drawn as before.
 *   - the memo drops itself (a new generation: every slot stale) when: any of the words or the zone's host address differ from the
 *     frame before (the other city's size alone is such a word); a frame passed with no memo draw (the switch was off, a menu, a load); dpl_k0memo_epoch moved (whoever puts guest
 *     memory back from outside bumps it: a snapshot restore, a replay start; nothing on the device does either today); the backstop
 *     finds a difference.
 *   - BACKSTOP: each slot is drawn the normal way once every K0M_VERIFY frames (its index & 63 == the frame & 63): the range is
 *     computed again and the entries looked up and checked by vc2_get as without the memo. A different range, or a stream whose
 *     check found new bytes under a memo entry, is a [fail] and drops the memo. A stream whose entry was only evicted or moved is
 *     refilled, no fail.
 * Switch: int dpl_k0memo = 1 (menu row K0 DRAW MEMO, key k0memo, default ON since R470: ADD96 BA187, R469 K leg exact on the Vita,
 * core 1 -1.67 ms a frame at the far spot; saved files that hold the old default 0 move to 1 (dpl_menu.c k_dflt_moves)). Acts at the next draw. */

int dpl_k0memo = 1;
uint32_t dpl_k0memo_epoch;                   /* bumped (any change) by whoever restores guest memory: the memo drops at its next frame */

#define K0M_TABLE   0x0039FDB8u              /* the container table; entry 0 = k0 */
/* a city's block: its size (the key), its one index buffer and its vertex buffers (they follow each other without a gap), [lo, hi) from the
 * base. The block's own header says the same: word 14 = the index buffer, 13 = its bytes, 15 = the number of vertex buffers, 16 = their
 * table (32 bytes each: count, bytes, offset) */
typedef struct { uint32_t size, ix_lo, ix_hi, vx_lo, vx_hi; const char *city; } k0m_city;
static const k0m_city k_k0m[2] = {
    { 0x0045D000u, 0x0006B640u, 0x000D19E4u, 0x000D2000u, 0x002C9E00u, "1978" },
    { 0x00470000u, 0x0006F6E0u, 0x000D92F2u, 0x000DA000u, 0x002E1EE0u, "2006" },
};
#define K0M_SIZE    4096u                    /* slots (1978: 1,899 meshes) */
#define K0M_PROBE   4u
#define K0M_VERIFY  64u                      /* the backstop: a slot is drawn the normal way once in this many frames */
enum { K0M_FILL = 1, K0M_HIT, K0M_VER };

typedef struct {
    const void *ix;                          /* the key: the index list's host address, its count, the index base */
    uint32_t cnt, first, gen, used, vfr;     /* gen: the memo's generation it was filled in; used / vfr: frames (rt_frame) */
    uint16_t lo, top;                        /* idx_range's answer */
    vc2_ent *e[4];                           /* a stream at a time: the entry vc2_get gave, and its conversion then (NULL: none) */
    float *buf[4];
} k0m_slot;

static k0m_slot *g_k0m;
static k0m_slot *g_k0m_cur;                  /* k0m_range -> vc2_resolve, the same draw (taken and cleared there) */
static uint8_t g_k0m_mode;
static uint32_t g_k0m_gen = 1, g_k0m_frame = ~0u, g_k0m_w[5], g_k0m_ep, g_k0m_vlo, g_k0m_vhi;
static const uint8_t *g_k0m_hix;             /* the index zone's host start (NULL: not trusted this frame) */
static uint32_t g_k0m_ixn;                   /* its bytes */
static const k0m_city *g_k0m_city;           /* the block last seen (NULL: neither city) */
static int g_k0m_ok;
static unsigned g_k0m_n[16];                 /* counters (5 s line) */
enum { K0C_DRAW, K0C_HIT, K0C_FILL, K0C_VER, K0C_SHIT, K0C_SMISS, K0C_SFILL, K0C_OUT, K0C_UNTRUST,
       K0C_D_WORDS, K0C_D_IDLE, K0C_D_EPOCH, K0C_D_VERIFY, K0C_V_REFILL, K0C_EVICT, K0C_NOMEM };
static unsigned g_k0m_fails;

static void k0m_drop(unsigned why)
{
    g_k0m_n[why]++;
    if (!++g_k0m_gen) g_k0m_gen = 1;
}

/* once a frame, at its first memo draw: the trust words and the zone's host address against the frame before */
static void k0m_frame(uint32_t now)
{
    const int idle = now != g_k0m_frame + 1u;
    g_k0m_frame = now;
    uint32_t w[5] = { 0u, 0u, 0u, 0u, 0u };
    const uint32_t mc = X_M32(K0M_TABLE);
    if (mc >= 0x80000000u && mc < 0x84000000u) {
        w[0] = mc; w[1] = X_M32(mc + 4u); w[2] = X_M32(mc + 8u); w[3] = X_M32(mc + 0x10u) & 0xFFu; w[4] = X_M32(mc + 0x1Cu);
    }
    const k0m_city *const z = w[2] == k_k0m[0].size ? &k_k0m[0] : w[2] == k_k0m[1].size ? &k_k0m[1] : NULL;
    const int ok = z && w[0] && !w[1] && w[3] == 1u && w[4] >= 0x80000000u && w[4] < 0x84000000u - z->size;
    const uint8_t *h = ok ? (const uint8_t *)guest_span(w[4] + z->ix_lo, z->ix_hi - z->ix_lo) : NULL;
    const uint32_t ep = __atomic_load_n(&dpl_k0memo_epoch, __ATOMIC_RELAXED);
    if (memcmp(w, g_k0m_w, sizeof w) || h != g_k0m_hix) k0m_drop(K0C_D_WORDS);
    else if (ep != g_k0m_ep) k0m_drop(K0C_D_EPOCH);
    else if (idle) k0m_drop(K0C_D_IDLE);
    memcpy(g_k0m_w, w, sizeof w); g_k0m_hix = h; g_k0m_ep = ep;
    g_k0m_ok = h != NULL; g_k0m_city = z;
    g_k0m_ixn = z ? z->ix_hi - z->ix_lo : 0u;
    g_k0m_vlo = z ? w[4] + z->vx_lo : 0u; g_k0m_vhi = z ? w[4] + z->vx_hi : 0u;
}

/* resolve_inputs, an indexed draw: 1 = a hit (*lo / *top are the memo's; idx_range is skipped), 0 = the caller scans. Either way a
 * memo draw leaves its slot in g_k0m_cur for vc2_resolve, which the caller runs next (only with dpl_vc_stream, checked here) */
static int k0m_range(const uint16_t *ix, uint32_t cnt, uint32_t first, uint16_t *lo, uint16_t *top)
{
    if (!dpl_vc_stream || !cnt) return 0;
    const uint32_t now = rt_frame();
    if (now != g_k0m_frame) k0m_frame(now);
    if (!g_k0m_ok) { g_k0m_n[K0C_UNTRUST]++; return 0; }
    const uint8_t *p = (const uint8_t *)ix;
    if (p < g_k0m_hix || (size_t)(p - g_k0m_hix) + 2u * (size_t)cnt > (size_t)g_k0m_ixn) { g_k0m_n[K0C_OUT]++; return 0; }
    if (!g_k0m && !(g_k0m = (k0m_slot *)calloc(K0M_SIZE, sizeof *g_k0m))) { g_k0m_n[K0C_NOMEM]++; return 0; }
    const unsigned home = ((uint32_t)(uintptr_t)p * 2654435761u ^ cnt * 40503u ^ first * 97u) & (K0M_SIZE - 1u);
    k0m_slot *ms = NULL, *victim = NULL;
    for (unsigned q = 0; q < K0M_PROBE; ++q) {
        k0m_slot *c = &g_k0m[(home + q) & (K0M_SIZE - 1u)];
        if (c->gen == g_k0m_gen && c->ix == ix && c->cnt == cnt && c->first == first) { ms = c; break; }
        if (!victim || (victim->gen == g_k0m_gen && (c->gen != g_k0m_gen || c->used < victim->used))) victim = c;
    }
    g_k0m_n[K0C_DRAW]++;
    if (ms) {
        ms->used = now;
        if ((((unsigned)(ms - g_k0m)) & (K0M_VERIFY - 1u)) == (now & (K0M_VERIFY - 1u)) && ms->vfr != now) {
            ms->vfr = now; g_k0m_mode = K0M_VER; g_k0m_n[K0C_VER]++; g_k0m_cur = ms;
            return 0;
        }
        *lo = ms->lo; *top = ms->top; g_k0m_mode = K0M_HIT; g_k0m_n[K0C_HIT]++; g_k0m_cur = ms;
        return 1;
    }
    if (victim->gen == g_k0m_gen) g_k0m_n[K0C_EVICT]++;
    memset(victim, 0, sizeof *victim);
    victim->ix = ix; victim->cnt = cnt; victim->first = first; victim->gen = g_k0m_gen; victim->used = victim->vfr = now;
    g_k0m_mode = K0M_FILL; g_k0m_n[K0C_FILL]++; g_k0m_cur = victim;
    return 0;
}

/* vc2_resolve, first thing: the range a filled or verified slot keeps (vmin / span as resolve_inputs made them) */
static void k0m_begin(k0m_slot *ms, uint32_t vmin, uint32_t span)
{
    if (g_k0m_mode == K0M_HIT) return;
    const uint16_t lo = (uint16_t)vmin, top = (uint16_t)(span - 1u);
    if (g_k0m_mode == K0M_VER && (ms->lo != lo || ms->top != top)) {
        if (g_k0m_fails++ < 16)
            RLOG("[fail] K0 DRAW MEMO (gxm88): a k0 index list changed under the memo (%u indices, base %u: range %u..%u, now %u..%u); the memo is dropped\n",
                 ms->cnt, ms->first, ms->lo, ms->top, lo, top);
        k0m_drop(K0C_D_VERIFY);
        memset(ms->e, 0, sizeof ms->e); memset(ms->buf, 0, sizeof ms->buf);
        ms->gen = g_k0m_gen; g_k0m_mode = K0M_FILL;
    }
    ms->lo = lo; ms->top = top;
}

/* vc2_resolve, a stream of a memo draw: the entry, if the memo has it still as it was (a hit: no span, no probe, no check), else NULL */
static inline vc2_ent *k0m_hit(k0m_slot *ms, unsigned s, uint32_t a, uint32_t stride, uint32_t n, rattr_t *const *ats, unsigned k)
{
    if (g_k0m_mode != K0M_HIT) return NULL;
    vc2_ent *const e = ms->e[s];
    if (!e || !e->buf || e->buf != ms->buf[s] || e->addr != a || e->stride != stride || e->n != n) { g_k0m_n[K0C_SMISS]++; return NULL; }
    uint32_t sig = 0x811C9DC5u ^ k;          /* vc2_get's own signature of the inputs */
    for (unsigned j = 0; j < k; ++j) sig = (sig ^ ((uint32_t)(uint16_t)ats[j]->offset | (uint32_t)(uint8_t)ats[j]->gfmt << 16)) * 0x01000193u;
    if (e->sig != sig) { g_k0m_n[K0C_SMISS]++; return NULL; }
    e->used = rt_frame();                    /* as vc2_get's hit: the cache's age rules see the same use */
    g_vc2_hit = e;                           /* gxm51: the BOUNDS DROP entries (vc2_resolve's input loop) */
    g_k0m_n[K0C_SHIT]++;
    return e;
}

/* vc2_resolve, a stream of a memo draw that went through vc2_get: e = the entry it gave (NULL: none), changed = its check found new bytes */
static void k0m_after(k0m_slot *ms, unsigned s, uint32_t a, uint32_t bytes, vc2_ent *e, int changed)
{
    if (g_k0m_mode == K0M_VER && ms->e[s]) {
        if (changed && ms->e[s] == e) {
            if (g_k0m_fails++ < 16)
                RLOG("[fail] K0 DRAW MEMO (gxm88): a k0 vertex stream changed under the memo (stream %08X, %u bytes, %u indices); the memo is dropped\n",
                     a, bytes, ms->cnt);
            k0m_drop(K0C_D_VERIFY);
            ms->gen = g_k0m_gen; g_k0m_mode = K0M_FILL;
        } else if (ms->e[s] != e || (e && ms->buf[s] != e->buf)) g_k0m_n[K0C_V_REFILL]++;
    }
    const int in = a >= g_k0m_vlo && a < g_k0m_vhi && bytes <= g_k0m_vhi - a;
    ms->e[s] = e && in ? e : NULL;
    ms->buf[s] = e && in ? e->buf : NULL;
    if (e && in) g_k0m_n[K0C_SFILL]++;
}

static void k0m_report(double fr)            /* vc2_report, every 5 s */
{
    unsigned any = 0;
    for (unsigned i = 0; i < 16u; ++i) any |= g_k0m_n[i];
    if (fr <= 0 || (!dpl_k0memo && !any)) return;
    const unsigned *c = g_k0m_n;
    RLOG("  K0 DRAW MEMO (gxm88, %s): memo draws %.1f a frame: hits %.1f (streams %.1f hit, %.1f looked up), filled %.1f, verified %.1f "
         "(a slot in %u frames; %u refilled, %u fails so far); not memo: outside k0 %.1f, k0 not trusted %.1f; drops %u (words %u, a frame without "
         "memo draws %u, restore %u, verify %u); slots evicted %u%s; k0 %s base %08X (%s city)\n", dpl_k0memo ? "ON" : "off",
         c[K0C_DRAW] / fr, c[K0C_HIT] / fr, c[K0C_SHIT] / fr, c[K0C_SMISS] / fr, c[K0C_FILL] / fr, c[K0C_VER] / fr, K0M_VERIFY,
         c[K0C_V_REFILL], g_k0m_fails, c[K0C_OUT] / fr, c[K0C_UNTRUST] / fr, c[K0C_D_WORDS] + c[K0C_D_IDLE] + c[K0C_D_EPOCH] + c[K0C_D_VERIFY],
         c[K0C_D_WORDS], c[K0C_D_IDLE], c[K0C_D_EPOCH], c[K0C_D_VERIFY], c[K0C_EVICT], c[K0C_NOMEM] ? " [fail] no memory for the slots" : "",
         g_k0m_ok ? "trusted" : "NOT trusted", g_k0m_w[4], g_k0m_city ? g_k0m_city->city : "no");
    if (c[K0C_NOMEM]) RONCE("[fail] K0 DRAW MEMO (gxm88): no memory for its slots; off\n");
    memset(g_k0m_n, 0, sizeof g_k0m_n);
}
