/* vcache2.inc - the deferred inputs' vertex cache, one entry a vertex stream (the GPU-backend session, Phase 3).
 *
 * Included by dpl_render_vgl.c right before resolve_inputs (it uses the renderer's statics: guest_span,
 * gpu_alloc / gpu_free_later, repack_attr, repack_alloc_rt, vc_hash / vc_sample, g_frame, g_vc_adapt, ...).
 *
 * The first vertex cache (vcache_get) keeps an entry per input: a draw of a stream with four inputs looks up four
 * entries, and each is checked against the guest bytes once a frame. Measured on the device (g006, a busy street,
 * ~1,200 draws): ~4,150 lookups a frame, ~1,700 of them the frame's first check, ~9.5 us a draw of the ~15 us the
 * inputs stage took. Here an entry is a stream: its first vertex, stride, vertex count and the inputs read from it
 * (offsets and formats); it holds every input converted (k planes of n float4s, the same layout each input had
 * alone), is looked up once a draw and checked once a frame - the same checks (settled streams by samples, a full
 * hash every 8th frame, a changed stream converted again into a new buffer), the same conversions.
 *
 * Also: the index range (lowest and highest index of the record's copy) with NEON, 8 indices a step.
 *
 * Switch: int dpl_vc_stream = 1 (1: entries a stream; 0: the first cache, an entry an input). A switch releases the
 * other cache's conversions (GPU memory freed a few frames later). */
#include <arm_neon.h>

int dpl_vc_stream = 1;

#define VC2_SIZE 4096u
#define VC2_MAXA 8u
typedef struct {
    uint32_t addr, stride, n, sig;           /* the key; sig: the inputs (count, offsets, formats) */
    uint32_t hash, sample, checked, used, full, stable;
    uint8_t k;
    uint16_t off[VC2_MAXA];
    uint8_t fmt[VC2_MAXA];
    float *buf;                              /* k planes of n float4s */
    uint32_t gen;                            /* gxm89: the contents' generation (g_vc2_gen at its last conversion into buf; REFERENCED BOX) */
    /* gxm51 BOUNDS DROP: one input's min / max over the entry's n vertices (its plane box_j), made from buf when a draw
     * first tests it (bd_box); box_ok is cleared by every write of buf's contents (vc2_get's two vc2_convert calls) */
    float box[2][4];
    uint8_t box_ok, box_j;
} vc2_ent;
static vc2_ent *g_vc2;
static uint32_t g_vc2_gen;                   /* gxm89: every conversion into an entry's buffer takes the next number */
static unsigned g_vc2_made, g_vc2_mode = 2;  /* 2: not decided yet */
static vc2_ent *g_vc2_hit;                   /* gxm51: the entry vc2_get returned last (NULL: none) */
static vc2_ent *g_bd_e[16];                  /* gxm51: this draw's entry for each of its inputs (attr index), and its plane */
static uint8_t g_bd_j[16], g_bd_ok;          /* g_bd_ok: set by this draw's vc2_resolve (exec_draw clears it first) */
static uint8_t g_bd_on;                      /* gxm51 rev 2: dpl_bounds_drop as THIS draw read it (bd_draw_begin, the top of
                                                exec_draw); vc2_resolve and the test read this, never the switch */

/* gxm17 (r348: 3,858 "GPU memory short" lines, 3,775 of them "0 conversions released", in bursts of up to 236 a second
 * at area changes; the RAM heap down to 4 MB free while CDRAM had ~46 MB free). The conversions live in the RAM heap
 * only (gpu_alloc). When it is full:
 * - dpl_vc_cdram = 1: a conversion the RAM heap cannot take goes to CDRAM, while at least VC2_CD_FLOOR of CDRAM stays
 *   free afterwards (textures and render targets keep their room). The same converted data, in other memory. Own
 *   GXM layer only (its vglMemFree is a counter; vitaGL's walks its heap): with vitaGL the fallback stays off.
 *   Default 0 until the device A/B. Menu row "VERTEX CACHE CDRAM FALLBACK", rtrig vccdram=.
 * - dpl_vc_short_quiet = 1: one log line when a burst of failures starts, one with its counts when it ends (no
 *   failure for VC2_BURST_GAP frames), instead of a line each; and after a walk for stale conversions that released
 *   nothing, the next walk waits VC2_WALK_GAP frames (the 4096-entry walk is ~250 KB of cold memory). 0: a walk and
 *   a line every failure, as before. rtrig vcquiet=.
 * The 5 s line "vertex cache pool short: ..." counts the streams the cache could not keep (converted into the frame's
 * ring instead, every frame) and their ms, the short path's ms, the walks and the CDRAM fallbacks. */
