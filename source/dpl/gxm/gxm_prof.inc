/* gxm_prof.inc - where the render thread's time goes (the GPU-backend session, Phase 3).
 *
 * Included by dpl_render_vgl.c after its ring (rq_fn, g_rt_busy_us). Two views, every 5 s with the draw path line:
 *  - by record: each ring record's run time by its function (draws, the present, clears, regions, calls, ...),
 *    measured in render_thread around the record (the vitaGL lock's wait counted apart);
 *  - by stage of exec_draw: setup (constants, program), inputs (resolve_inputs), texture making (bind_texture),
 *    texture binding (exec_tex), state (state_apply), submit (GXM direct, or the GL layer's attributes, uniforms,
 *    draw).
 * In draw passes ON (RENDER CORE) a region runs its draws inside its record: the stages count them, the record
 * view counts them as the region's.
 *
 * Sampled: the timer (sceKernelGetProcessTimeWide) costs ~0.73 us a call on the device, ~8 a timed draw, so only
 * one record and one draw in GP_EVERY is timed and the sums are scaled by the counts (g001 timed every one: its
 * numbers carry ~6 us a draw of timer).
 *
 * Switch: int dpl_gxm_prof = DPL_GXM_PROF_DEFAULT (1 unless the build sets it; 1: timers on, the 'render thread exec'
 * lines; 0: no timer calls at all). Since gxm6 it also gates the recording thread's sampled timers (xd3d_r_draw's TP /
 * attrs split / XR parts, ~2 us a draw on core 3 on average), so a build meant for fps leaves it 0. */
#ifndef DPL_GXM_PROF_DEFAULT
#define DPL_GXM_PROF_DEFAULT 1
#endif
int dpl_gxm_prof = DPL_GXM_PROF_DEFAULT;
#define GP_EVERY 8u

static void exec_present(uint8_t *pl);       /* the record kinds the report names (defined further down) */
static void exec_clear(uint8_t *pl);
static void exec_series(uint8_t *pl);        /* gxm69 (gxm/series.inc) */
static void exec_vis(uint8_t *pl);
static void exec_region(uint8_t *pl);
static void rq_call_exec(uint8_t *pl);

enum { GP_SETUP, GP_INPUTS, GP_TEXMAKE, GP_TEXBIND, GP_STATE, GP_SUBMIT, GP_N };
static uint64_t g_gp_stage[GP_N];
static unsigned g_gp_draws, g_gp_direct, g_gp_sdraws, g_gp_dseq;   /* all draws, direct ones, timed ones */
#define GP_FNS 12
static struct { rq_fn fn; uint64_t us; unsigned n, sn; } g_gp_fn[GP_FNS];   /* n records, sn timed */
static uint64_t g_gp_lock_us, g_gp_other_us;
static unsigned g_gp_recs, g_gp_srecs, g_gp_rseq;
static unsigned g_gp_timer_ns;               /* one timer call, measured at the first record */

static inline uint64_t gp_now(void) { return sceKernelGetProcessTimeWide(); }

static void gp_record(rq_fn fn, uint64_t t0, uint64_t t1, uint64_t t2)
{
    g_gp_lock_us += t1 - t0;
    for (unsigned i = 0; i < GP_FNS; ++i) {
        if (g_gp_fn[i].fn == fn) { g_gp_fn[i].us += t2 - t1; g_gp_fn[i].sn++; return; }
        if (!g_gp_fn[i].fn) { g_gp_fn[i].fn = fn; g_gp_fn[i].us = t2 - t1; g_gp_fn[i].sn = 1; return; }
    }
    g_gp_other_us += t2 - t1;
}
static void gp_count(rq_fn fn)
{
    for (unsigned i = 0; i < GP_FNS; ++i) {
        if (g_gp_fn[i].fn == fn) { g_gp_fn[i].n++; return; }
        if (!g_gp_fn[i].fn) { g_gp_fn[i].fn = fn; g_gp_fn[i].n = 1; return; }
    }
}
static void gp_timer_cost(void)
{
    uint64_t t0 = gp_now();
    for (unsigned i = 0; i < 1000; ++i) (void)gp_now();
    g_gp_timer_ns = (unsigned)(gp_now() - t0);   /* us for 1000 calls = ns a call */
    if (!g_gp_timer_ns) g_gp_timer_ns = 1;
}
/* render_thread's loop: around fn(rec) */
#define GP_REC_BEGIN() uint64_t gp_r0 = dpl_gxm_prof && !(g_gp_rseq++ % GP_EVERY) ? gp_now() : 0
#define GP_REC_LOCKED() uint64_t gp_r1 = gp_r0 ? gp_now() : 0
#define GP_REC_END(fn_) do { if (dpl_gxm_prof) { g_gp_recs++; gp_count(fn_); } \
                             if (gp_r0) { if (!g_gp_timer_ns) gp_timer_cost(); g_gp_srecs++; gp_record((fn_), gp_r0, gp_r1, gp_now()); } } while (0)