int dpl_vc_cdram = 0;
int dpl_vc_short_quiet = 1;
#define VC2_CD_FLOOR (16u << 20)
#define VC2_WALK_GAP 30u
#define VC2_BURST_GAP 60u
extern int xgl_no_lock __attribute__((weak));       /* defined by the own GXM layer only */
static uint64_t g_vc2_nc, g_vc2_nc_us, g_vc2_nc_kb;  /* streams not cached (pool short), their conversion us, KB */
static uint64_t g_vc2_sh_n, g_vc2_sh_us;             /* failed RAM allocations, us in the short path */
static unsigned g_vc2_walks, g_vc2_walk_freed, g_vc2_walk_skip, g_vc2_cd_n, g_vc2_cd_floor;
static uint64_t g_vc2_cd_kb, g_vc2_cd_total;
static uint32_t g_vc2_nowalk_until;                  /* no walk before this frame (quiet mode) */
/* gxm71 (M6-12, F1): the render thread's own frame: its presents so far. "Checked this frame" must not ask g_frame: the presenting
 * thread moves that on while the render thread is inside a frame, so a stream could be drawn in two frames under one number and the
 * second frame went unchecked. checked / used / full and the two walks count in this; what is freed (gpu_free_later) and the log lines
 * keep g_frame. */
static inline uint32_t rt_frame(void) { return __atomic_load_n(&g_rq_frames_done, __ATOMIC_RELAXED); }
static uint32_t g_vc2_b_first, g_vc2_b_last, g_vc2_b_n, g_vc2_b_walks, g_vc2_b_freed, g_vc2_b_cd;
static int g_vc2_b_open;

/* a conversion in CDRAM, keeping VC2_CD_FLOOR free there; NULL when off, short, or not the own layer */
static float *vc2_cd_alloc(uint32_t bytes)
{
    if (!dpl_vc_cdram) return NULL;
    if (!&xgl_no_lock) { RONCE("[fail] vertex cache CDRAM fallback: needs the own GXM layer (vitaGL's free count walks its heap); off\n"); return NULL; }
    const size_t fr = vglMemFree(VGL_MEM_VRAM);
    if (fr < (size_t)bytes + VC2_CD_FLOOR) { g_vc2_cd_floor++; return NULL; }
    float *b = (float *)vgl_alloc_locked(bytes, VGL_MEM_VRAM);
    if (b) { g_vc2_cd_n++; g_vc2_b_cd++; g_vc2_cd_kb += bytes >> 10; g_vc2_cd_total += bytes; }
    return b;
}

static void vc2_burst_end(void)
{
    if (!g_vc2_b_open) return;
    g_vc2_b_open = 0;
    RLOG("vertex cache (streams): GPU memory short burst over: %u failures in frames %u..%u; walks %u released %u; "
         "CDRAM fallbacks %u; RAM free %u KB, CDRAM free %u KB\n", g_vc2_b_n, g_vc2_b_first, g_vc2_b_last, g_vc2_b_walks,
         g_vc2_b_freed, g_vc2_b_cd, (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10), &xgl_no_lock ? (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10) : 0u);
}

/* the RAM heap could not take `bytes`: release stale conversions (rate-limited when quiet), try RAM again, then CDRAM */
static float *vc2_short(uint32_t bytes)
{
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    const int quiet = dpl_vc_short_quiet;
    g_vc2_sh_n++;
    if (quiet) {
        if (g_vc2_b_open && g_frame - g_vc2_b_last > VC2_BURST_GAP) vc2_burst_end();
        if (!g_vc2_b_open) {
            g_vc2_b_open = 1; g_vc2_b_first = g_frame; g_vc2_b_n = g_vc2_b_walks = g_vc2_b_freed = g_vc2_b_cd = 0;
            RLOG("vertex cache (streams): GPU memory short at frame %u (%u KB asked; RAM free %u KB): a burst starts, "
                 "one line at its end (vcquiet=0: a line each)\n", g_frame, bytes >> 10, (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10));
        }
        g_vc2_b_n++; g_vc2_b_last = g_frame;
    }
    float *buf = NULL;
    if (!quiet || (int32_t)(g_frame - g_vc2_nowalk_until) >= 0) {   /* conversions unused for 60 frames go */
        unsigned freed = 0;
        const uint32_t now = rt_frame();
        for (unsigned i = 0; i < VC2_SIZE; ++i)
            if (g_vc2[i].buf && now - g_vc2[i].used > 60) { gpu_free_later(g_vc2[i].buf); g_vc2[i].buf = NULL; freed++; }
        g_vc2_walks++; g_vc2_walk_freed += freed; g_vc2_b_walks++; g_vc2_b_freed += freed;
        if (!quiet) RLOG("vertex cache (streams): GPU memory short, %u conversions released\n", freed);
        g_vc2_nowalk_until = freed ? g_frame : g_frame + VC2_WALK_GAP;
        buf = (float *)gpu_alloc(bytes);
    } else g_vc2_walk_skip++;
    if (!buf) buf = vc2_cd_alloc(bytes);
    g_vc2_sh_us += sceKernelGetProcessTimeWide() - t0;
    return buf;
}

static void vm_report(double fr);                   /* gxm64 (below) */
static void k0m_report(double fr);                  /* gxm88 (k0memo.inc, below) */
static void vc2_report(double fr)                   /* recside.inc's rs_report, every 5 s */
{
    vm_report(fr);                                  /* gxm64 */
    k0m_report(fr);                                 /* gxm88 */
    if (g_vc2_b_open && g_frame - g_vc2_b_last > VC2_BURST_GAP) vc2_burst_end();
    if (fr <= 0 || (!g_vc2_sh_n && !g_vc2_nc && !g_vc2_cd_n)) return;
    const double ms = 1000.0 * fr;
    RLOG("  vertex cache pool short: %.1f streams a frame not cached (%.0f KB converted into the ring, %.2f ms a frame), "
         "%.1f failed allocations a frame (%.2f ms a frame in the short path); walks %u released %u, %u skipped; CDRAM "
         "fallback %s: %u made (%u KB), %u refused at the %u MB floor, %u MB so far\n", g_vc2_nc / fr, (double)g_vc2_nc_kb / fr,
         g_vc2_nc_us / ms, g_vc2_sh_n / fr, g_vc2_sh_us / ms, g_vc2_walks, g_vc2_walk_freed, g_vc2_walk_skip,
         dpl_vc_cdram ? "on" : "off", g_vc2_cd_n, (unsigned)g_vc2_cd_kb, g_vc2_cd_floor, VC2_CD_FLOOR >> 20, (unsigned)(g_vc2_cd_total >> 20));
    g_vc2_nc = g_vc2_nc_us = g_vc2_nc_kb = g_vc2_sh_n = g_vc2_sh_us = 0;
    g_vc2_walks = g_vc2_walk_freed = g_vc2_walk_skip = g_vc2_cd_n = g_vc2_cd_floor = 0; g_vc2_cd_kb = 0;
}

static void idx_range(const uint16_t *ix, uint32_t cnt, uint16_t *lo_out, uint16_t *top_out)
{
    uint16_t lo = 0xFFFF, top = 0;
    uint32_t i = 0;
    if (cnt >= 8) {
        uint16x8_t mn = vdupq_n_u16(0xFFFF), mx = vdupq_n_u16(0);
        for (; i + 8 <= cnt; i += 8) { const uint16x8_t v = vld1q_u16(ix + i); mn = vminq_u16(mn, v); mx = vmaxq_u16(mx, v); }
        uint16x4_t a = vmin_u16(vget_low_u16(mn), vget_high_u16(mn)), b = vmax_u16(vget_low_u16(mx), vget_high_u16(mx));
        a = vpmin_u16(a, a); a = vpmin_u16(a, a);
        b = vpmax_u16(b, b); b = vpmax_u16(b, b);
        lo = vget_lane_u16(a, 0); top = vget_lane_u16(b, 0);
    }
    for (; i < cnt; ++i) { if (ix[i] > top) top = ix[i]; if (ix[i] < lo) lo = ix[i]; }
    *lo_out = lo; *top_out = top;
}