/* exec_draw's stages: GP_DRAW_BEGIN at its top, GP_T(stage) at the end of each stage */
#define GP_DRAW_BEGIN() uint64_t gp_t = dpl_gxm_prof && !(g_gp_dseq++ % GP_EVERY) ? (g_gp_sdraws++, gp_now()) : 0
#define GP_T(k_) do { if (gp_t) { uint64_t n_ = gp_now(); g_gp_stage[k_] += n_ - gp_t; gp_t = n_; } } while (0)
#define GP_DRAWN(direct_) do { g_gp_draws++; if (direct_) g_gp_direct++; } while (0)

/* the inputs stage (resolve_inputs, the vertex cache): its parts, 1 deferred draw in GP_EVERY timed - the index
 * range scan, guest_span, the cache lookup (with its once-a-frame check), conversions outside the cache - and the
 * cache's paths, counted always: already checked this frame, settled + samples agree, full hash agrees, changed
 * (converted again), new (converted) */
enum { RI_SCAN, RI_SPAN, RI_CACHE, RI_CONV, RI_N };
static uint64_t g_ri_us[RI_N];
static unsigned g_ri_draws, g_ri_seq, g_ri_timed, g_ri_attrs;
static uint64_t g_ri_verts;
static unsigned g_vc_fast, g_vc_sampled, g_vc_full, g_vc_changed, g_vc_new;
static uint64_t g_vc_conv_bytes;
#define RI_BEGIN(t0_) uint64_t ri_t = dpl_gxm_prof && !(g_ri_seq++ % GP_EVERY) ? (g_ri_timed++, (t0_)) : 0; g_ri_draws++
#define RI_T(k_) do { if (ri_t) { uint64_t n_ = gp_now(); g_ri_us[k_] += n_ - ri_t; ri_t = n_; } } while (0)
static void ri_report(double fr)
{
    if (!g_ri_draws || fr <= 0) return;
    const double k = g_ri_timed ? (double)g_ri_timed : 1.0;
    RLOG("  inputs (resolve_inputs, 1 in %u timed): %.1f deferred draws a frame, %.1f inputs a draw, %.0f vertices an input; us a draw: "
         "index scan %.2f, guest span %.2f, vertex cache %.2f, conversions %.2f | cache a frame: checked already %.1f, samples agree %.1f, "
         "hash agrees %.1f, changed %.1f, new %.1f (%.0f KB converted)\n", GP_EVERY, g_ri_draws / fr, (double)g_ri_attrs / g_ri_draws,
         g_ri_attrs ? (double)g_ri_verts / g_ri_attrs : 0.0, g_ri_us[RI_SCAN] / k, g_ri_us[RI_SPAN] / k, g_ri_us[RI_CACHE] / k,
         g_ri_us[RI_CONV] / k, g_vc_fast / fr, g_vc_sampled / fr, g_vc_full / fr, g_vc_changed / fr, g_vc_new / fr,
         (double)g_vc_conv_bytes / 1024.0 / fr);
    memset(g_ri_us, 0, sizeof g_ri_us);
    g_ri_draws = g_ri_seq = g_ri_timed = g_ri_attrs = 0; g_ri_verts = 0;
    g_vc_fast = g_vc_sampled = g_vc_full = g_vc_changed = g_vc_new = 0; g_vc_conv_bytes = 0;
}

/* the record side (xd3d_r_draw on the recording thread: core 3 with the draw passes on their own core), in the draws
 * its own sampler times (TSAMPLE): head (program lookups, skips, depth clip), setup (no-setuprt program choice),
 * pre (primitive, constant window, user-pointer range), ring (rq_begin), clear (memsets, header), copies (user-pointer
 * vertices, the index span, the vertex range), inputs (setup_attributes), textures (tex_request), state
 * (state_capture), uniforms, indices (copy / quad list), commit (rq_commit). Each part carries one timer call. */