/* the switch changed: the cache left behind gives its GPU memory back (render thread, between draws) */
static inline __attribute__((always_inline)) void vc2_mode_check(void)   /* (gxm69: always inline, as it was) */
{
    const unsigned m = dpl_vc_stream ? 1u : 0u;
    if (m == g_vc2_mode) return;
    unsigned freed = 0;
    if (g_vc2_mode == 1 && g_vc2) {
        for (unsigned i = 0; i < VC2_SIZE; ++i) if (g_vc2[i].buf) { gpu_free_later(g_vc2[i].buf); g_vc2[i].buf = NULL; freed++; }
    } else if (g_vc2_mode == 0) {
        for (unsigned i = 0; i < VC_SIZE; ++i) if (g_vc[i].buf) { gpu_free_later(g_vc[i].buf); g_vc[i].buf = NULL; freed++; }
    }
    if (g_vc2_mode != 2) RLOG("vertex cache: one entry a %s now (%u conversions of the other released)\n", m ? "stream" : "input", freed);
    g_vc2_mode = m;
}

static void vc2_convert(const vc2_ent *e, const uint8_t *host, float *buf)
{
    uint64_t t0 = sceKernelGetProcessTimeWide();
    for (unsigned j = 0; j < e->k; ++j) repack_attr(e->fmt[j], host + e->off[j], e->stride, e->n, buf + (size_t)j * e->n * 4u);
    g_rp_us += sceKernelGetProcessTimeWide() - t0;
}

/* gxm64 VERTEX CACHE MISSED CHANGES (XVP-3; research/gpu_xvp_1211): log only. A settled stream (stable >= 16) is checked by
 * 16 samples, in full every 8th frame, so an edit between the samples (a dented car's vertices?) can be drawn old until then.
 * - ALWAYS: on the change path only (rare). A settled stream whose full check found a change was LATE when the samples still
 *   agree (they cannot see this edit) and at least one sampled check passed it since the full check before: up to
 *   (last sampled frame - last full check) frames old. The first VM_LINES of them: which stream, how many values changed.
 * - PROFILER ON: a passed check is verified now and then against the truth: the guest bytes converted again and compared with
 *   the conversion the draw gets. It also sees what the count above cannot: a stream over 64 KB, whose "full" hash is
 *   tex_hash's 512 samples (an edit between those stays until the stream changes elsewhere), and an edit undone within the 8
 *   frames. 1 passed check in VM_EVERY, 1 in VM_EVERY_BIG over 64 KB, never in a draw or record the profiler times.
 * The guest memory is the game's, which runs ahead: a verify can meet the NEXT frame's edit. A stream verified old is an upper
 * bound, the count on the change path is the firm one. Nothing here changes an entry, a check or a conversion. */
#define VM_BIG 65536u                        /* vc_hash: above this, tex_hash's samples */
#define VM_EVERY 241u
#define VM_EVERY_BIG 16u
#define VM_LINES 24u
static unsigned g_vm_set, g_vm_late, g_vm_late_max, g_vm_lines;       /* settled streams changed; of them late; frames at most */
static uint64_t g_vm_late_fr, g_vm_us;
static unsigned g_vm_seq[2], g_vm_pass[2], g_vm_ver[2], g_vm_old[2];  /* [1]: over 64 KB */
/* the entry's values (vertices x inputs) whose conversion now differs from the one kept; *first: the lowest such vertex */
static uint32_t vm_diff(const vc2_ent *e, const uint8_t *host, uint32_t *first)
{
    float t[64][4];
    uint32_t bad = 0;
    *first = ~0u;
    for (unsigned j = 0; j < e->k; ++j) {
        const float *pl = e->buf + (size_t)j * e->n * 4u;
        for (uint32_t i = 0; i < e->n; i += 64u) {
            const uint32_t c = e->n - i < 64u ? e->n - i : 64u;
            repack_attr(e->fmt[j], host + e->off[j] + (size_t)i * e->stride, e->stride, c, t[0]);
            if (!memcmp(t, pl + (size_t)i * 4u, c * 16u)) continue;
            for (uint32_t q = 0; q < c; ++q)
                if (memcmp(t[q], pl + (size_t)(i + q) * 4u, 16u)) { bad++; if (i + q < *first) *first = i + q; }
        }
    }
    return bad;
}
static void vm_line(const vc2_ent *e, uint32_t bad, uint32_t first, const char *how, unsigned fr)
{
    if (g_vm_lines >= VM_LINES) return;
    g_vm_lines++;
    RLOG("vertex cache missed change %u (gxm64, %s): stream %08X, stride %u x %u vertices (%u KB), %u inputs: %u of %u values "
         "differ, from vertex %u; passed by samples for up to %u frames; frame %u%s\n", g_vm_lines, how, e->addr, e->stride, e->n,
         e->n * e->stride >> 10, (unsigned)e->k, bad, e->n * e->k, bad ? first : 0u, fr, g_frame,
         g_vm_lines == VM_LINES ? " (the last one logged; the 5 s line goes on)" : "");
}
/* a settled stream's full check found a change: `was` = the check before this one, `full` = the full check before */
static void vm_change(const vc2_ent *e, const uint8_t *host, uint32_t bytes, uint32_t was, uint32_t full)
{
    g_vm_set++;
    if (was == full || vc_sample(host, bytes) != e->sample) return;   /* no sampled check between, or the samples see it */
    const uint32_t fr = was - full;
    g_vm_late++; g_vm_late_fr += fr;
    if (fr > g_vm_late_max) g_vm_late_max = fr;
    if (g_vm_lines < VM_LINES) { uint32_t f; const uint32_t bad = vm_diff(e, host, &f); vm_line(e, bad, f, "found by the full check", fr); }
}
static void vm_verify(const vc2_ent *e, const uint8_t *host, uint32_t bytes)   /* profiler on: a check that passed */
{
    const unsigned b = bytes > VM_BIG;
    g_vm_pass[b]++;
    if (g_vm_seq[b] % (b ? VM_EVERY_BIG : VM_EVERY)) { g_vm_seq[b]++; return; }
    if (!((g_gp_dseq - 1u) % GP_EVERY) || !((g_gp_rseq - 1u) % GP_EVERY) || !((g_ri_seq - 1u) % GP_EVERY)) return;   /* timed: the next one */
    g_vm_seq[b]++;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    uint32_t f;
    const uint32_t bad = vm_diff(e, host, &f);
    g_vm_ver[b]++;
    if (bad) { g_vm_old[b]++; vm_line(e, bad, f, "found by a verify", rt_frame() - e->full); }
    g_vm_us += sceKernelGetProcessTimeWide() - t0;
}
static void vm_report(double fr)
{
    if (fr <= 0 || !(g_vm_set | g_vm_pass[0] | g_vm_pass[1])) return;
    char v[260]; v[0] = 0;
    if (g_vm_pass[0] | g_vm_pass[1])
        snprintf(v, sizeof v, "; verified (profiler on): %u of %u passed checks, %u old; streams over 64 KB (never hashed whole): %u of "
                 "%u, %u old; %.2f ms a frame", g_vm_ver[0], g_vm_pass[0], g_vm_old[0], g_vm_ver[1], g_vm_pass[1], g_vm_old[1],
                 g_vm_us / (1000.0 * fr));
    RLOG("  vertex cache missed changes (gxm64): %u settled streams changed, %u of them LATE (the samples passed the change; %.1f frames "
         "at most on average, %u the longest)%s\n", g_vm_set, g_vm_late, g_vm_late ? (double)g_vm_late_fr / g_vm_late : 0.0, g_vm_late_max, v);
    g_vm_set = g_vm_late = g_vm_late_max = 0; g_vm_late_fr = g_vm_us = 0;
    memset(g_vm_pass, 0, sizeof g_vm_pass); memset(g_vm_ver, 0, sizeof g_vm_ver); memset(g_vm_old, 0, sizeof g_vm_old);
}