enum { XR_HEAD, XR_SETUP, XR_PRE, XR_RING, XR_CLEAR, XR_COPY, XR_INPUTS, XR_TEX, XR_STATE, XR_UNIF, XR_IDX, XR_COMMIT, XR_N };
static uint64_t g_xr[XR_N];
static unsigned g_xr_n;
#define XR_BEGIN(on_, t0_) uint64_t xr_t = (on_) && dpl_gxm_prof ? (t0_) : 0   /* g_xr_n counts the timed draws that commit */
#define XR(k_) do { if (xr_t) { uint64_t n_ = gp_now(); g_xr[k_] += n_ - xr_t; xr_t = n_; } } while (0)
static void xr_report(double fr)
{
    if (!g_xr_n || fr <= 0) return;
    static const char *const nm[XR_N] = { "head", "setup", "pre", "ring", "clear", "copies", "inputs", "textures", "state",
                                          "uniforms", "indices", "commit" };
    char line[700];
    double tot = 0;
    for (unsigned k = 0; k < XR_N; ++k) tot += (double)g_xr[k];
    unsigned o = (unsigned)snprintf(line, sizeof line, "  record side (xd3d_r_draw, timed draws, us a draw incl. ~%.2f us of timer a part): total %.1f |",
                                    g_gp_timer_ns / 1000.0, tot / g_xr_n);
    for (unsigned k = 0; k < XR_N && o + 32 < sizeof line; ++k)
        o += (unsigned)snprintf(line + o, sizeof line - o, " %s %.2f", nm[k], (double)g_xr[k] / g_xr_n);
    RLOG("%s\n", line);
    memset(g_xr, 0, sizeof g_xr);
    g_xr_n = 0;
}

static void rs_report(double fr);             /* gxm/recside.inc (included after this file) */
static void gp_report(double fr)
{
    ri_report(fr);
    xr_report(fr);
    rs_report(fr);
    if (!dpl_gxm_prof || fr <= 0) return;
    double ms = 1000.0 * fr, st = 0;
    for (unsigned k = 0; k < GP_N; ++k) st += (double)g_gp_stage[k];
    const double ds = g_gp_sdraws ? (double)g_gp_dseq / (double)g_gp_sdraws : 0.0;   /* timed draws -> all */
    RLOG("  render thread exec (gxmprof, 1 in %u timed): %.1f draws a frame (%.1f GXM direct), %.2f ms a frame in exec_draw's "
         "stages (%.1f us a draw): setup %.2f, inputs %.2f, texture make %.2f, texture bind %.2f, state %.2f, submit %.2f\n",
         GP_EVERY, g_gp_draws / fr, g_gp_direct / fr, st * ds / ms, g_gp_sdraws ? st / g_gp_sdraws : 0.0,
         g_gp_stage[GP_SETUP] * ds / ms, g_gp_stage[GP_INPUTS] * ds / ms, g_gp_stage[GP_TEXMAKE] * ds / ms,
         g_gp_stage[GP_TEXBIND] * ds / ms, g_gp_stage[GP_STATE] * ds / ms, g_gp_stage[GP_SUBMIT] * ds / ms);
    char line[600];
    const double rs = g_gp_srecs ? (double)g_gp_recs / (double)g_gp_srecs : 0.0;     /* timed records -> all */
    unsigned o = (unsigned)snprintf(line, sizeof line, "  render thread records (ms a frame (a frame)):");
    for (unsigned i = 0; i < GP_FNS && g_gp_fn[i].fn && o + 48 < sizeof line; ++i) {
        rq_fn f = g_gp_fn[i].fn;
        const char *nm = f == exec_draw ? "draw" : f == exec_series ? "series" : f == exec_present ? "present" : f == exec_clear ? "clear"
                       : f == exec_vis ? "scale" : f == exec_region ? "region" : f == rq_call_exec ? "call" : NULL;
        /* each kind's mean timed record x its count (one-off kinds are timed rarely: their time is a guess) */
        const double per = g_gp_fn[i].sn ? (double)g_gp_fn[i].us / g_gp_fn[i].sn : 0.0;
        if (nm) o += (unsigned)snprintf(line + o, sizeof line - o, " %s %.2f (%.1f)", nm, per * g_gp_fn[i].n / ms, g_gp_fn[i].n / fr);
        else o += (unsigned)snprintf(line + o, sizeof line - o, " %p %.2f (%.1f)", (void *)f, per * g_gp_fn[i].n / ms, g_gp_fn[i].n / fr);
        g_gp_fn[i].us = 0; g_gp_fn[i].n = g_gp_fn[i].sn = 0;
    }
    snprintf(line + o, sizeof line - o, "; other %.2f, vitaGL lock %.2f; timer %u ns a call\n", g_gp_other_us * rs / ms,
             g_gp_lock_us * rs / ms, g_gp_timer_ns);
    RLOG("%s", line);
    memset(g_gp_stage, 0, sizeof g_gp_stage);
    g_gp_draws = g_gp_direct = g_gp_sdraws = g_gp_dseq = 0;
    g_gp_lock_us = g_gp_other_us = 0;
    g_gp_recs = g_gp_srecs = g_gp_rseq = 0;
}