/* the stream's conversions: `host` = the guest bytes of the draw's first vertex; NULL when GPU memory is short */
static float *vc2_get(uint32_t addr, uint32_t stride, uint32_t n, const uint8_t *host, unsigned k, const uint16_t *off, const uint8_t *fmt)
{
    g_vc2_hit = NULL;
    if (!g_vc2 && !(g_vc2 = (vc2_ent *)calloc(VC2_SIZE, sizeof *g_vc2))) return NULL;
    uint32_t sig = 0x811C9DC5u ^ k;
    for (unsigned j = 0; j < k; ++j) sig = (sig ^ ((uint32_t)off[j] | (uint32_t)fmt[j] << 16)) * 0x01000193u;
    const unsigned home = (addr * 2654435761u ^ stride * 40503u ^ n * 97u ^ sig) & (VC2_SIZE - 1u);
    vc2_ent *e = NULL, *victim = NULL;
    for (unsigned p = 0; p < 8; ++p) {
        vc2_ent *c = &g_vc2[(home + p) & (VC2_SIZE - 1u)];
        if (c->buf && c->addr == addr && c->stride == stride && c->n == n && c->sig == sig) { e = c; break; }
        if (!victim || !c->buf || (victim->buf && c->used < victim->used)) victim = c;
    }
    SP(SP_PROBE);                            /* gxm62: the signature + the probe */
    const uint32_t bytes = n * stride, now = rt_frame();   /* gxm71 */
    if (e) {
        g_vc2_hit = e;                       /* gxm51: every return below hands out e->buf, checked for this frame */
        e->used = now;
        if (e->checked == now) { g_vc_fast++; return e->buf; }
        const uint32_t was = e->checked, full0 = e->full;   /* gxm64 */
        e->checked = now;
        if (g_vc_adapt < 0) { const char *ev = getenv("DPL_VC_ADAPT"); g_vc_adapt = g_vc_adapt_default = !(ev && !atoi(ev)); }
        if (g_vc_adapt && e->stable >= 16 && now - e->full < 8 && vc_sample(host, bytes) == e->sample) {
            g_vc_sampled++;
            if (dpl_gxm_prof) vm_verify(e, host, bytes);   /* gxm64 */
            return e->buf;
        }
        const uint32_t smp = e->stable == 15 ? vc_sample(host, bytes) : 0u;   /* gxm71 (F3): before the hash, so bytes written in between are never
                                                                           * in the samples but not in the conversion */
        const uint32_t h = vc_hash(host, bytes);
        e->full = now;
        if (h == e->hash) {
            if (e->stable < 16 && ++e->stable == 16) e->sample = smp;
            g_vc_full++;
            if (dpl_gxm_prof && bytes > VM_BIG) vm_verify(e, host, bytes);   /* gxm64 */
            return e->buf;
        }
        if (e->stable >= 16) vm_change(e, host, bytes, was, full0);   /* gxm64 */
        e->stable = 0;
        g_vc_changed++; g_vc_conv_bytes += n * 16u * e->k;
        float *nb = g_vc_inplace ? NULL : (float *)gpu_alloc(n * 16u * e->k);   /* the old one may still be drawn from */
        if (!nb && !g_vc_inplace) nb = vc2_cd_alloc(n * 16u * e->k);                /* gxm17 */
        if (nb) { gpu_free_later(e->buf); e->buf = nb; g_vc_renewed++; }
        vc2_convert(e, host, e->buf);
        e->box_ok = 0;                       /* gxm51 rule 1: new contents, no box */
        e->gen = ++g_vc2_gen;                /* gxm89: new contents, a new generation */
        e->hash = h;
        return e->buf;
    }
    if (victim->buf) { gpu_free_later(victim->buf); victim->buf = NULL; }
    float *buf = (float *)gpu_alloc(n * 16u * k);
    if (!buf && !(buf = vc2_short(n * 16u * k))) return NULL;   /* gxm17: short of GPU memory (above) */
    victim->addr = addr; victim->stride = stride; victim->n = n; victim->sig = sig; victim->k = (uint8_t)k;
    for (unsigned j = 0; j < k; ++j) { victim->off[j] = off[j]; victim->fmt[j] = fmt[j]; }
    const uint32_t h0 = vc_hash(host, bytes);  /* gxm71 (F3): hashed BEFORE the conversion, as a changed stream is: bytes the game writes in between
                                              * then differ from the hash and are found at the next check. After it, old vertices sat under the new
                                              * bytes' hash for good */
    vc2_convert(victim, host, buf);
    victim->buf = buf;
    victim->box_ok = 0;                      /* gxm51 rule 1: a new entry, no box */
    victim->gen = ++g_vc2_gen;               /* gxm89: a new entry, a new generation */
    g_vc2_hit = victim;
    victim->hash = h0; victim->checked = victim->used = victim->full = now; victim->stable = 0;
    g_vc_new++; g_vc_conv_bytes += n * 16u * k;
    g_vc_made++; g_vc2_made++; g_vc_kb += (n * 16u * k) >> 10;
    return buf;
}

#include "k0memo.inc"                               /* gxm88 K0 DRAW MEMO: k0m_range (resolve_inputs), k0m_begin / k0m_hit / k0m_after (here) */

/* resolve_inputs' input loop, a stream at a time (vmin / span: the index range). 0: an input could not be made. */
static int vc2_resolve(rdraw_t *d, uint32_t vmin, uint32_t span)
{
    const uint32_t vm = vmin < span ? vmin : 0, n = span > vm ? span - vm : 1;
    k0m_slot *const ms = g_k0m_cur;                 /* gxm88: this draw's memo slot (k0m_range, just before), or NULL */
    g_k0m_cur = NULL;
    if (ms) k0m_begin(ms, vmin, span);
    if (g_bd_on) { memset(g_bd_e, 0, sizeof g_bd_e); g_bd_ok = 1; }   /* gxm51 (rev 2: the draw's latch) */
    for (unsigned s = 0; s < 4; ++s) {
        rattr_t *ats[16];
        unsigned k = 0;
        for (unsigned i = 0; i < d->nattr; ++i)
            if (d->attr[i].kind == 4 && (d->attr[i].stream & 3u) == s && k < 16) ats[k++] = &d->attr[i];
        if (!k) continue;
        SP(SP_ATTRS);                            /* gxm62: this stream's attr scan (and the empty streams' before it) */
        if (g_sp_on) g_sp_cstreams++;
        const uint32_t stride = (uint32_t)ats[0]->stride;
        const uint32_t a = ats[0]->gaddr + (d->first + vm) * stride;
        const int upc = d->up_off && s == 0;     /* a user-pointer draw's copy: read there, never cached by address */
        vc2_ent *const mh = ms && !upc && k <= VC2_MAXA ? k0m_hit(ms, s, a, stride, n, ats, k) : NULL;   /* gxm88: no span, probe or check */
        const uint8_t *host = mh ? NULL : upc ? (d->first + vm >= d->up_first ? (const uint8_t *)d + d->up_off + (d->first + vm - d->up_first) * stride : NULL)
                                  : (const uint8_t *)guest_span(a, n * stride);
        if (!host && !mh) return 0;
        SP(mh ? SP_PROBE : SP_SPAN);             /* gxm62: guest_span (or the user-pointer copy's address); gxm88: a memo hit counts as the probe */
        g_ri_attrs += k; g_ri_verts += (uint64_t)n * k;
        float *base = mh ? mh->buf : NULL;
        if (!mh && !upc && k <= VC2_MAXA) {
            uint16_t off[VC2_MAXA]; uint8_t fmt[VC2_MAXA];
            for (unsigned j = 0; j < k; ++j) { off[j] = (uint16_t)ats[j]->offset; fmt[j] = (uint8_t)ats[j]->gfmt; }
            const int spo = g_sp_on;             /* gxm62: the counters before, only when sub-split */
            unsigned c0[SPK_N];
            if (spo) { c0[SPK_FAST] = g_vc_fast; c0[SPK_SAMPLE] = g_vc_sampled; c0[SPK_HASH] = g_vc_full; c0[SPK_CHANGED] = g_vc_changed; c0[SPK_NEW] = g_vc_new; }
            const unsigned ch0 = g_vc_changed;  /* gxm88: did the check find new bytes (k0m_after)? */
            base = vc2_get(a, stride, n, host, k, off, fmt);
            if (ms) k0m_after(ms, s, a, n * stride, base ? g_vc2_hit : NULL, g_vc_changed != ch0);
            if (spo) {                           /* gxm62: the check, by the path vc2_get took (from the probe mark) */
                const uint64_t n_ = gp_now(), dt = n_ - g_sp_last;
                const unsigned c1[SPK_N] = { g_vc_fast, g_vc_sampled, g_vc_full, g_vc_changed, g_vc_new };
                g_sp_cur[SP_CHECK] += dt; g_sp_last = n_; g_sp_cmarks++;
                for (unsigned q = 0; q < SPK_N; ++q) if (c1[q] != c0[q]) { g_sp_cck[q] += dt; g_sp_cckn[q]++; break; }
            }
        }
        const int nc = !base && !upc && k <= VC2_MAXA;   /* gxm17: the cache had no memory for it (converted every frame) */
        const uint64_t nc_t0 = nc ? sceKernelGetProcessTimeWide() : 0u;
        for (unsigned j = 0; j < k; ++j) {
            rattr_t *at = ats[j];
            float *dst = base ? base + (size_t)j * n * 4u : NULL;
            if (g_bd_on) { const unsigned ai = (unsigned)(at - d->attr); if (ai < 16u) { g_bd_e[ai] = base ? g_vc2_hit : NULL; g_bd_j[ai] = (uint8_t)j; } }   /* gxm51 rule 2 */
            if (!dst && (dst = repack_alloc_rt(n * 16u))) repack_attr(at->gfmt, host + at->offset, stride, n, dst);
            if (!dst) return 0;
            at->kind = 2;
            at->ptr = (uint8_t *)dst - vm * 16u;  /* indices still count from `first` */
            at->offset = vm; at->size = (GLint)n; /* the converted range (garbcheck) */
        }
        if (nc) { g_vc2_nc++; g_vc2_nc_kb += (n * 16u * k) >> 10; g_vc2_nc_us += sceKernelGetProcessTimeWide() - nc_t0; }
        SP(SP_ILOOP);                            /* gxm62: the input loop (pointers, BOUNDS DROP's entries, any repack) */
    }
    return 1;
}

/* gxm19 (the kubridge K6 pricing, the coordinator 10-30): the distinct guest pages behind the vertex cache and the
 * texture copies - what write protection would have to cover - and (g_rc_pages, dpl_render_vgl.c rc_count) the pages
 * the caches' checks read a frame. Every 5 s, on the thread that makes the report (the render thread). */
static int pr_cmp(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
static uint32_t pr_count(uint32_t *r, unsigned n)   /* r: n pairs (first page, last page); pages covered */
{
    qsort(r, n, 2u * sizeof *r, pr_cmp);
    uint32_t pages = 0, s = 0, e = 0;
    int open = 0;
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t a = r[2 * i], b = r[2 * i + 1];
        if (open && a <= e) { if (b > e) e = b; continue; }
        if (open) pages += e - s + 1u;
        s = a; e = b; open = 1;
    }
    return open ? pages + (e - s + 1u) : pages;
}
static void cache_pages_report(double fr)
{
    static uint32_t r[2u * (VC_SIZE > VC2_SIZE ? VC_SIZE : VC2_SIZE)];
    unsigned n = 0;
    uint64_t vb = 0, tb = 0;
    if (fr <= 0) return;
    if (g_vc2_mode == 1u && g_vc2) {
        for (unsigned i = 0; i < VC2_SIZE; ++i) {
            const vc2_ent *e = &g_vc2[i];
            if (!e->buf || !e->n || !e->stride) continue;
            const uint32_t b = e->n * e->stride;
            r[2 * n] = e->addr >> 12; r[2 * n + 1] = (e->addr + b - 1u) >> 12; n++; vb += b;
        }
    } else if (g_vc2_mode == 0u) {
        for (unsigned i = 0; i < VC_SIZE; ++i) {
            const vc_ent *e = &g_vc[i];
            if (!e->buf || !e->n || !e->stride) continue;
            const uint32_t b = e->n * e->stride;
            r[2 * n] = e->addr >> 12; r[2 * n + 1] = (e->addr + b - 1u) >> 12; n++; vb += b;
        }
    }
    const unsigned vn = n;
    const uint32_t vp = pr_count(r, n);
    n = 0;
    for (unsigned k = 0; k < TEX_HASH; ++k) {
        const tex_t *t = &g_tex[k];
        if (!t->copy || !t->data || !t->gspan) continue;
        r[2 * n] = t->data >> 12; r[2 * n + 1] = (t->data + t->gspan - 1u) >> 12; n++; tb += t->gspan;
    }
    const uint32_t tp = pr_count(r, n);
    RLOG("  guest pages behind the caches (gxm19): vertex cache %u pages (%u streams, %u KB of guest), textures %u pages "
         "(%u copies, %u KB of guest); pages the checks read a frame: vertex hashes %.1f, vertex samples %.1f, texture "
         "re-checks %.1f\n", vp, vn, (unsigned)(vb >> 10), tp, n, (unsigned)(tb >> 10), g_rc_pages[0] / fr,
         g_rc_pages[1] / fr, g_rc_pages[2] / fr);
    g_rc_pages[0] = g_rc_pages[1] = g_rc_pages[2] = 0;
}
