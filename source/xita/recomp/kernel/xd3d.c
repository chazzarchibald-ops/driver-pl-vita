#include "xk_diag_poll.h"
/*
 * xd3d.c - Xbox D3D8 (XDK 3925) object model + default "null" renderer, and a minimal DirectSound.
 *
 * The recompiled game calls D3DDevice_xxx / D3DResource_xxx through xv_hle_<name>(c).  This file owns the
 * guest-visible object model: D3DResource headers { Common, Data, Lock [, Format, Size] } allocated in guest
 * RAM with pixel/vertex storage in PHYSICAL memory (Data = physical address, CPU pointer = 0x80000000|Data),
 * exactly like the Xbox runtime, so game code that pokes at headers (Halo's cache resources, D3DResource_Register
 * fix-ups) behaves.  Rendering calls go through the xd3d_r_* hooks; the weak defaults here only count and log
 * (host harness).  The Vita runtime overrides them with GXM (xv_d3d.c bridge).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>   /* xd3d_eq_16n (R428 B5) */
#endif
#include "xk.h"
#include "xk_owner_phase.h"
#include "xk_light_census.h"
#include "xk_clip_trial.h"
#include "xk_polygon_edge_trial.h"
#include "xd3d.h"
#include "xk_flare.h"
extern void xv_flare_barrier(unsigned) __attribute__((weak));
extern void xv_flare_report(unsigned) __attribute__((weak));
#include "../../runtime/xv_visibility.h"

#define D3DLOG(...) xk_os_log("[d3d] " __VA_ARGS__)

/* R428 B5 (region side): equal / not equal without newlib's generic C memcmp - it and its veneer were 0.79 % + 0.12 %
 * of the draw-core (region) thread on R426 (vita/runs/r426/vmprof3/top400.txt): the vertex-constant dedup
 * (xd3d_dpl.inc: dpl_vs_constants' rows, 1-4 words; xd3d_vsc_unchanged's cross-page chunks, 1-16 words) and the
 * pixel-shader shadow (psdef_load, 240 bytes). The same answer as memcmp(a, b, n * 4) == 0: the bits are compared,
 * never as floats (-0 and +0 differ, NaNs by their bits), every byte of the same span; no early exit (the dedup's
 * rows are mostly equal). Loads through memcpy: any alignment, any object type. */
static inline int xd3d_eq_w(const void *a_, const void *b_, unsigned n)
{
    const uint8_t *a = (const uint8_t *)a_, *b = (const uint8_t *)b_;
    uint32_t d = 0;
    for (unsigned i = 0; i < n; ++i) {
        uint32_t x, y;
        memcpy(&x, a + i * 4u, 4); memcpy(&y, b + i * 4u, 4);
        d |= x ^ y;
    }
    return d == 0;
}
/* n bytes the same, n a multiple of 16: NEON on the Vita (gxm/recside.inc's same_16n; vld1.8 takes any alignment),
 * xd3d_eq_w's words elsewhere (the host builds) */
static inline int xd3d_eq_16n(const void *a_, const void *b_, unsigned n)
{
#if defined(__ARM_NEON)
    const uint8_t *a = (const uint8_t *)a_, *b = (const uint8_t *)b_;
    uint8x16_t acc = vdupq_n_u8(0);
    for (unsigned i = 0; i < n; i += 16u) acc = vorrq_u8(acc, veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
    const uint64x2_t q = vreinterpretq_u64_u8(acc);
    return (vgetq_lane_u64(q, 0) | vgetq_lane_u64(q, 1)) == 0;
#else
    return xd3d_eq_w(a_, b_, n / 4u);
#endif
}

/* ---- Xbox D3D constants ---------------------------------------------------------------------- */
#define X_D3DCOMMON_REFCOUNT_MASK      0x0000FFFFu
#define X_D3DCOMMON_TYPE_VERTEXBUFFER  0x00000000u
#define X_D3DCOMMON_TYPE_INDEXBUFFER   0x00010000u
#define X_D3DCOMMON_TYPE_PUSHBUFFER    0x00020000u
#define X_D3DCOMMON_TYPE_PALETTE       0x00030000u
#define X_D3DCOMMON_TYPE_TEXTURE       0x00040000u
#define X_D3DCOMMON_TYPE_SURFACE       0x00050000u
#define X_D3DCOMMON_TYPE_FIXUP         0x00060000u
#define X_D3DCOMMON_D3DCREATED         0x01000000u
#define X_D3DCOMMON_ISLOCKED           0x02000000u

#define RES_COMMON(r)  X_M32(r)
#define RES_DATA(r)    X_M32((r) + 4)
#define RES_LOCK(r)    X_M32((r) + 8)
#define PC_FORMAT(r)   X_M32((r) + 12)
#define PC_SIZE(r)     X_M32((r) + 16)
#define SURF_PARENT(r) X_M32((r) + 20)

/* Reference counts (the low bits of the common word): AddRef / Release reach them from the game thread and, with
 * the draw passes on the render thread (dpl_offload.c), from that one too - the same surfaces (the back buffer:
 * GetBackBuffer2 + Release on core 0 while the passes AddRef / Release it), so both are atomic. */
static inline void res_ref(uint32_t r)
{
    if (r & 3u) { RES_COMMON(r)++; return; }
    __atomic_add_fetch((uint32_t *)X_G(r), 1u, __ATOMIC_ACQ_REL);
}
#define GUEST_PTR(phys) (0x80000000u | ((phys) & 0x03FFFFFFu))

/* the exported D3D globals inside the image (from halo_symbols.json) */
extern const uint32_t xv_d3d_g_pDevice_va;          /* D3D8__VAR__D3D_g_pDevice */
uint32_t g_xd3d_device;                             /* guest D3DDevice struct */
#define DEVICE_SIZE 0x4000
#define DEVICE_SWAPCALLBACK_OFFSET 0x24E8           /* D3DDevice__m_SwapCallback_OFFSET (3925) */

typedef enum { FMT_8 = 8, FMT_16 = 16, FMT_32 = 32, FMT_DXT1 = 4, FMT_DXT35 = 8 } fmt_bpp;
static unsigned fmt_bits(unsigned f)
{
    switch (f) {
    case 0x00: case 0x01: case 0x0B: case 0x13: case 0x19: case 0x1B: case 0x1F: return 8;
    case 0x0C: return 4;                                                                 /* DXT1 */
    case 0x0E: case 0x0F: return 8;                                                      /* DXT3/5 (per pixel) */
    case 0x06: case 0x07: case 0x12: case 0x1E: case 0x2A: case 0x2B: case 0x2E: case 0x2F: case 0x33: case 0x36:
    case 0x3A: case 0x3B: case 0x3C: case 0x3F: case 0x40: case 0x41: return 32;
    default: return 16;
    }
}
static int fmt_is_dxt(unsigned f) { return f == 0x0C || f == 0x0E || f == 0x0F; }
static int fmt_is_linear(unsigned f) { return (f >= 0x10 && f <= 0x1F && f != 0x19 && f != 0x1A) || (f >= 0x2E && f <= 0x31) || f == 0x35 || f == 0x36 || f == 0x37 || (f >= 0x3D && f <= 0x41) || f == 0x20 || f == 0x22; }
static unsigned log2u(unsigned v) { unsigned l = 0; while ((1u << l) < v) l++; return l; }

static uint32_t level_bytes(unsigned f, unsigned w, unsigned h, unsigned d)
{
    if (fmt_is_dxt(f)) { unsigned bw = (w + 3) / 4, bh = (h + 3) / 4; if (bw < 1) bw = 1; if (bh < 1) bh = 1; return bw * bh * (f == 0x0C ? 8 : 16) * d; }
    unsigned pitch = w * fmt_bits(f) / 8; if (fmt_is_linear(f)) pitch = (pitch + 63) & ~63u;
    return pitch * h * d;
}

static uint32_t new_header(uint32_t type, unsigned size)
{
    uint32_t h = xk_kalloc(size < 64 ? 64 : size);
    RES_COMMON(h) = 1 | type | X_D3DCOMMON_D3DCREATED;
    return h;
}

/* ---- device ------------------------------------------------------------------------------------ */
xd3d_state_t xd3d_state;
static int ps_synced;
/* NV2A has 136 instruction slots. Halo preloads VS 10/9/27 and switches
 * between them with SelectVertexShader(0, address). A null handle preserves
 * the declaration; it does not disable the selected resident program. */
#define XD3D_VS_SLOTS 136u
static uint32_t g_vs_program[XD3D_VS_SLOTS];
static uint16_t g_vs_owner[XD3D_VS_SLOTS]; /* start + 1, zero = never loaded */
static uint16_t g_vs_length[XD3D_VS_SLOTS];
static struct { uint32_t prim; unsigned verts, begins_in_frame, setdata_in_frame; } g_im;
static float g_im_cur[16][4];
static xd3d_im_vtx g_im_v[1024];
static int g_im_passthrough;
int xd3d_im_passthrough(void) { return g_im_passthrough; }
const float (*xd3d_current_attributes(void))[4] { return g_im_cur; }
/* Per-frame histogram of HLE entry points (host: XV_D3D_HIST=<frame> logs that frame's counts; also
 * dumped once on the Vita when the log asks).  Cheap enough to leave in: one strcmp-free table walk. */
#define XD3D_HIST_MAX 128
static struct { const char *name; unsigned n; } g_hist[XD3D_HIST_MAX]; static unsigned g_hist_n;
void xd3d_ds_check(const char *where, uint32_t eip);
/* r266 (DPL's OWN CORE flicker, a race - none with the passes on core 0 or SYNC): a D3D call made by another thread
 * (the game's) while the region thread runs its passes - both use xd3d_state - noted by name for the 5 s line
 * (xd3d_rgx_report). xd3d_rg_tp: the region thread's TPIDRURO, set by dpl_offload.c when that thread starts. */
extern volatile int dpl_render_rg_busy __attribute__((weak));
uint32_t xd3d_rg_tp;
/* r267: the sound HLEs (their own state, under the DS lock) only counted; the D3D ones by name and guest caller (the
 * return address at the call), and each new pair once with the stack's code pointers */
static struct { const char *name; uint32_t ret; unsigned n; } g_rgx[24];
static unsigned g_rgx_n, g_rgx_lost, g_rgx_total, g_rgx_sound, g_rgx_traced, g_rgx_joins;
/* r268, the fix (r267 on the device: the game thread's ticks draw a mesh at once - 0x1BAEDB -> 0x1D7361 -> 0x24D4B1 ->
 * 0x263ED3: SetTexture 0x24A12E, SetPalette x4 0x26BA64.., SetIndices 0x26ADA7, SetStreamSource 0x26ADB2, then the draw -
 * while the region thread draws the frame from the same xd3d_state: its draws took the tick's index / vertex buffers
 * and textures, the whole-frame flicker of OWN CORE). int xd3d_rg_guard = 1: such a call waits for the region first,
 * as the ring's records already did (rq_begin); the region's state is its own again when the game thread changes it.
 * GetVisibilityTestResult (a read, ~10 a second from the cull) is left out: joining there would end the overlap. */
int xd3d_rg_guard = 1;
uint32_t xd3d_rg_aux_waits;                      /* r278: of those waits, the ones on the tick thread (statistics) */
void dpl_offload_rg_join(const char *why) __attribute__((weak));
static void rgx_note(const char *name)
{
    if (strstr(name, "Sound")) { g_rgx_sound++; return; }
    g_rgx_total++;
    if (xd3d_rg_guard && dpl_offload_rg_join && strcmp(name, "D3DDevice_GetVisibilityTestResult")) {
        g_rgx_joins++;
        if (xk_on_aux()) xd3d_rg_aux_waits++;     /* r278: a tick batch (mid-frame start) waited for the region */
        dpl_offload_rg_join("a D3D state call from another thread");
    }
    const uint32_t esp = xk_cur ? xk_cur->ctx.r[4] : 0u, ret = esp ? X_M32(esp) : 0u;
    for (unsigned i = 0; i < g_rgx_n; ++i) if (g_rgx[i].name == name && g_rgx[i].ret == ret) { g_rgx[i].n++; return; }
    if (g_rgx_n < 24) { g_rgx[g_rgx_n].name = name; g_rgx[g_rgx_n].ret = ret; g_rgx[g_rgx_n].n = 1; g_rgx_n++; } else g_rgx_lost++;
    if (esp && g_rgx_traced < 32) {
        g_rgx_traced++;
        char sb[400]; int k = 0;
        for (unsigned j = 0; j < 96 && k < 380; ++j) { uint32_t w = X_M32(esp + 4 * j); if (w >= 0x11000 && w < 0x3A0000) k += snprintf(sb + k, sizeof sb - k, " %X", w); }
        D3DLOG("[rgx] %s from %08X while the region ran (thread %d, esp %08X); stack code pointers:%s\n", name, ret,
               xk_cur ? xk_cur->id : -1, esp, sb);
    }
}
#if defined(XV_GAME_DPL)
static void ds_v_report(void);   /* R443 (port, 11-15): FIXED DT: the DS backstop's count (xd3d_dpl.inc), in this 5 s block */
void xd3d_vsc_store_report(void);   /* R456 (material 11-22, B (2) v2): the direct store's line (xd3d_dpl.inc), in this 5 s block */
#endif
void xd3d_rgx_report(void)
{
#if defined(XV_GAME_DPL)
    ds_v_report();
    xd3d_vsc_store_report();
#endif
    if (!g_rgx_total) { g_rgx_sound = 0; return; }
    char line[600]; int o = snprintf(line, sizeof line, "[fail] D3D calls from another thread while the region ran (5 s): %u (and %u sound; "
                                     "%u waited for the region, guard %s):", g_rgx_total, g_rgx_sound, g_rgx_joins, xd3d_rg_guard ? "on" : "off");
    g_rgx_joins = 0;
    for (unsigned i = 0; i < g_rgx_n && o < (int)sizeof line - 56; ++i)
        o += snprintf(line + o, sizeof line - o, " %s@%X x%u", g_rgx[i].name, g_rgx[i].ret, g_rgx[i].n);
    if (g_rgx_lost) snprintf(line + o, sizeof line - o, " (+%u more)", g_rgx_lost);
    D3DLOG("%s\n", line);
    g_rgx_n = 0; g_rgx_lost = 0; g_rgx_total = 0; g_rgx_sound = 0;
}
/* B3 #1a (M4 11-11; dpl_offload.c's dpl_offload_join_handoff): the S window - from the frame start to the hand-off, the
 * game thread's render frame runs beside region N-1. Opened and closed by dpl_offload.c on that thread; xs_mine() is that
 * thread inside it. There SetViewport and Clear are deferred (their arguments copied now) and replayed by xd3d_s_replay
 * after the join, in S's order; GetBackBuffer2, and GetDesc / Release on the back buffer, run at once (device-creation
 * constants and an atomic count: nothing the region changes) and skip rgx_note; any other D3D call closes the window
 * first (dpl_offload_s_d3d: the join, the replay) and then runs as today. The host builds: xs_mine() is 0 (their code
 * is unchanged); XD3D_S_HOST_TEST builds it on the host for M4's replay test, S's thread then xd3d_s_host_cur. */
#if defined(__vita__) || defined(XD3D_S_HOST_TEST)
#define XD3D_S 1
#if defined(__vita__)
#define XD3D_S_CUR() xk_host_tp()
#else
extern uint32_t xd3d_s_host_cur;                 /* (the host test: the "thread" making the call) */
#define XD3D_S_CUR() xd3d_s_host_cur
#endif
/* the window (0 / 1 B3 / 2 VERIFY) and S's thread: 64 bytes on a 64-byte boundary, so nothing else shares their cache lines
 * (the A9's are 32 bytes; v2 DEF-3: v1's aligned(64) bound only the next array, and xd3d_s_exempt sat in the window's line,
 * which the region reads at every D3D call); the counts below are written by core 0 only */
struct xd3d_s_hot { int window; uint32_t tp; uint32_t pad[14]; } __attribute__((aligned(64)));
struct xd3d_s_hot xd3d_s_hot;
#define xd3d_s_window (xd3d_s_hot.window)
#define xd3d_s_tp (xd3d_s_hot.tp)
uint32_t xd3d_s_deferred[2], xd3d_s_exempt, xd3d_s_qfull;   /* viewports, clears deferred; exempt reads; queue-full closes */
void dpl_offload_s_d3d(const char *name, uint32_t ret) __attribute__((weak));
void xd3d_s_replay(void);
static struct { uint32_t kind, w[6]; } g_xs[8];   /* the deferred calls: 1 SetViewport (6 dwords), 2 Clear (4) */
static unsigned g_xs_n;
static inline int xs_mine(void) { return __builtin_expect(xd3d_s_window != 0, 0) && XD3D_S_CUR() == xd3d_s_tp; }
static void xs_other(const char *name)
{
    if (dpl_offload_s_d3d) dpl_offload_s_d3d(name, xk_cur ? X_M32(xk_cur->ctx.r[4]) : 0u);
    else { xd3d_s_window = 0; xd3d_s_replay(); }
}
/* Inside the window, on S's thread (XD3D_COUNT's check, below; xd3d_count itself is unchanged, so its inlining is
 * today's): ok 0 - any other call: close the window (join + replay) first, then it is counted as today; 1 an exempt read
 * (counted), 2 a deferrable call (SetViewport / Clear: they defer themselves) - those two skip xd3d_count (rgx_note)
 * and are only counted in the histogram (xd3d_hist_s). 1 when S's call is exempt or deferrable. */
static __attribute__((noinline)) int xs_check(const char *name, int ok)
{
    if (XD3D_S_CUR() != xd3d_s_tp) return 0;    /* another thread (the region, the tick thread) */
    if (ok == 1) { xd3d_s_exempt++; return 1; }
    if (!ok && strstr(name, "Sound")) return 0;  /* (v2, XD3D-3) DirectSound: its own state under the DS lock, as rgx_note */
    if (ok == 2) return 1;
    xs_other(name);                              /* closes the window (join + replay) before this call */
    return 0;
}
static __attribute__((noinline)) void xd3d_hist_s(const char *name)   /* xd3d_count's histogram half, without rgx_note */
{
    static int on = -1; if (on < 0) on = (getenv("XV_D3D_HIST") != NULL) || (getenv("XV_DS_CHECK") != NULL);
    if (!on) return;
    { static int dbg = -1; if (dbg < 0) dbg = getenv("XV_DS_CHECK") != NULL; if (dbg) xd3d_ds_check(name, 0); }
    for (unsigned i = 0; i < g_hist_n; ++i) if (g_hist[i].name == name) { g_hist[i].n++; return; }
    if (g_hist_n < XD3D_HIST_MAX) { g_hist[g_hist_n].name = name; g_hist[g_hist_n].n = 1; g_hist_n++; }
}
#endif
static inline void xd3d_count(const char *name)
{
#if defined(__vita__)
    if (__builtin_expect(&dpl_render_rg_busy != NULL && dpl_render_rg_busy, 0) && xd3d_rg_tp && xk_host_tp() != xd3d_rg_tp)
        rgx_note(name);
#endif
    static int on = -1; if (on < 0) on = (getenv("XV_D3D_HIST") != NULL) || (getenv("XV_DS_CHECK") != NULL);
    if (!on) return;                                           /* ~4000 calls/frame: only walk the table when asked */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("XV_DS_CHECK") != NULL; if (dbg) xd3d_ds_check(name, 0); }
    for (unsigned i = 0; i < g_hist_n; ++i) if (g_hist[i].name == name) { g_hist[i].n++; return; }
    if (g_hist_n < XD3D_HIST_MAX) { g_hist[g_hist_n].name = name; g_hist[g_hist_n].n = 1; g_hist_n++; }
}
#if defined(XD3D_S)   /* B3: S's own D3D calls inside the window (xs_check, above) */
#define XD3D_COUNT(nm) do { if (__builtin_expect(xd3d_s_window != 0, 0)) (void)xs_check(nm, 0); xd3d_count(nm); } while (0)
#define XD3D_S_COUNT(nm, ok) do { if (__builtin_expect(xd3d_s_window != 0, 0) && xs_check(nm, ok)) xd3d_hist_s(nm); else xd3d_count(nm); } while (0)
#define XD3D_EXEMPT(nm, ok) XD3D_S_COUNT(nm, (ok) ? 1 : 0)
#else
#define XD3D_COUNT(nm) xd3d_count(nm)
#define XD3D_EXEMPT(nm, ok) xd3d_count(nm)
#endif
int  xd3d_hist_active(void);                                 /* true during the XV_D3D_HIST frame */
#define XD3D_RET(nm) do { if (xd3d_hist_active()) { D3DLOG("[hist] %s from %08X\n", nm, X_M32(c->r[4])); \
    char sb_[400]; int sn_ = 0; for (unsigned i_ = 0; i_ < 40 && sn_ < 380; ++i_) { uint32_t w_ = X_M32(c->r[4] + 4 * i_); if (w_ >= 0x11000 && w_ < 0x3A0000) sn_ += snprintf(sb_ + sn_, sizeof sb_ - sn_, " %X", w_); } \
    D3DLOG("[hist]   stack code ptrs:%s\n", sb_); } } while (0)
void xd3d_hist_dump(const char *tag)
{
    for (unsigned i = 0; i < g_hist_n; ++i) if (g_hist[i].n) D3DLOG("%s %5u %s\n", tag, g_hist[i].n, g_hist[i].name);
}
void xd3d_hist_reset(void) { for (unsigned i = 0; i < g_hist_n; ++i) g_hist[i].n = 0; }

void xd3d_r_im_end(uint32_t prim, const xd3d_im_vtx *v, unsigned n) __attribute__((weak));
void xd3d_r_im_end(uint32_t prim, const xd3d_im_vtx *v, unsigned n) { (void)prim; (void)v; (void)n; }
static void im_set2(const char *src, unsigned reg, float x, float y, float z, float w)
{
    static unsigned dbg;
    if (dbg < 30 && xd3d_frame() > 0) { dbg++; xk_os_log("[im] %s r%u = %.2f %.2f %.2f %.2f\n", src, reg & 15, x, y, z, w); }
    /* XDK 3925 SetVertexData4f(-1, ...) emits NV097_SET_VERTEX4F (0x1518),
     * a completed, already transformed vertex. It is not attribute register 15. */
    if (reg == UINT32_MAX) { reg = 0; g_im_passthrough = 1; }
    else if (reg >= 16) return;
    g_im_cur[reg][0] = x; g_im_cur[reg][1] = y; g_im_cur[reg][2] = z; g_im_cur[reg][3] = w;
    if (reg == 0 && g_im.verts < 1024) memcpy(&g_im_v[g_im.verts++], g_im_cur, sizeof g_im_cur);   /* writing v0 completes a vertex */
    g_im.setdata_in_frame++;
}
#define im_set(...) im_set2("?", __VA_ARGS__)
static float f32arg(xctx *c, unsigned i) { float f; uint32_t v = X_ARG(i); memcpy(&f, &v, 4); return f; }
static struct { uint32_t vblank_cb, swap_cb; unsigned frame, draws, draws_total, clears; uint32_t backbuffer, depth; unsigned width, height; } g_dev;
uint32_t xd3d_backbuffer_data(void) { return g_dev.backbuffer ? RES_DATA(g_dev.backbuffer) : 0; }
static int g_hist_frame = -2;
static unsigned g_remote_hist_frame;
static int g_remote_hist_on;
int xv_remote_take_draw_trace(void) __attribute__((weak));
static float g_vp_rows[4][4]; static unsigned g_vp_frame = 0xFFFFFFFFu;   /* view-projection of the frame's first world draw */
static struct { uint32_t m; unsigned n; uint32_t last; } g_hm[128]; static unsigned g_nhm;   /* NV2A methods poked in the hist frame */
/* XV_D3D_HIST=<frame> traces an absolute frame; XV_D3D_HIST_LEVEL=<n> traces the n-th frame after a
 * non-UI map started streaming (level loads take a variable number of frames, this does not drift) */
static int hist_level_rel = -1, hist_level_base = -1;
static void hist_remote_track(void)
{
    /* Frame selection is owned here; render-side diagnostic readers may also
     * consult it. Keep those optional scalar observations free of data races.
     * The disabled hot path needs only a relaxed load, not a per-draw fence. */
    if(__atomic_load_n(&g_remote_hist_on,__ATOMIC_RELAXED) &&
       __atomic_load_n(&g_remote_hist_frame,__ATOMIC_RELAXED)==g_dev.frame) {
        D3DLOG("hist: remote frame %u completed; diagnostic timing excluded\n",g_remote_hist_frame);
        __atomic_store_n(&g_remote_hist_on,0,__ATOMIC_RELEASE);
    }
    if(xv_remote_take_draw_trace && xv_remote_take_draw_trace()) {
        __atomic_store_n(&g_remote_hist_frame,g_dev.frame+1,__ATOMIC_RELAXED);
        __atomic_store_n(&g_remote_hist_on,1,__ATOMIC_RELEASE);
        D3DLOG("hist: remote one-frame request -> tracing frame %u; diagnostic timing excluded\n",g_remote_hist_frame);
    }
}
static void hist_level_track(void)
{
    hist_remote_track();
    if(xv_diag_poll_hist()) {
        g_hist_frame=(int)g_dev.frame+1;
        D3DLOG("hist: on-demand trace of frame %d\n",g_hist_frame);
    }
    {   /* XV_POKE_F32=<va>:<float>[,<va>:<float>]: write guest floats every frame (experiments on loaded tags) */
        static int pinit; static uint32_t pva[8]; static float pval[8]; static int pn;
        if (!pinit) { pinit = 1; const char *e = getenv("XV_POKE_F32"); while (e && *e && pn < 8) { unsigned va; float v; if (sscanf(e, "%x:%f", &va, &v) == 2) { pva[pn] = va; pval[pn] = v; pn++; } const char *c2 = strchr(e, ','); e = c2 ? c2 + 1 : NULL; } }
        if (!xk_file_in_ui_map) for (int i = 0; i < pn; ++i) memcpy(X_GWN(pva[i], 4), &pval[i], 4);   /* only inside a real level */
    }
    if (hist_level_rel == -1) { const char *e = getenv("XV_D3D_HIST_LEVEL"); hist_level_rel = e ? atoi(e) : -2; }
    if (hist_level_rel < 0 || hist_level_base >= 0) return;
    if (!xk_file_in_ui_map) { hist_level_base = (int)g_dev.frame; g_hist_frame = hist_level_base + hist_level_rel; D3DLOG("hist: level started at frame %d, tracing frame %d\n", hist_level_base, g_hist_frame); }
}
void xd3d_hist_arm(void) { g_hist_frame = (int)g_dev.frame + 1; D3DLOG("hist: armed by screenshot -> tracing frame %d\n", g_hist_frame); }
int xd3d_hist_active(void)
{
    if (g_hist_frame == -2) { const char *e = getenv("XV_D3D_HIST"); g_hist_frame = e ? atoi(e) : -1; }
    static unsigned count;
    if (!count) { const char *e = getenv("XV_D3D_HIST_COUNT"); int n = e ? atoi(e) : 1; count = n > 0 && n <= 120 ? (unsigned)n : 1; }
    return g_hist_frame >= 0 && g_dev.frame + 1 >= (unsigned)g_hist_frame &&
           g_dev.frame + 1 - (unsigned)g_hist_frame < count;
}

int xd3d_vertex_trace_active(void)
{
    /* Remote range capture must not enable the full histogram's per-vertex
     * hashing, transformed-position dump or packed-layout bypass. On hardware
     * that diagnostic work can stall a solo match long enough to time out. */
    if(__atomic_load_n(&g_remote_hist_on,__ATOMIC_RELAXED) &&
       g_dev.frame+1==__atomic_load_n(&g_remote_hist_frame,__ATOMIC_RELAXED))return 1;
    return xd3d_hist_active();
}

void xd3d_r_present(unsigned frame, unsigned draws) __attribute__((weak));
/* XV_D3D_HIST_SMALL=<n>[,<min frame>]: trace the frame after the first Present with <= n draws (loading screen) */
void xd3d_hist_small_check(unsigned frame, unsigned draws)
{
    static int small = -1, small_min = 0; if (small == -1) { const char *e = getenv("XV_D3D_HIST_SMALL"); small = e ? atoi(e) : -2; if (e && strchr(e, ',')) small_min = atoi(strchr(e, ',') + 1); }
    if (small >= 0 && (int)frame >= small_min && g_hist_frame < 0 && (int)draws <= small) { g_hist_frame = (int)frame + 2; D3DLOG("hist: small frame %u (%u draws) -> tracing frame %d\n", frame, draws, g_hist_frame); small = -3; }
}
void xd3d_r_present(unsigned frame, unsigned draws) { if (frame < 10 || frame % 60 == 0) D3DLOG("Present #%u (%u draws, %u clears)\n", frame, draws, g_dev.clears); xd3d_hist_small_check(frame, draws); }
void xd3d_hist_tex_check(void)
{   /* XV_D3D_HIST_TEX=<texture header>: trace the frame after the first draw that binds this texture */
    static uint32_t want = 1; if (want == 1) { const char *e = getenv("XV_D3D_HIST_TEX"); want = e ? (uint32_t)strtoul(e, NULL, 16) : 0; }
    if (want && g_hist_frame < 0) for (unsigned t = 0; t < 4; ++t) if (xd3d_state.texture[t] == want || (xd3d_state.texture[t] && (X_M32(xd3d_state.texture[t] + 4) | 0x80000000u) == (want | 0x80000000u))) { g_hist_frame = (int)g_dev.frame + 1; D3DLOG("hist: texture %08X bound at frame %u -> tracing frame %d\n", want, g_dev.frame, g_hist_frame); want = 0; break; }
}
void xd3d_r_draw(xctx *c, int indexed, uint32_t prim, uint32_t count, uint32_t data) __attribute__((weak));
void xd3d_r_draw(xctx *c, int indexed, uint32_t prim, uint32_t count, uint32_t data)
{
    (void)c;
    static unsigned logged; if (logged++ >= 40) return;
    uint32_t vs = xd3d_state.vs_program, fnv = (vs & 1) ? X_M32((vs & ~1u) + 12) : 0;
    D3DLOG("Draw%s(prim %u, n %u, %08X) vs %08X%s%s fnv %08X vb %08X+%u tex %08X ps %08X cull %u z %u\n",
           indexed ? "Idx" : "", prim, count, data, vs, (vs & 1) ? "" : " FVF", "", fnv,
           xd3d_state.stream_vb[0] ? X_M32(xd3d_state.stream_vb[0] + 4) : 0, xd3d_state.stream_stride[0],
           xd3d_state.texture[0], xd3d_state.ps_def, xd3d_state.cull, xd3d_state.z_enable);
#if defined(XV_GAME_DPL)
    /* XV_DUMP_VAF=1: the vertex attribute format (SelectVertexShaderDirect) and the first vertices, as floats
     * and as words, for the first draws - what the renderer must feed each v-register */
    static int dump = -1; if (dump < 0) { const char *e = getenv("XV_DUMP_VAF"); dump = e && atoi(e); }
    if (dump && logged <= 12 && xd3d_state.vaf) {
        for (unsigned r = 0; r < 16; ++r) {
            uint32_t e = xd3d_state.vaf + r * 16, fmt = X_M32(e + 8);
            if (fmt != 0x02) D3DLOG("  v%u: stream %u offset %u format %02X\n", r, X_M32(e), X_M32(e + 4), fmt);
        }
        uint32_t vb = xd3d_state.stream_vb[0], stride = xd3d_state.stream_stride[0];
        uint32_t base = vb ? (xd3d_state.up_draw ? X_M32(vb + 4) : (0x80000000u | X_M32(vb + 4))) : 0;
        for (unsigned v = 0; base && v < 4 && v < count; ++v) {
            char line[256]; int k = 0;
            for (unsigned w = 0; w < stride / 4 && w < 12; ++w) {
                uint32_t u = X_M32(base + (indexed ? 0 : data * stride) + v * stride + w * 4); float f; memcpy(&f, &u, 4);
                k += snprintf(line + k, sizeof line - k, " %08X(%g)", u, f);
            }
            D3DLOG("  vertex %u:%s\n", v, line);
        }
    }
#endif
}
void xd3d_r_state(const char *what, uint32_t a, uint32_t b, uint32_t v) __attribute__((weak));
void xd3d_r_state(const char *what, uint32_t a, uint32_t b, uint32_t v) { static unsigned n; if (n++ < 40) D3DLOG("%s(%u, %u, %08X)\n", what, a, b, v); }

unsigned xd3d_frame(void) { return g_dev.frame; }
/* Pad record/replay index: count from the frame gameplay begins (player 0 unit first valid), not from boot.
 * Booting and loading a level take a run-dependent number of Present frames, so a boot-relative index makes a
 * frame-indexed replay drift; a gameplay-relative index lines up in every run.  0 while still in menus/loading. */
static unsigned g_pad_origin;
unsigned xd3d_pad_frame(void)
{
    if (!g_pad_origin) {
        uint32_t pl = X_M32(0x276794u);
        uint32_t unit = pl ? X_M32(pl + 0x10) : 0xFFFFFFFFu;
        if (pl && unit != 0xFFFFFFFFu) g_pad_origin = g_dev.frame ? g_dev.frame : 1;
        else return g_dev.frame;   /* pre-gameplay: boot frame (< 1000000) */
    }
    /* Menus index by boot frame (small, deterministic); gameplay by a rebased counter starting at
     * 1000000 so the two ranges never collide.  The variable part - how many boot frames the level load
     * takes - lands entirely in the gap, so record and replay line up on both sides. */
    return 1000000u + (g_dev.frame - g_pad_origin);
}

static void call_guest(xctx *c, uint32_t fn, uint32_t arg)
{
    /* This host boundary owns the callback's argument and return slot. Halo's
     * vblank callback (0xBB4E0) ends in plain RET, leaving the argument behind;
     * other callbacks use RET 4. Restore the entry SP for both conventions.
     * Otherwise vblank leaks 240 bytes/s, eventually writing through unrelated
     * guest memory below its stack (including map-resident model vertices). */
    uint32_t sp = c->r[4];
    X_PUSH32(arg); X_PUSH32(0xDEAD0010u); xv_call(c, fn);
    c->r[4] = sp;
}

/* HRESULT Direct3D_CreateDevice(Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface) */
void xv_hle_Direct3D_CreateDevice(xctx *c)
{ XD3D_COUNT("Direct3D_CreateDevice"); xd3d_state.color_mask = 0x01010101u;
    xd3d_state.stencil = xv_stencil_default();
    uint32_t pp = X_ARG(4);
    if (!g_xd3d_device) {
        for (unsigned i = 0; i < 16; i++) g_im_cur[i][3] = 1.0f;
        g_xd3d_device = xk_kalloc(DEVICE_SIZE);
        g_dev.width = pp ? X_M32(pp) : 640; g_dev.height = pp ? X_M32(pp + 4) : 480;
        if (!g_dev.width) g_dev.width = 640; if (!g_dev.height) g_dev.height = 480;
        /* back buffer + depth surfaces: A8R8G8B8 / D24S8, linear */
        g_dev.backbuffer = new_header(X_D3DCOMMON_TYPE_SURFACE, 32);
        uint32_t pitch = (g_dev.width * 4 + 63) & ~63u;
        RES_DATA(g_dev.backbuffer) = xk_phys_alloc(pitch * g_dev.height, 4096, 0, 0, 1);
        PC_FORMAT(g_dev.backbuffer) = (0x12u << 8) | (2u << 4) | 1u;         /* LIN_A8R8G8B8, 2D */
        PC_SIZE(g_dev.backbuffer) = ((g_dev.width - 1) & 0xFFF) | (((g_dev.height - 1) & 0xFFF) << 12) | (((pitch / 64) - 1) << 24);
        g_dev.depth = new_header(X_D3DCOMMON_TYPE_SURFACE, 32);
        RES_DATA(g_dev.depth) = xk_phys_alloc(pitch * g_dev.height, 4096, 0, 0, 1);
        PC_FORMAT(g_dev.depth) = (0x2Eu << 8) | (2u << 4) | 1u;              /* LIN_D24S8 */
        PC_SIZE(g_dev.depth) = PC_SIZE(g_dev.backbuffer);
        D3DLOG("CreateDevice %ux%u, device struct at %08X\n", g_dev.width, g_dev.height, g_xd3d_device);
    }
    if (xv_d3d_g_pDevice_va) X_W32(xv_d3d_g_pDevice_va) = g_xd3d_device;
    if (X_ARG(5)) X_W32(X_ARG(5)) = g_xd3d_device;
    c->r[0] = 0; X_RET(6);
}
void xv_hle_D3DDevice_Release(xctx *c) { XD3D_COUNT("D3DDevice_Release"); c->r[0] = 0; X_RET(0); }
void xv_hle_D3D_SetPushBufferSize(xctx *c) { XD3D_COUNT("D3D_SetPushBufferSize"); c->r[0] = 0; X_RET(2); }
#if defined(XV_GAME_DPL)
/* DPL: the original (0x294920) copies D3D's static D3DCAPS8 (0xD4 bytes, 0x312630, initialised in the image:
 * 4096x4096 textures, 4 stages, 16 streams, 96 vertex constants). D3DX sizes textures against it. */
void xv_hle_D3DDevice_GetDeviceCaps(xctx *c) { XD3D_COUNT("D3DDevice_GetDeviceCaps"); for (unsigned i = 0; i < 0xD4; i += 4) X_W32(X_ARG(0) + i) = X_M32(0x00312630u + i); c->r[0] = 0; X_RET(1); }
#else
void xv_hle_D3DDevice_GetDeviceCaps(xctx *c) { XD3D_COUNT("D3DDevice_GetDeviceCaps"); memset(X_GWN(X_ARG(0), 0x150), 0, 0x150); X_W32(X_ARG(0) + 0x08) = 0x000E0000; X_W32(X_ARG(0) + 0x30) = 8; c->r[0] = 0; X_RET(1); }
#endif
void xv_hle_CMiniport_GetDisplayCapabilities(xctx *c) { XD3D_COUNT("CMiniport_GetDisplayCapabilities"); c->r[0] = 0x00000000; X_RET(0); }
void xv_hle_CDevice_InitializeFrameBuffers(xctx *c) { XD3D_COUNT("CDevice_InitializeFrameBuffers"); c->r[0] = 0; X_RET(1); }
void xv_hle_CDevice_KickOff(xctx *c) { XD3D_COUNT("CDevice_KickOff"); X_RET(0); }
void xv_hle_CDevice_MakeSpace(xctx *c) { XD3D_COUNT("CDevice_MakeSpace"); X_RET(0); }
void xv_hle_D3DDevice_KickPushBuffer(xctx *c) { XD3D_COUNT("D3DDevice_KickPushBuffer"); X_RET(0); }
void xv_hle_XMETAL_StartPush(xctx *c) { XD3D_COUNT("XMETAL_StartPush"); c->r[0] = 0; X_RET(1); }
void xv_hle_D3DDevice_IsBusy(xctx *c) { XD3D_COUNT("D3DDevice_IsBusy"); c->r[0] = 0; X_RET(0); }
void xv_hle_D3DDevice_BlockUntilVerticalBlank(xctx *c) { XD3D_COUNT("D3DDevice_BlockUntilVerticalBlank"); xk_yield(); X_RET(0); }
/* Real hardware raises vblank interrupts at 60 Hz regardless of Present; Halo's frame limiter counts
 * them.  A kernel guest thread invokes the registered callback every 16.7 ms. */
/* Vblank on demand: Halo paces frames by spinning (Sleep(0)/yield) in its vblank-count wait loop
 * (3925: 0xBB060..0xBB0F3) until the callback has advanced the counter.  At 10 fps that spin is pure loss
 * (up to 16.7 ms per frame), so when the game thread yields from inside that loop we wake the vblank
 * thread early and let it run next (the callback must stay on that thread: running it inline on the
 * game thread deadlocked the map-list loader at the gametype screen). */
static uint32_t g_vb_data; static unsigned g_vb_counter; static unsigned g_vb_kicks;
static int xd3d_lockstep = -1;                 /* XV_LOCKSTEP=1: frame-locked clock + 30 fps cap (recording/replay) */
static volatile unsigned g_vb_demand; static void lockstep_init(void);        /* lockstep: the game is in its vblank wait loop and needs one more */
/* Lockstep: called at every cooperative preempt of a guest thread.  If the thread is spinning in Halo's
 * vblank wait loop (0xBB060: [esp] ebx, [esp+4] edi, [esp+8] esi, 8 bytes of locals, then the return
 * address of a `call 0xBB060`), ask the vblank thread for one more vblank.  The game therefore decides
 * how many vblanks each frame takes - deterministic across runs - and never waits on the host clock. */
#if defined(XV_GAME_DPL)
static void dpl_ds_preempt(xctx *c);           /* xd3d_dpl.inc: stream completions, as DirectSound's DPC would */
#endif
void xd3d_lockstep_preempt(xctx *c)
{
#if defined(XV_GAME_DPL)
    dpl_ds_preempt(c);
#endif
    lockstep_init();
    if (xd3d_lockstep <= 0 || g_vb_demand) return;
    uint32_t ret = X_M32(c->r[4] + 20u);
    if (ret > 0x11000u && ret < 0x3A0000u && X_M8(ret - 5u) == 0xE8u && (uint32_t)(ret + (int32_t)X_M32(ret - 4u)) == 0x000BB060u) g_vb_demand = 1;
}
static void lockstep_init(void) { if (xd3d_lockstep < 0) { const char *e = getenv("XV_LOCKSTEP"); xd3d_lockstep = e ? atoi(e) : 0; } }
static xk_thread *g_vb_thread;                 /* the 60 Hz vblank guest thread (kicked on demand) */
uint64_t xv_t_vbcb_us, xv_t_draw_us; unsigned xv_n_kicks, xv_n_fires;   /* per-frame timing (frame-time log) */
/* r413 (port, region check 11-09; menu D3D DRAW NO CLOCK): 1 = the draw HLEs skip the two clock reads around xd3d_r_draw that
 * feed xv_t_draw_us (read only by the host's frame_handoff_test.c and xv_ui_gxm.c, neither in the Vita build); ~1-1.7 ms a
 * frame of the draw core at 700-770 draws. Exact. R414: 1 is the default (= the menu's; R413 t1 device A/B: region CPU
 * -1.6..-1.9 ms a frame, both directions; 0 brings the reads back). */
int xd3d_draw_noclock = 1;
#define XD3D_DRAW_TIMED(...) do { if (xd3d_draw_noclock) { __VA_ARGS__; } else { uint64_t t0_ = xk_os_monotonic_us(); __VA_ARGS__; xv_t_draw_us += xk_os_monotonic_us() - t0_; } } while (0)
/* R450 N14 (xd3d_dpl.inc): at each draw, before the renderer reads the registers, tagged rows become values while the
 * deferral is off (V_final d1); and a value write through the generic setter drops its rows' tags. Off: one load. */
#if defined(XV_GAME_DPL) && XD3D_N14
static void n14_draw(void);
static void n14_untag(uint32_t slot, uint32_t dwords);
#define XD3D_N14_DRAW() do { if (__builtin_expect(xd3d_state.vsc_ntag != 0, 0)) n14_draw(); } while (0)
#else
#define XD3D_N14_DRAW() do { } while (0)
#endif
extern uint64_t xk_os_monotonic_us(void);
static void vblank_fire(xctx *c)
{
    if (!g_dev.vblank_cb) return;
    if (!g_vb_data) g_vb_data = xk_kalloc(16);
    g_vb_counter++;
    X_W32(g_vb_data) = g_vb_counter; X_W32(g_vb_data + 4) = g_dev.frame; X_W32(g_vb_data + 8) = 0; X_W32(g_vb_data + 12) = 0;
    { uint64_t t0 = xk_os_monotonic_us(); call_guest(c, g_dev.vblank_cb, g_vb_data); xv_t_vbcb_us += xk_os_monotonic_us() - t0; xv_n_fires++; }
}
int xd3d_vblank_kick(xctx *c, uint32_t eip)
{
#if defined(XV_GAME_DPL)
    /* keyed to Halo's vblank wait loop (0xBB060..0xBB100); in DPL those addresses are unrelated code */
    static int on = -1; if (on < 0) { const char *e = getenv("XV_VBLANK_KICK"); on = e ? atoi(e) : 0; }
#else
    static int on = -1; if (on < 0) { const char *e = getenv("XV_VBLANK_KICK"); on = e ? atoi(e) : 1; }
#endif
    if (!on) return 0;
    /* the yield/Sleep(0) comes through an XAPI wrapper: look for the wait loop's return address in the
     * top of the guest stack (eip = the wrapper's return address, then up to 24 words above it) */
    int hit = eip >= 0x000BB060u && eip < 0x000BB100u;
    for (unsigned i = 0; !hit && i < 40; ++i) { uint32_t w = X_M32(c->r[4] + 4u * i); if (w >= 0x000BB060u && w < 0x000BB100u) hit = 1; }
    if (!hit) {
        static unsigned dumped; if (dumped < 3 && eip >= 0x00012E00u && eip < 0x00012F00u) { dumped++; char b[400]; int n = 0;
            for (unsigned i = 0; i < 40 && n < 380; ++i) n += snprintf(b + n, sizeof b - n, " %X", X_M32(c->r[4] + 4u * i));
            D3DLOG("vblank kick miss: eip %08X stack:%s\n", eip, b); }
        return 0;
    }
    if (!g_vb_thread) return 0;
    lockstep_init();
    if (xd3d_lockstep > 0) { if (!g_vb_demand) g_vb_demand = 1; }   /* lockstep: one extra vblank on demand, see vblank_thread */
    xk_thread_kick(g_vb_thread); g_vb_kicks++; xv_n_kicks++;            /* the vblank thread fires the callback on its own thread, next switch */
    { static unsigned n; if (n++ < 5) D3DLOG("vblank kick from %08X (%u so far) -> vblank thread\n", eip, g_vb_kicks); }
    return 1;
}
static void vblank_thread(xctx *c, void *arg)
{
    (void)arg;
    /* The vblank count IS Halo's clock: the callback (3925: 0xBB4E0) adds one per call to a 64-bit counter at
     * 0x1F8C80, the frame-end function (0xBB060) turns "vblanks since the last frame" into the frame's seconds
     * (0x2E3680 = n * 1/60, clamped) and waits until the count reaches the target set at the previous
     * frame end.  So every fire must correspond to one real 1/60 s: firing faster (the old XV_VBLANK_HZ=1000
     * setting) or fabricating a vblank when the game waits (the old kick) makes the game run fast - 2x at
     * 60 fps on the emulator, "20 fps feel" at 10 fps on hardware.  Fire on a real-time schedule and catch up
     * after a stall (a long frame or a load), never ahead of it.  XV_VBLANK_HZ stays as a diagnostic only. */
    unsigned hz = 60; { const char *e = getenv("XV_VBLANK_HZ"); if (e && atoi(e) >= 30 && atoi(e) <= 1000) hz = (unsigned)atoi(e); }
    D3DLOG("vblank thread: %u Hz real-time%s\n", hz, hz != 60 ? " (WARNING: not 60 - game speed scales with it)" : "");
    uint64_t t0 = xk_os_monotonic_us(), fired = 0;
    lockstep_init();
    if (xd3d_lockstep > 0) {
        /* XV_LOCKSTEP=1 (recording/replay mode): exactly two vblanks per Present, so the simulation advances
         * one 30 Hz tick per rendered frame and a frame-indexed pad replay reproduces a run bit for bit;
         * Present caps the frame at 30 fps so the speed stays right.  Real time only takes over when no
         * Present happens for 200 ms (loading) so the game's timers keep moving. */
        D3DLOG("vblank thread: lockstep (2 per Present, 30 fps cap)\n");
        /* Two vblanks per Present, plus one whenever the game sits in its wait loop (0xBB060 yields ->
         * xd3d_vblank_kick sets g_vb_demand): the game decides how many vblanks a frame takes, never the
         * host clock, so the count per frame depends only on game state.  200 ms without a Present (a
         * load) advances real time so timers keep moving. */
        unsigned seen = g_dev.frame; uint64_t t_last = t0, extra = 0;
        for (;;) {
            uint64_t now = xk_os_monotonic_us();
            if (g_vb_demand) { g_vb_demand = 0; extra++; }
            uint64_t due = (uint64_t)g_dev.frame * 2u + 2u + extra;
            if (g_dev.frame != seen) { seen = g_dev.frame; t_last = now; }
            else if (now - t_last > 200000u) { extra++; due++; t_last = now; }
            if (fired >= due) { xk_yield(); continue; }               /* runs again at the game's next preempt */
            while (fired < due) { vblank_fire(c); fired++; }
        }
    }
    for (;;) {
        uint64_t due = (xk_os_monotonic_us() - t0) * hz / 1000000u;
        if (fired >= due) { xk_sleep_us(1000000u / hz); continue; }
        while (fired < due) { vblank_fire(c); fired++; }
    }
}
void xv_hle_D3DDevice_SetVerticalBlankCallback(xctx *c)
{ XD3D_COUNT("D3DDevice_SetVerticalBlankCallback");
    static int started;
    g_dev.vblank_cb = X_ARG(0);
    if (!started && g_dev.vblank_cb) { started = 1; g_vb_thread = xk_thread_create_host(vblank_thread, 0); D3DLOG("vblank thread started (cb %08X)\n", g_dev.vblank_cb); }
    X_RET(1);
}
void xv_hle_D3DDevice_PersistDisplay(xctx *c) { XD3D_COUNT("D3DDevice_PersistDisplay"); c->r[0] = 0; X_RET(0); }
void xv_hle_D3DDevice_SetFlickerFilter(xctx *c) { XD3D_COUNT("D3DDevice_SetFlickerFilter"); X_RET(1); }
void xv_hle_D3DDevice_SetSoftDisplayFilter(xctx *c) { XD3D_COUNT("D3DDevice_SetSoftDisplayFilter"); X_RET(1); }
void xv_hle_D3DDevice_SetShaderConstantMode(xctx *c) { XD3D_COUNT("D3DDevice_SetShaderConstantMode"); D3DLOG("SetShaderConstantMode(%08X)\n", X_ARG(0)); xd3d_state.const_mode = X_ARG(0); X_RET(1); }
void xv_hle_D3DDevice_GetBackBuffer(xctx *c) { XD3D_COUNT("D3DDevice_GetBackBuffer"); res_ref(g_dev.backbuffer); X_W32(X_ARG(2)) = g_dev.backbuffer; c->r[0] = 0; X_RET(3); }
void xv_hle_D3DDevice_GetDepthStencilSurface(xctx *c) { XD3D_COUNT("D3DDevice_GetDepthStencilSurface"); res_ref(g_dev.depth); X_W32(X_ARG(0)) = g_dev.depth; c->r[0] = 0; X_RET(1); }
/* NULL retains the current color target. XV_DROP_RT=1 restores the diagnostic drop path. */
int xd3d_offscreen_rt = 0;
static int xd3d_drop_rt(void)
{
    static int drop = -1;
    if (drop < 0) { const char *e = getenv("XV_DROP_RT"); drop = e && atoi(e) == 1; }
    return xd3d_offscreen_rt && drop;
}
/* H6 VIEWPORT RESET ON TARGET SWITCH (GPU backend 2026-11-25, research/gpu_h6_1125). The XDK's SetRenderTarget ends by
 * setting the viewport to the whole bound colour target, on EVERY call (disassembled from the XBE's own D3D):
 * (the game's instructions are left out here)
 *     / 0x29A478 `call 0x295110` = SetViewport, with 0x2A1450 = { X 0, Y 0, W 7FFFFFFFh, H 7FFFFFFFh, MinZ 0.0, MaxZ 1.0 };
 *   0x295110 SetViewport clamps X + W / Y + H to the bound target's size: header +10h nonzero, (size & FFFh) + 1 /
 *     ((size >> 12) & FFFh) + 1; else 1 << format bits 20..23 / 24..27.
 * So a new target, the same one again, a NULL colour (the current target kept) and a depth-only change all leave the
 * viewport { 0, 0, W, H, 0, 1 }, in the target's own pixels (the back buffer's AA scale, 1.0 x 1.4 on the original, is
 * the device's business). The HLE never did. DPL's glow / speed-blur chain (the packet executor 0x258EA1: SetViewport
 * only when the packet's [esi+34h] is set) relies on it, and its 128x128 targets drew through the frame's old 640x480 /
 * band viewport (census: research/gpu_h6_1125/census). Only the switch to a target or the back buffer changes; the game
 * sets its own viewport after every back-buffer switch in the census (400 switches, 6 fixtures).
 * xd3d_vp_reset_rt: the menu row VIEWPORT RESET ON TARGET SWITCH, initializer = its default 1; 0 = the old HLE. */
int xd3d_vp_reset_rt = 1;
static uint32_t g_xd3d_cur_rt;               /* H6: the colour target bound (0 = none yet: the back buffer) */
static void vp_reset_rt(uint32_t rt);
void xv_hle_D3DDevice_SetRenderTarget(xctx *c)
{
    XD3D_COUNT("D3DDevice_SetRenderTarget");
    if (X_ARG(0)) xd3d_offscreen_rt = X_ARG(0) != g_dev.backbuffer;
    if (X_ARG(0)) g_xd3d_cur_rt = X_ARG(0);   /* (NULL: the current target kept, as the XDK) */
    xd3d_r_state("SetRenderTarget", X_ARG(0), X_ARG(1), g_dev.backbuffer);
    if (xd3d_vp_reset_rt) vp_reset_rt(g_xd3d_cur_rt ? g_xd3d_cur_rt : g_dev.backbuffer);   /* H6: 0x29A478 */
    c->r[0] = 0; X_RET(2);
}
/* D3DVIEWPORT8 { X, Y, Width, Height, MinZ, MaxZ } */
#if defined(XD3D_S)   /* B3: the Vita's SetViewport (the host's below, unchanged) */
static void vp_apply(const uint32_t w[6])     /* (B3: also the replay's) */
{
    xd3d_state.vp_x = w[0]; xd3d_state.vp_y = w[1]; xd3d_state.vp_w = w[2]; xd3d_state.vp_h = w[3];
    memcpy(&xd3d_state.vp_minz, &w[4], 4); memcpy(&xd3d_state.vp_maxz, &w[5], 4);
    if (xd3d_hist_active()) D3DLOG("[hist] viewport XY %u %u WH %u %u depth %.6f %.6f\n",
        xd3d_state.vp_x,xd3d_state.vp_y,xd3d_state.vp_w,xd3d_state.vp_h,xd3d_state.vp_minz,xd3d_state.vp_maxz);
}
static int xs_defer(uint32_t kind, const uint32_t *w, unsigned n, const char *name)   /* B3: 1 queued, 0 run it now */
{
    (void)name;
    if (g_xs_n == 8u) {                          /* full: close the window, then this call runs (v2, XD3D-2: named, counted) */
        xd3d_s_qfull++;
        xs_other(kind == 1u ? "D3DDevice_SetViewport (the deferral queue full)" : "D3DDevice_Clear (the deferral queue full)");
        return 0;
    }
    g_xs[g_xs_n].kind = kind;
    for (unsigned i = 0; i < n; ++i) g_xs[g_xs_n].w[i] = w[i];
    g_xs_n++;
    xd3d_s_deferred[kind - 1u]++;
    return 1;
}
void xv_hle_D3DDevice_SetViewport(xctx *c)
{ XD3D_S_COUNT("D3DDevice_SetViewport", 2);
    uint32_t v = X_ARG(0), w[6];                  /* the D3DVIEWPORT8 copied now (it lives in the frame, +0x400E0) */
    for (unsigned i = 0; i < 6u; ++i) w[i] = X_M32(v + 4u * i);
    if (xs_mine() && xs_defer(1u, w, 6u, "D3DDevice_SetViewport")) X_RET(1);
    vp_apply(w);
    X_RET(1);
}
#else
void xv_hle_D3DDevice_SetViewport(xctx *c)
{ XD3D_COUNT("D3DDevice_SetViewport");
    uint32_t v = X_ARG(0);
    xd3d_state.vp_x = X_M32(v); xd3d_state.vp_y = X_M32(v + 4); xd3d_state.vp_w = X_M32(v + 8); xd3d_state.vp_h = X_M32(v + 12);
    memcpy(&xd3d_state.vp_minz, X_G(v + 16), 4); memcpy(&xd3d_state.vp_maxz, X_G(v + 20), 4);
    if (xd3d_hist_active()) D3DLOG("[hist] viewport XY %u %u WH %u %u depth %.6f %.6f\n",
        xd3d_state.vp_x,xd3d_state.vp_y,xd3d_state.vp_w,xd3d_state.vp_h,xd3d_state.vp_minz,xd3d_state.vp_maxz);
    X_RET(1);
}
#endif
/* H6: SetViewport({ 0, 0, 7FFFFFFFh, 7FFFFFFFh, 0, 1 }) as 0x295110 clamps it to the bound target (above) */
static void vp_reset_rt(uint32_t rt)
{
    if (!rt) return;
    const uint32_t sz = PC_SIZE(rt), fm = PC_FORMAT(rt);
    const uint32_t w = sz ? (sz & 0xFFFu) + 1u : 1u << ((fm >> 20) & 0xFu);
    const uint32_t h = sz ? ((sz >> 12) & 0xFFFu) + 1u : 1u << ((fm >> 24) & 0xFu);
    const float z0 = 0.0f, z1 = 1.0f;
    uint32_t v[6] = { 0u, 0u, w, h, 0u, 0u };
    memcpy(&v[4], &z0, 4); memcpy(&v[5], &z1, 4);
#if defined(XD3D_S)
    vp_apply(v);                                 /* (the Vita's SetViewport body; the S window is closed by now) */
#else
    xd3d_state.vp_x = v[0]; xd3d_state.vp_y = v[1]; xd3d_state.vp_w = v[2]; xd3d_state.vp_h = v[3];
    memcpy(&xd3d_state.vp_minz, &v[4], 4); memcpy(&xd3d_state.vp_maxz, &v[5], 4);
    if (xd3d_hist_active()) D3DLOG("[hist] viewport XY %u %u WH %u %u depth %.6f %.6f\n",
        xd3d_state.vp_x,xd3d_state.vp_y,xd3d_state.vp_w,xd3d_state.vp_h,xd3d_state.vp_minz,xd3d_state.vp_maxz);
#endif
}
void xv_hle_D3DDevice_SetTransform(xctx *c) { XD3D_COUNT("D3DDevice_SetTransform"); X_RET(2); }
void xv_hle_D3DDevice_GetTransform(xctx *c) { XD3D_COUNT("D3DDevice_GetTransform"); memset(X_GWN(X_ARG(1), 64), 0, 64); X_WF32(X_ARG(1)) = X_WF32(X_ARG(1) + 20) = X_WF32(X_ARG(1) + 40) = X_WF32(X_ARG(1) + 60) = 1.0f; X_RET(2); }

#ifdef XV_EXPERIMENTAL_OBJECT_JOBS
/* Called only by the guest owner, before any object jobs are submitted.
 * Each new map and scripted-camera transition must re-establish gameplay. */
int xd3d_object_jobs_ready(void)
{
    static unsigned last_frame, stable_frames;
    uint32_t gg=X_M32(0x2F8CA0u),mode=X_M32(0x271100u);
    if(xk_file_in_ui_map||!gg||!X_M8(gg)||!X_M8(gg+1)||X_M8(gg+2)||
       X_M32(0x2E4000u)||(mode!=0x11E750u&&mode!=0x11DF50u)||
       g_vp_frame!=g_dev.frame-1u) { stable_frames=0;last_frame=g_dev.frame;return 0; }
    if(last_frame!=g_dev.frame) {last_frame=g_dev.frame;if(stable_frames<3)stable_frames++;}
    return stable_frames>=3;
}
#endif

/* Read-only camera signature for the resolution comparison. */
int xd3d_benchmark_view(float view[6])
{
    uint32_t gg=X_M32(0x2F8CA0u);
    if(xk_file_in_ui_map||!gg||!X_M8(gg)||!X_M8(gg+1)||X_M8(gg+2)||
       X_M32(0x2E4000u)||X_M32(0x271100u)!=0x11E750u||g_vp_frame!=g_dev.frame-1u)return 0;
    const float (*m)[4]=g_vp_rows;
    for(unsigned i=0;i<3;i++) {
        view[i]=0;view[i+3]=m[2][i];
        for(unsigned row=0;row<3;row++) {
            float norm=m[row][0]*m[row][0]+m[row][1]*m[row][1]+m[row][2]*m[row][2];
            view[i]-=m[row][i]*m[row][3]/(norm+1e-9f);
        }
        if(!isfinite(view[i])||!isfinite(view[i+3]))return 0;
    }
    return 1;
}

/* Present / Swap: fire callbacks, count the frame */
void xv_hle_D3DDevice_Present(xctx *c)
{ XD3D_COUNT("D3DDevice_Present");
    if (xv_flare_barrier) xv_flare_barrier(XV_FLARE_PRESENT);
    lockstep_init();
    if (xd3d_lockstep > 0) {                /* 30 fps cap: one simulation tick per frame at the right speed */
        static uint64_t next; uint64_t now = xk_os_monotonic_us();
        if (next && now < next) { while ((now = xk_os_monotonic_us()) < next) xk_yield(); }   /* yield, not sleep: sleeps are coarse on the emulator */
        next = (next && now < next + 100000u) ? next + 33333u : now + 33333u;
    }
    g_dev.frame++;
#ifdef XV_OWNER_PHASE
    xv_owner_phase_present(c);
#endif
    { extern void xv_phase_frame(unsigned) __attribute__((weak)); if (xv_phase_frame) xv_phase_frame(g_dev.frame); }
    hist_level_track();
    XV_CLIP_TRIAL_PRESENT(c);
    XV_POLYGON_EDGE_TRIAL_PRESENT(c);
    { XV_LIGHT_CENSUS_PRESENT_SCOPE(c); xd3d_r_present(g_dev.frame, g_dev.draws); }
    if (g_dev.frame % 60 == 0) {
        extern int xv_log_report_begin_async_frame(unsigned) __attribute__((weak));
        extern void xv_log_report_end(void) __attribute__((weak));
        int grouped=xv_log_report_begin_async_frame && xv_log_report_end && xv_log_report_begin_async_frame(g_dev.frame);
        if (xv_flare_report) xv_flare_report(60); uint32_t gg = X_M32(0x2F8CA0); float pct = 0; float campos[3] = { 0, 0, 0 }, camfwd[3] = { 0, 0, 0 };
        {   /* camera from the view-projection rows c[-96..-93] of the frame's first depth-tested world draw */
            const float (*m)[4] = g_vp_rows;
            for (int i = 0; i < 3; ++i) { camfwd[i] = m[2][i];
                campos[i] = -(m[0][i] * m[0][3] / (m[0][0]*m[0][0]+m[0][1]*m[0][1]+m[0][2]*m[0][2] + 1e-9f)
                            + m[1][i] * m[1][3] / (m[1][0]*m[1][0]+m[1][1]*m[1][1]+m[1][2]*m[1][2] + 1e-9f)
                            + m[2][i] * m[2][3] / (m[2][0]*m[2][0]+m[2][1]*m[2][1]+m[2][2]*m[2][2] + 1e-9f)); } } if (gg) { uint32_t pv = X_M32(gg + 4); memcpy(&pct, &pv, 4); }
        float cx, cy, cz; uint32_t v; v = X_M32(0x2331E4); memcpy(&cx, &v, 4); v = X_M32(0x2331E8); memcpy(&cy, &v, 4); v = X_M32(0x2331EC); memcpy(&cz, &v, 4);
        D3DLOG("  frame stats: %u Begin/End, %u SetVertexData | game_globals %08X: loaded %u active %u b2 %u b3 %u pct %.2f | director on %u cam %.2f %.2f %.2f | gg+C %08X +10 %08X +14 %08X | cam %.2f %.2f %.2f fwd %.2f %.2f %.2f | act %08X\n", g_im.begins_in_frame, g_im.setdata_in_frame,
               gg, gg ? X_M8(gg) : 0, gg ? X_M8(gg + 1) : 0, gg ? X_M8(gg + 2) : 0, gg ? X_M8(gg + 3) : 0, pct, X_M8(0x2331D9), cx, cy, cz, gg ? X_M32(gg + 0xC) : 0, gg ? X_M32(gg + 0x10) : 0, gg ? X_M32(gg + 0x14) : 0, campos[0], campos[1], campos[2], camfwd[0], camfwd[1], camfwd[2], X_M32(0x276794) ? X_M32(X_M32(0x276794)) : 0);
        {   /* director @0x271100: mode vtable (120A90 scripted / 11E750 first person / 11DF50 seat), camera_control flag, player 0 unit + its position */
            uint32_t ccp = X_M32(0x2FA31C), pl = X_M32(0x276794), unit = pl ? X_M32(pl + 0x10) : 0xFFFFFFFFu, oh = X_M32(0x2FC6AC), obj = 0; float up[3] = { 0, 0, 0 };
            if (unit != 0xFFFFFFFFu && oh) { uint32_t ent = X_M32(oh + 0x34); obj = X_M32(ent + (unit & 0xFFFF) * 12 + 8); if (obj) for (int i = 0; i < 3; ++i) { uint32_t w = X_M32(obj + 0x5C + 4 * i); memcpy(&up[i], &w, 4); } }
            D3DLOG("  director: vt %08X w104 %08X mode16 %04X ctl %u | player0 unit %08X obj %08X pos %.2f %.2f %.2f | dir+B2 %02X +B6 %08X\n", X_M32(0x271100), X_M32(0x271104), X_M16(0x27114C),
                   ccp ? X_M8(ccp) : 255, unit, obj, up[0], up[1], up[2], X_M8(0x2711B8), X_M32(0x2711BC));
            if (obj) { float fw[3]; for (int i = 0; i < 3; ++i) { uint32_t w = X_M32(obj + 0x74 + 4 * i); memcpy(&fw[i], &w, 4); }
                D3DLOG("  unit: tag %08X flags %08X parent %08X fwd %.2f %.2f %.2f seat %04X anim253 %02X +254 %02X +0B0 %08X +0B4 %08X\n", X_M32(obj), X_M32(obj + 0x10), X_M32(obj + 0xCC),
                       fw[0], fw[1], fw[2], X_M16(obj + 0x2A0), X_M8(obj + 0x253), X_M8(obj + 0x254), X_M32(obj + 0xB0), X_M32(obj + 0xB4)); }
            /* director_update (0x120160): dt @0x2710F0, transition time dir+4 @0x2710FC, observer command @0x271150 (flags, pos, +60 transition, +64 mode),
             * observer state @0x2714DC (+4 cmd ptr, +54.. current camera, +70/+71 flags) */
            float f[12]; for (int i = 0; i < 12; ++i) { uint32_t w = 0; switch (i) { case 0: w = X_M32(0x2710F0); break; case 1: w = X_M32(0x2710FC); break;
                case 2: case 3: case 4: w = X_M32(0x271154 + 4 * (i - 2)); break; case 5: w = X_M32(0x271150 + 0x60); break;
                case 6: case 7: case 8: w = X_M32(0x2714DC + 0x54 + 4 * (i - 6)); break; case 9: case 10: case 11: w = X_M32(0x2714DC + 0x60 + 4 * (i - 9)); break; } memcpy(&f[i], &w, 4); }
            D3DLOG("  director2: dt %.4f trans %.3f | cmd flags %08X pos %.2f %.2f %.2f +60 %.3f +64 %08X | obs cmdp %08X +54 %.2f %.2f %.2f +60 %.2f %.2f %.2f +70 %02X %02X\n",
                   f[0], f[1], X_M32(0x271150), f[2], f[3], f[4], f[5], X_M32(0x271150 + 0x64), X_M32(0x2714DC + 4), f[6], f[7], f[8], f[9], f[10], f[11], X_M8(0x2714DC + 0x70), X_M8(0x2714DC + 0x71)); }
        if(grouped) xv_log_report_end();
    }
    {   /* --trace-funcs: count only during the requested frame, dump at its Present */
        extern int xv_trace_funcs; extern int xv_trace_func_frame(void); extern void xv_trace_func_reset(void); extern void xv_trace_func_dump(const char *);
        int ff = xv_trace_func_frame();
        if (ff >= 0) {
            if (xv_trace_funcs) { xv_trace_func_dump("[fn]"); xv_trace_funcs = 0; }
            if ((int)g_dev.frame + 1 == ff) { xv_trace_func_reset(); xv_trace_funcs = 1; }
        }
    }
    if (g_hist_frame >= 0 && (int)g_dev.frame == g_hist_frame) { xd3d_hist_dump("[hist]");
        for (unsigned i = 0; i < g_nhm; ++i) D3DLOG("[hist] rs method %04X x%u (last %08X)\n", g_hm[i].m, g_hm[i].n, g_hm[i].last); }
    { static int fa = -2; if (fa == -2) { const char *e = getenv("XV_FORCE_ACTIVE"); fa = e ? atoi(e) : -1; }
      if (fa >= 0 && (int)g_dev.frame == fa) { uint32_t gg = X_M32(0x2F8CA0); if (gg) { X_W8(gg + 1) = 1; D3DLOG("forced game_globals.active = 1\n"); } } }
    xd3d_hist_reset();
    g_im.begins_in_frame = 0; g_im.setdata_in_frame = 0;
    g_dev.draws = 0; g_dev.clears = 0;
    uint32_t swap_cb = g_xd3d_device ? X_M32(g_xd3d_device + DEVICE_SWAPCALLBACK_OFFSET) : 0;
    if (swap_cb) { uint32_t d = xk_kalloc(16); X_W32(d) = g_dev.frame; X_W32(d + 4) = 0; X_W32(d + 8) = 0; X_W32(d + 12) = 1; call_guest(c, swap_cb, d); }
    xk_yield();
    c->r[0] = 0; X_RET(4);
}
void xv_hle_D3DDevice_Swap(xctx *c) { XD3D_COUNT("D3DDevice_Swap"); if (xv_flare_barrier) xv_flare_barrier(XV_FLARE_PRESENT); g_dev.frame++;
    hist_remote_track();
#ifdef XV_OWNER_PHASE
    xv_owner_phase_present(c);
#endif
    { extern void xv_phase_frame(unsigned) __attribute__((weak)); if (xv_phase_frame) xv_phase_frame(g_dev.frame); }
    XV_CLIP_TRIAL_PRESENT(c);
    XV_POLYGON_EDGE_TRIAL_PRESENT(c);
    { XV_LIGHT_CENSUS_PRESENT_SCOPE(c); xd3d_r_present(g_dev.frame, g_dev.draws); } g_dev.draws = 0; g_dev.clears = 0; xk_yield(); c->r[0] = 0; X_RET(1); }
void xd3d_r_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil) __attribute__((weak));
void xd3d_r_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil) { (void)flags; (void)color; (void)z; (void)stencil; }
/* D3DDevice_Clear(Count, pRects, Flags, Color, Z, Stencil) */
#if defined(XD3D_S)   /* B3: the Vita's Clear (the host's below, unchanged) */
static void clear_apply(uint32_t flags, uint32_t color, uint32_t zi, uint32_t stencil)   /* (B3: also the replay's) */
{ g_dev.clears++; float z; memcpy(&z, &zi, 4); if (!xd3d_drop_rt()) xd3d_r_clear(flags, color, z, stencil); }
void xv_hle_D3DDevice_Clear(xctx *c)
{ XD3D_S_COUNT("D3DDevice_Clear", 2);
    const uint32_t w[4] = { X_ARG(2), X_ARG(3), X_M32(c->r[4] + 4 + 16), X_ARG(5) };   /* (Count / pRects: unused, as before) */
    if (xs_mine() && xs_defer(2u, w, 4u, "D3DDevice_Clear")) { c->r[0] = 0; X_RET(6); }
    clear_apply(w[0], w[1], w[2], w[3]); c->r[0] = 0; X_RET(6);
}
void xd3d_s_replay(void)                         /* B3 (dpl_offload.c, after the join): the deferred calls, in order */
{
    const unsigned n = g_xs_n;
    g_xs_n = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (g_xs[i].kind == 1u) vp_apply(g_xs[i].w);
        else clear_apply(g_xs[i].w[0], g_xs[i].w[1], g_xs[i].w[2], g_xs[i].w[3]);
    }
}
#else
void xv_hle_D3DDevice_Clear(xctx *c) { XD3D_COUNT("D3DDevice_Clear"); g_dev.clears++; float z; uint32_t zi = X_M32(c->r[4] + 4 + 16); memcpy(&z, &zi, 4); if (!xd3d_drop_rt()) xd3d_r_clear(X_ARG(2), X_ARG(3), z, X_ARG(5)); c->r[0] = 0; X_RET(6); }
#endif
#if defined(XV_GAME_DPL)
/* gxm78 FLARE TEST (GPU-26, ADD95 AZ15): the renderer's gxm/flare.inc defines these three, the only definitions (no weak stub here,
 * no weak / strong pair). The game (0x265160) keeps its last count while a test is not ready, so Get returns D3DERR_TESTINCOMPLETE
 * at once: no wait, no sleep, no yield on core 0 (Halo's polling below is for Halo, which loops on the call). OFF (dpl_flare_test 0)
 * answers as the old stubs did: done, 0 pixels, the time stamp 0. */
void xd3d_r_visibility_begin(uint32_t w, uint32_t h);
uint32_t xd3d_r_visibility_end(uint32_t id);
uint32_t xd3d_r_visibility_result(uint32_t id, uint32_t *pixels);
void xv_hle_D3DDevice_BeginVisibilityTest(xctx *c)
{ XD3D_COUNT("D3DDevice_BeginVisibilityTest"); xd3d_r_visibility_begin(xd3d_state.vp_w,xd3d_state.vp_h); c->r[0]=0; X_RET(0); }
void xv_hle_D3DDevice_EndVisibilityTest(xctx *c)
{ XD3D_COUNT("D3DDevice_EndVisibilityTest"); c->r[0]=xd3d_r_visibility_end(X_ARG(0)); X_RET(1); }
void xv_hle_D3DDevice_GetVisibilityTestResult(xctx *c)
{
    XD3D_COUNT("D3DDevice_GetVisibilityTestResult");
    uint32_t pixels=0;
    const uint32_t result=xd3d_r_visibility_result(X_ARG(0),&pixels);
    if (!result) {
        if (X_ARG(1)) x_guest_write(X_ARG(1),&pixels,sizeof pixels);
        uint64_t stamp=0;
        if (X_ARG(2)) x_guest_write(X_ARG(2),&stamp,sizeof stamp);
    }
    c->r[0]=result; X_RET(3);
}
#else
void xd3d_r_visibility_begin(uint32_t w, uint32_t h) __attribute__((weak));
uint32_t xd3d_r_visibility_end(uint32_t id) __attribute__((weak));
uint32_t xd3d_r_visibility_result(uint32_t id, uint32_t *pixels) __attribute__((weak));
uint32_t xd3d_r_visibility_result_stale(uint32_t id, uint32_t *pixels, uint32_t *behind) __attribute__((weak));
uint32_t xd3d_r_visibility_result_stale(uint32_t id, uint32_t *pixels, uint32_t *behind) { (void)id; (void)pixels; (void)behind; return XV_VISIBILITY_INCOMPLETE; }
void xd3d_r_visibility_begin(uint32_t w, uint32_t h) { (void)w; (void)h; }
uint32_t xd3d_r_visibility_end(uint32_t id) { (void)id; return 0; }
uint32_t xd3d_r_visibility_result(uint32_t id, uint32_t *pixels)
{ (void)id; *pixels=0; return 0; }
int xd3d_r_visibility_wait(uint32_t id,uint32_t timeout_us,uint32_t *age,uint32_t *render_us) __attribute__((weak));
int xd3d_r_visibility_wait(uint32_t id,uint32_t timeout_us,uint32_t *age,uint32_t *render_us)
{ (void)id;(void)timeout_us;(void)age;(void)render_us;return 0; }
static unsigned visibility_retry_id, visibility_retry_frame, visibility_retries;
static xk_thread *visibility_retry_thread;
static int visibility_retry_valid;
void xv_hle_D3DDevice_BeginVisibilityTest(xctx *c)
{ XD3D_COUNT("D3DDevice_BeginVisibilityTest"); if (xv_flare_barrier) xv_flare_barrier(XV_FLARE_QUERY); xd3d_r_visibility_begin(xd3d_state.vp_w,xd3d_state.vp_h); c->r[0]=0; X_RET(0); }
void xv_hle_D3DDevice_EndVisibilityTest(xctx *c)
{ XD3D_COUNT("D3DDevice_EndVisibilityTest"); if (xv_flare_barrier) xv_flare_barrier(XV_FLARE_QUERY); visibility_retry_valid=0; c->r[0]=xd3d_r_visibility_end(X_ARG(0)); X_RET(1); }
void xv_hle_D3DDevice_GetVisibilityTestResult(xctx *c)
{
    XD3D_COUNT("D3DDevice_GetVisibilityTestResult");
    static unsigned reads, pending, delayed, ready_after_wait, last_report;
    static uint64_t requested_wait_us;
    static unsigned event_waits, timed_ready, max_resume_us;
    static uint64_t event_elapsed_us, resume_us, render_elapsed_us;
    reads++;
    uint32_t id=X_ARG(0), pixels=0, result=xd3d_r_visibility_result(id,&pixels);
    static unsigned stale_served; static uint32_t stale_max_behind;
    if (result == XV_VISIBILITY_INCOMPLETE) {
        /* Opt-in approximation under investigation. Query IDs are list indices;
         * reuse does not prove the previous count belongs to the same flare.
         * Keep exact completion until identity and result age are validated. */
        static int stale=-1; if (stale<0) { const char *e=getenv("XV_VIS_STALE"); stale=e?atoi(e):0; }
        uint32_t behind=0;
        if (stale && xd3d_r_visibility_result_stale(id,&pixels,&behind)==0) { result=0; stale_served++; if (behind>stale_max_behind) stale_max_behind=behind; }
    }
    if (result == XV_VISIBILITY_INCOMPLETE) {
        pending++;
        /* Park only this guest fiber while the pump owns the result. Other
         * guest fibers remain runnable, and the scheduler can sleep if idle.
         * Never fabricate a completed count or consume an older generation. */
        static int poll_us = -1, backoff, events;
        if (poll_us < 0) {
            const char *e = getenv("XV_VISIBILITY_POLL_US");
            poll_us = e ? atoi(e) : 100;
            if (poll_us < 0) poll_us = 0;
            if (poll_us > 1000) poll_us = 1000;
            e=getenv("XV_VISIBILITY_BACKOFF"); backoff=!e || atoi(e)!=0;
            e=getenv("XV_VISIBILITY_EVENTS"); events=!e || atoi(e)!=0;
            D3DLOG("visibility polling: cooperative delay %d us, bounded backoff %s\n", poll_us,backoff?"on":"off");
            D3DLOG("visibility completion waits: %s (100 ms bounded wait for submitted queries)\n",events?"on":"off");
        }
        uint32_t age=UINT32_MAX, render_us=0;
        uint64_t started=xk_os_monotonic_us();
        if (events && xd3d_r_visibility_wait(id,100000,&age,&render_us)) {
            event_waits++;event_elapsed_us+=xk_os_monotonic_us()-started;
            if (age!=UINT32_MAX) {
                timed_ready++;resume_us+=age;render_elapsed_us+=render_us;
                if(age>max_resume_us)max_resume_us=age;
            }
        } else {
        if (!visibility_retry_valid || visibility_retry_id!=id || visibility_retry_frame!=g_dev.frame || visibility_retry_thread!=xk_cur)
            visibility_retries=0;
        visibility_retry_valid=1; visibility_retry_id=id; visibility_retry_frame=g_dev.frame; visibility_retry_thread=xk_cur;
        unsigned delay=(unsigned)poll_us;
        if (backoff) {
            delay <<= visibility_retries;
            if (delay>1000) delay=1000;
            if (visibility_retries<4) visibility_retries++;
        }
        if (delay) { delayed++; requested_wait_us+=delay; xk_sleep_us(delay); }
        else xk_yield();
        }
        /* The GPU may have completed during the cooperative wait. Re-read the
         * current generation instead of making Halo loop through another call. */
        result=xd3d_r_visibility_result(id,&pixels);
        if (!result) ready_after_wait++;
    }
    if (result!=XV_VISIBILITY_INCOMPLETE) visibility_retry_valid=0;
    if (!result) {
        if (X_ARG(1)) x_guest_write(X_ARG(1),&pixels,sizeof pixels);
        uint64_t stamp=0;
        if (X_ARG(2)) x_guest_write(X_ARG(2),&stamp,sizeof stamp);
    }
    if ((uint32_t)(g_dev.frame - last_report) >= 60) {
        D3DLOG("[visibility-poll] frames %u..%u reads %u pending %u delayed %u ready-after-wait %u requested-us %llu\n",
            last_report, g_dev.frame, reads, pending, delayed,ready_after_wait,(unsigned long long)requested_wait_us);
        D3DLOG("[visibility-wait] frames %u..%u waits %u ready %u elapsed-us %llu resume-us %llu max-resume-us %u render-us %llu\n",
            last_report,g_dev.frame,event_waits,timed_ready,(unsigned long long)event_elapsed_us,
            (unsigned long long)resume_us,max_resume_us,(unsigned long long)render_elapsed_us);
        D3DLOG("[visibility-stale] frames %u..%u served %u max-behind %u generations\n", last_report, g_dev.frame, stale_served, stale_max_behind);
        stale_served=0; stale_max_behind=0;
        event_waits=timed_ready=max_resume_us=0;event_elapsed_us=resume_us=render_elapsed_us=0;
        reads = pending = delayed = ready_after_wait = 0; requested_wait_us=0; last_report = g_dev.frame;
    }
    c->r[0]=result; X_RET(3);
}
#endif   /* XV_GAME_DPL (gxm78) */

/* ---- draws & state ---------------------------------------------------------------------------- */
void xv_hle_D3DDevice_DrawVertices(xctx *c) { XD3D_COUNT("D3DDevice_DrawVertices"); g_dev.draws++; g_dev.draws_total++; XD3D_N14_DRAW(); XD3D_DRAW_TIMED(if (!xd3d_drop_rt()) xd3d_r_draw(c, 0, X_ARG(0), X_ARG(2), X_ARG(1))); c->r[0] = 0; X_RET(3); }
char xd3d_last_stack[400];
void xv_hle_D3DDevice_DrawIndexedVertices(xctx *c) { XD3D_COUNT("D3DDevice_DrawIndexedVertices");
    if (g_vp_frame != g_dev.frame && xd3d_state.z_enable) { g_vp_frame = g_dev.frame; memcpy(g_vp_rows, xd3d_state.vsc, sizeof g_vp_rows); }
    if (xd3d_hist_active()) {                                         /* caller chain of every draw in the traced frame */
        char sb[400]; int k = 0; uint32_t esp = c->r[4];
        for (unsigned j = 0; j < 96 && k < 380; ++j) { uint32_t w = X_M32(esp + 4 * j); if (w >= 0x11000 && w < 0x3A0000) k += snprintf(sb + k, sizeof sb - k, " %X", w); }
        D3DLOG("[hist] drawcall prim %u n %u vs %08X program %08X stack:%s\n", X_ARG(0), X_ARG(1), xd3d_state.vs_handle, xd3d_state.vs_program, sb);
        strncpy(xd3d_last_stack, sb, sizeof xd3d_last_stack - 1);
    }
    g_dev.draws++; g_dev.draws_total++; XD3D_N14_DRAW(); XD3D_DRAW_TIMED(if (!xd3d_drop_rt()) xd3d_r_draw(c, 1, X_ARG(0), X_ARG(1), X_ARG(2))); c->r[0] = 0; X_RET(3); }
void xv_hle_D3DDevice_Begin(xctx *c)
{ XD3D_COUNT("D3DDevice_Begin");
    { static int done; if (!done && xd3d_frame() > 1 && X_ARG(0) == 7 && getenv("XV_STACKDUMP")) {
        done = 1; uint32_t sp = c->r[4];
        for (unsigned i = 0; i < 100; ++i) {
            uint32_t v = X_M32(sp + i * 4);
            if ((v >= 0x11000 && v < 0x180E40) || i < 4) xk_os_log("[stk] +%03X: %08X%s\n", i * 4, v, v >= 0x11000 && v < 0x180E40 ? "  <- code" : "");
        }
    } }
    g_im.prim = X_ARG(0); g_im.verts = 0; g_im_passthrough = 0; g_im.begins_in_frame++; c->r[0] = 0; X_RET(1);
}
void xv_hle_D3DDevice_End(xctx *c)
{ XD3D_COUNT("D3DDevice_End");
    g_dev.draws++; g_dev.draws_total++;
    if (g_dev.draws_total < 20)
        D3DLOG("End: prim %u verts %u vs %08X tex %08X ps %08X\n", g_im.prim, g_im.verts, xd3d_state.vs_handle, xd3d_state.texture[0], xd3d_state.ps_def);
    xd3d_r_im_end(g_im.prim, g_im_v, g_im.verts);
    g_im.verts = 0;
    c->r[0] = 0; X_RET(0);
}
void *xv_dbg_watch_host;                 /* host address of the guest vertex array (for gdb watchpoints) */
uint32_t xv_dbg_watch_guest;
void xv_dbg_break(void) { }              /* gdb: break here after the address is known */
void xv_hle_D3DDevice_SetVertexData2f(xctx *c)
{ XD3D_COUNT("D3DDevice_SetVertexData2f");
    { static unsigned n; if (n < 12 && xd3d_frame() > 0) { n++; xk_os_log("[2f] ret %08X reg %u = %.2f %.2f (esi %08X)\n", X_M32(c->r[4]), X_ARG(0), f32arg(c, 1), f32arg(c, 2), c->r[6]); } }
    { static int armed; if (!armed && xd3d_frame() > 1 && X_ARG(0) == 0 && getenv("XV_WATCH")) {
        armed = 1; xv_dbg_watch_guest = c->r[6];                     /* esi = current vertex */
        xv_dbg_watch_host = X_G(c->r[6] + 4);                        /* watch the y of this vertex */
        xk_os_log("[dbg] watching guest %08X (host %p)\n", c->r[6] + 4, xv_dbg_watch_host);
        xv_dbg_break();
    } }
    im_set2("2f", X_ARG(0), f32arg(c, 1), f32arg(c, 2), 0.0f, 1.0f); c->r[0] = 0; X_RET(3);
}
void xv_hle_D3DDevice_SetVertexData2s(xctx *c) { XD3D_COUNT("D3DDevice_SetVertexData2s"); im_set2("2s", X_ARG(0), (float)(int16_t)(X_ARG(1) & 0xFFFF), (float)(int16_t)(X_ARG(2) & 0xFFFF), 0.0f, 1.0f); c->r[0] = 0; X_RET(3); }
void xv_hle_D3DDevice_SetVertexData4f(xctx *c) { XD3D_COUNT("D3DDevice_SetVertexData4f"); im_set2("4f", X_ARG(0), f32arg(c, 1), f32arg(c, 2), f32arg(c, 3), f32arg(c, 4)); c->r[0] = 0; X_RET(5); }
void xv_hle_D3DDevice_SetVertexData4ub(xctx *c) { XD3D_COUNT("D3DDevice_SetVertexData4ub"); im_set2("4ub", X_ARG(0), (X_ARG(1) & 0xFF) / 255.0f, (X_ARG(2) & 0xFF) / 255.0f, (X_ARG(3) & 0xFF) / 255.0f, (X_ARG(4) & 0xFF) / 255.0f); c->r[0] = 0; X_RET(5); }
void xv_hle_D3DDevice_SetVertexDataColor(xctx *c) { XD3D_COUNT("D3DDevice_SetVertexDataColor"); uint32_t d = X_ARG(1);
    im_set(X_ARG(0), ((d >> 16) & 0xFF) / 255.0f, ((d >> 8) & 0xFF) / 255.0f, (d & 0xFF) / 255.0f, ((d >> 24) & 0xFF) / 255.0f); c->r[0] = 0; X_RET(2); }
void xv_hle_D3DDevice_SetStreamSource(xctx *c) { XD3D_COUNT("D3DDevice_SetStreamSource"); XD3D_RET("SetStreamSource"); uint32_t i = X_ARG(0) & 3; xd3d_state.stream_vb[i] = X_ARG(1); xd3d_state.stream_stride[i] = X_ARG(2); c->r[0] = 0; X_RET(3); }
/* XDK 3925 D3D keeps state in globals the game reads straight out of the library's .data:
 *   D3D__IndexData   0x18F17C  (SetIndices writes pIndexBuffer->Data; Halo adds its own WORD offsets)
 *   D3D__TextureState 0x18F180 [stage*32 + type]   D3D__RenderState 0x18F380 [state]
 * The HLE has to keep those mirrors current or the game computes pointers from zero. */
#if defined(XV_GAME_DPL)
/* Driver: Parallel Lines retail (XDK 5849): SetIndices stores pIndexData->Data at 0x2A3364 (0x295599);
 * D3D_g_DeferredTextureState 0x2A3370 and D3D_g_RenderState 0x2A3570 per XbSymbolDatabase, confirmed by
 * SetRenderStateNotInline 0x299270; the dirty-flag word the inline setters OR into is 0x2A3368. */
#define D3D_G_INDEXDATA     0x002A3364u
#define D3D_G_TEXTURESTATE  0x002A3370u
#define D3D_G_DIRTYFLAGS    0x002A3368u
#else
#define D3D_G_INDEXDATA     0x0018F17Cu
#define D3D_G_TEXTURESTATE  0x0018F180u
#endif
uint32_t xd3d_texture_state(unsigned stage, unsigned state)
{
    if (stage >= 4 || state >= 32) return 0;
    return X_M32(D3D_G_TEXTURESTATE + (stage * 32 + state) * 4);
}
#if defined(XV_GAME_DPL)
#define D3D_G_RENDERSTATE   0x002A3570u
#else
#define D3D_G_RENDERSTATE   0x0018F380u
#endif
/* D3D__RenderState[st]: the deferred states (fog, lighting, ...) are only kept there - D3D applies them at
 * draw time, so the renderer reads them from the same array */
uint32_t xd3d_render_state(unsigned st) { return st < 0x100u ? X_M32(D3D_G_RENDERSTATE + st * 4) : 0; }
void xv_hle_D3DDevice_SetIndices(xctx *c) { XD3D_COUNT("D3DDevice_SetIndices"); XD3D_RET("SetIndices"); xd3d_state.indices = X_ARG(0); xd3d_state.index_base = X_ARG(1);
    X_W32(D3D_G_INDEXDATA) = X_ARG(0) ? X_M32(X_ARG(0) + 4) : 0;
    if (xd3d_hist_active()) D3DLOG("[hist] SetIndices ib %08X (common %08X data %08X lock %08X) base %u | [18F17C] %08X\n", X_ARG(0), X_ARG(0) ? X_M32(X_ARG(0)) : 0, X_ARG(0) ? X_M32(X_ARG(0) + 4) : 0, X_ARG(0) ? X_M32(X_ARG(0) + 8) : 0, X_ARG(1), X_M32(0x18F17Cu)); c->r[0] = 0; X_RET(2); }
void xv_hle_D3DDevice_SetTexture(xctx *c) { XD3D_COUNT("D3DDevice_SetTexture"); xd3d_state.texture[X_ARG(0) & 3] = X_ARG(1);
    { static unsigned n; static const char *e = (const char *)1; if (e == (const char *)1) e = getenv("XV_LOG_TEX");   /* r287: read once */
      if (e && n < 40 && xd3d_frame() >= (unsigned)atoi(e)) { n++; uint32_t t = X_ARG(1);
        xk_os_log("[tex] stage %u hdr %08X ret %08X : %08X %08X %08X %08X %08X | bd115 %08X %08X %08X | bd111 %08X %08X %08X\n", X_ARG(0), t, X_M32(c->r[4]),
            t ? X_M32(t) : 0, t ? X_M32(t + 4) : 0, t ? X_M32(t + 8) : 0, t ? X_M32(t + 12) : 0, t ? X_M32(t + 16) : 0,
            X_M32(0x80492CC8 + 0x24), X_M32(0x80492CC8 + 0x28), X_M32(0x80492CC8 + 0x2C), X_M32(0x80491D54 + 0x24), X_M32(0x80491D54 + 0x28), X_M32(0x80491D54 + 0x2C)); } }
    c->r[0] = 0; X_RET(2); }
/* D3DDevice_SetPalette(Stage, D3DPalette*): Halo's bump maps are P8 - the palette turns indices into normals */
void xv_hle_D3DDevice_SetPalette(xctx *c) { XD3D_COUNT("D3DDevice_SetPalette");
    uint32_t st = X_ARG(0), pal = X_ARG(1);
    uint32_t data = pal ? RES_DATA(pal) : 0;
    if (st < 4) xd3d_state.palette[st] = data ? (0x80000000u | data) : 0;
    { static unsigned n; if (n++ < 6) D3DLOG("SetPalette(stage %u, %08X -> entries @%08X, %u)\n", st, pal, data, pal ? 256u >> ((RES_COMMON(pal) >> 30) & 3) : 0); }
    c->r[0] = 0; X_RET(2); }
/* D3DRS_* -> NV2A method table in the D3D library (.rdata 0x1F08C8, 0x52 entries): states 0..0x33 are the
 * pixel shader def fields (D3DRS_PSALPHAINPUTS0 .. D3DRS_PSINPUTTEXTURE), the rest the simple states. */
#if defined(XV_GAME_DPL)
/* DPL: method table 0x2FC948 for states 0..0x5B (simple), dirty-flag masks 0x2FC718 for the deferred states
 * 0x5C..0x87 (SetRenderStateNotInline 0x299270..0x2992BA) */
#define D3D_RS_METHOD_TABLE 0x002FC948u
#define D3D_RS_SIMPLE_MAX   0x5Cu
#define D3D_RS_DEFERRED_MAX 0x88u
#define D3D_RS_DIRTY_TABLE  0x002FC718u
#else
#define D3D_RS_METHOD_TABLE 0x001F08C8u
#define D3D_RS_SIMPLE_MAX   0x52u
#define D3D_RS_DEFERRED_MAX 0x74u
#endif
uint32_t xd3d_fog_color(void) { return xd3d_state.fog_color; }   /* for the GXM bridge (xv_d3d.c) */
/* Alpha test state for the GXM bridge, packed: ref[7:0] | (func-0x200)[10:8] | enable[16].  NV097 alpha
 * funcs 0x200..0x207 = NEVER LESS EQUAL LEQUAL GREATER NOTEQUAL GEQUAL ALWAYS. */
uint32_t xd3d_alpha_test(void)
{
    uint32_t f = xd3d_state.alpha_func >= 0x200u && xd3d_state.alpha_func <= 0x207u ? xd3d_state.alpha_func - 0x200u : 7u;
    return (xd3d_state.alpha_ref & 0xFFu) | (f << 8) | ((xd3d_state.alpha_test ? 1u : 0u) << 16);
}
static void rs_method(uint32_t method, uint32_t v);
/* The polygon offset census (R424): which of the five NV2A methods - and D3DRS_ZBIAS - the game sets, how often, and
 * the first distinct values (one [d3d] line each, with the frame), so a device log shows whether the decals on the
 * walls (windows, graffiti) come with an offset at all. k: 0 POINT_ENABLE 0x330, 1 LINE_ENABLE 0x334, 2 FILL_ENABLE
 * 0x338, 3 SCALE_FACTOR 0x384, 4 BIAS 0x388 (floats), 5 ZBias (complex 0x95, an integer). The renderer's 5 s line reads
 * the counts (xd3d_poly_offset_census). Only these methods reach it: nothing on the hot path of the others. */
static unsigned g_po_n[6], g_po_nz[6];
static void po_seen(unsigned k, uint32_t v)
{
    g_po_n[k]++;
    if (k < 3 || k == 5 ? v != 0 : (v & 0x7FFFFFFFu) != 0) g_po_nz[k]++;   /* ZBias 0 sends -0.0f: zero */
    static uint32_t seen[32][2];
    static unsigned ns;
    unsigned i;
    for (i = 0; i < ns; ++i) if (seen[i][0] == k && seen[i][1] == v) return;
    if (ns >= 32) return;
    seen[ns][0] = k; seen[ns][1] = v; ns++;
    static const char *const nm[6] = { "POINT_ENABLE 330", "LINE_ENABLE 334", "FILL_ENABLE 338", "SCALE_FACTOR 384",
                                       "BIAS 388", "ZBIAS (complex 95)" };
    float f; memcpy(&f, &v, 4);
    D3DLOG("polygon offset %s = %08X (%g), frame %u (distinct value %u)\n", nm[k], v, k == 3 || k == 4 ? (double)f : (double)v,
           xd3d_frame(), ns);
}
void xd3d_poly_offset_census(unsigned n[6], unsigned nz[6], int reset)
{
    memcpy(n, g_po_n, sizeof g_po_n); memcpy(nz, g_po_nz, sizeof g_po_nz);
    if (reset) { memset(g_po_n, 0, sizeof g_po_n); memset(g_po_nz, 0, sizeof g_po_nz); }
}
#if defined(XV_GAME_DPL)
/* SetRenderStateNotInline's simple-state path (st < D3D_RS_SIMPLE_MAX: the method table's NV2A method, then
 * D3D__RenderState[st]), for the complex setters that go through it */
static void dpl_rs_simple(uint32_t st, uint32_t v)
{
    rs_method(X_M32(D3D_RS_METHOD_TABLE + st * 4), v);
    X_W32(D3D_G_RENDERSTATE + st * 4) = v;
}
/* XDK 5849's complex render states (D3DRS >= 0x88): the real SetRenderStateNotInline calls a setter from the
 * table at 0x2A16F8 (0x8F ZEnable, 0x93 CullMode, ...); DPL sets them only through it. Values are the Xbox
 * ones: CullMode 0 none / 0x900 CW / 0x901 CCW, FrontFace 0x900 CW / 0x901 CCW, FillMode GL enums. */
static void dpl_complex_state(uint32_t st, uint32_t v)
{
    switch (st) {
    case 0x8A: xd3d_state.fog_color = v; break;                              /* FogColor */
    case 0x8B: xd3d_state.fill_mode = v; break;                              /* FillMode */
    case 0x8F: xd3d_state.z_enable = v; break;                               /* ZEnable */
    case 0x90: xv_stencil_method(&xd3d_state.stencil, 0x32C, v != 0); break;  /* StencilEnable: NV097_SET_STENCIL_TEST_ENABLE */
    case 0x91: xv_stencil_method(&xd3d_state.stencil, 0x370, v); break;       /* StencilFail: NV097_SET_STENCIL_OP_FAIL */
    case 0x92: xd3d_state.front_face = v; break;                             /* FrontFace */
    case 0x93: xd3d_state.cull = v; break;                                   /* CullMode */
    case 0x94: xd3d_state.texture_factor = v; break;                         /* TextureFactor */
    case 0x95: {                                                             /* ZBias */
        /* what the table's setter, D3DDevice_SetRenderState_ZBias 0x299850 (0x2A16F8[0x95]), does - it never runs here,
         * this HLE replaces the call: fild (+ 2^32 when negative) and fchs = -ZBias, stored as a float; fmul by
         * [0x2FCBA8] = 0.25 on the unrounded value; then SetRenderStateNotInline 0x4D (POLYGONOFFSETZSLOPESCALE,
         * -ZBias / 4), 0x4E (POLYGONOFFSETZOFFSET, -ZBias), 0x4F / 0x50 / 0x51 (the POINT / WIREFRAME / SOLID
         * enables, ZBias != 0), and D3DRS_ZBias (0x2A37C4 = D3D__RenderState[0x95]) = ZBias. Doubles are exact here.
         * DPL only ever sends 0x95 = 0 (its boot table): no offset, as before. */
        const double z = -(double)v;
        const float zf = (float)z, sf = (float)(z * 0.25);
        uint32_t zb, sb;
        memcpy(&zb, &zf, 4); memcpy(&sb, &sf, 4);
        const uint32_t en = v != 0;
        po_seen(5, v);
        dpl_rs_simple(0x4Du, sb); dpl_rs_simple(0x4Eu, zb);
        dpl_rs_simple(0x4Fu, en); dpl_rs_simple(0x50u, en); dpl_rs_simple(0x51u, en);
        X_W32(D3D_G_RENDERSTATE + 0x95u * 4u) = v;
    } break;
    case 0xA0: xd3d_state.yuv_enable = v; break;                             /* YuvEnable */
    default: break;
    }
    { static uint32_t seen[64][2]; static unsigned ns;                       /* distinct (state, value): what DPL uses */
      unsigned i; for (i = 0; i < ns; ++i) if (seen[i][0] == st && seen[i][1] == v) break;
      if (i == ns && ns < 64) { seen[ns][0] = st; seen[ns][1] = v; ns++; D3DLOG("complex render state %02X = %08X\n", st, v); } }
}
#endif
void xv_hle_D3DDevice_SetRenderStateNotInline(xctx *c) { XD3D_COUNT("D3DDevice_SetRenderStateNotInline");
    uint32_t st = X_ARG(0), v = X_ARG(1);
    if (st < D3D_RS_SIMPLE_MAX) rs_method(X_M32(D3D_RS_METHOD_TABLE + st * 4), v);
#if defined(XV_GAME_DPL)
    else if (st < D3D_RS_DEFERRED_MAX) X_W32(D3D_G_DIRTYFLAGS) |= X_M32(D3D_RS_DIRTY_TABLE + st * 4);
#endif
    if (st < D3D_RS_DEFERRED_MAX) X_W32(D3D_G_RENDERSTATE + st * 4) = v;
#if defined(XV_GAME_DPL)
    else dpl_complex_state(st, v);
#endif
    c->r[0] = 0; X_RET(2); }
/* fastcall: ecx = NV2A method (push-buffer byte offset), edx = value.  Track blend / alpha-test state. */
static int ps_method_to_def(uint32_t m);
/* One NV2A render-state method (push-buffer offset) with its value: the common path for the fastcall
 * helper (ecx = method, edx = value) and for SetRenderStateNotInline (which D3D routes through it). */
static void rs_method(uint32_t method, uint32_t v)
{
    uint32_t m = method & 0x1FFC;
    xv_stencil_method(&xd3d_state.stencil, m, v);
    switch (m) {
    case 0x300: xd3d_state.alpha_test = v; break;      /* NV097_SET_ALPHA_TEST_ENABLE */
    case 0x304: xd3d_state.alpha_blend = v; break;     /* NV097_SET_BLEND_ENABLE */
    case 0x358: xd3d_state.color_mask = v; break;      /* NV097_SET_COLOR_MASK (Halo: alpha-only lightmap passes) */
    case 0x2A8: { xd3d_state.fog_color = v; static unsigned n; if (n++ < 6) D3DLOG("fog color %08X\n", v); } break;   /* NV097_SET_FOG_COLOR: was never tracked - fog blended toward black */
    case 0x33C: xd3d_state.alpha_func = v; break;      /* NV097_SET_ALPHA_FUNC (0x200 never .. 0x207 always) */
    case 0x340: xd3d_state.alpha_ref = v; break;
    case 0x344: xd3d_state.src_blend = v; break;       /* NV097_SET_BLEND_FUNC_SFACTOR (GL enums) */
    case 0x348: xd3d_state.dst_blend = v; break;
    case 0x350: xd3d_state.blend_op = v; break;
    case 0x354: xd3d_state.z_func = v; break;
    case 0x35C: xd3d_state.z_write = v; break;
    case 0x330: case 0x334: case 0x338: {              /* NV097_SET_POLY_OFFSET_POINT / LINE / FILL_ENABLE (D3DRS 0x4F-0x51) */
        const unsigned k = (m - 0x330u) >> 2;
        if (v) xd3d_state.po_enable |= 1u << k; else xd3d_state.po_enable &= ~(1u << k);
        po_seen(k, v);
    } break;
    case 0x384: memcpy(&xd3d_state.po_factor, &v, 4); po_seen(3, v); break;   /* NV097_SET_POLYGON_OFFSET_SCALE_FACTOR (D3DRS 0x4D) */
    case 0x388: memcpy(&xd3d_state.po_units, &v, 4); po_seen(4, v); break;    /* NV097_SET_POLYGON_OFFSET_BIAS (D3DRS 0x4E) */
    default: { int off = ps_method_to_def(m); if (off >= 0 && (!ps_synced || xd3d_state.ps_shadow[off / 4] != v)) { xd3d_state.ps_shadow[off / 4] = v; xd3d_state.ps_dirty = 1; } } break;
    }
    { static unsigned n; static int log_rs=-1;
      if (log_rs<0) log_rs=getenv("XV_LOG_RS")!=NULL;
      if (log_rs && n<40) { n++; xk_os_log("[rs] method %08X value %08X\n", method, v); } }
    if (xd3d_hist_active()) {                          /* which NV2A methods the game pokes directly this frame */
        unsigned i;
        for (i = 0; i < g_nhm; ++i) if (g_hm[i].m == m) break;
        if (i == g_nhm && g_nhm < 128) { g_hm[g_nhm].m = m; g_hm[g_nhm].n = 0; g_nhm++; }
        if (i < 128) { g_hm[i].n++; g_hm[i].last = v; }
    }
}
void xv_hle_D3DDevice_SetRenderState_Simple(xctx *c) { XD3D_COUNT("D3DDevice_SetRenderState_Simple"); rs_method(c->r[1], c->r[2]); X_RET(0); }
void xv_hle_D3DDevice_SetTextureStageStateNotInline(xctx *c) { XD3D_COUNT("D3DDevice_SetTextureStageStateNotInline");
    if (X_ARG(0) < 4 && X_ARG(1) < 32)
        X_W32(D3D_G_TEXTURESTATE + (X_ARG(0) * 32 + X_ARG(1)) * 4) = X_ARG(2);
    c->r[0] = 0; X_RET(3);
}
void xv_hle_D3DDevice_SetTextureState_TexCoordIndex(xctx *c) { XD3D_COUNT("D3DDevice_SetTextureState_TexCoordIndex"); X_RET(2); }
void xv_hle_D3DDevice_SetTextureState_BorderColor(xctx *c) { XD3D_COUNT("D3DDevice_SetTextureState_BorderColor"); X_RET(2); }
void xv_hle_D3DDevice_SetTextureState_ColorKeyColor(xctx *c) { XD3D_COUNT("D3DDevice_SetTextureState_ColorKeyColor"); X_RET(2); }
void xv_hle_D3DDevice_SetTextureState_BumpEnv(xctx *c) { XD3D_COUNT("D3DDevice_SetTextureState_BumpEnv"); X_RET(3); }
void xv_hle_D3DDevice_SetTextureState_Deferred(xctx *c) { XD3D_COUNT("D3DDevice_SetTextureState_Deferred"); if ((c->r[1] & 3) == c->r[1] && c->r[2] < 32) X_W32(D3D_G_TEXTURESTATE + ((c->r[1] << 5) + c->r[2]) * 4) = X_ARG(0); X_RET(1); }
/* Deferred render states (fog enable/table mode/start/end/density, lighting, ...) are applied by D3D at
   draw time; we don't consume them yet.  Log distinct (state, value) pairs so the fog setup can be read. */
void xv_hle_D3DDevice_SetRenderState_Deferred(xctx *c) {
    XD3D_COUNT("D3DDevice_SetRenderState_Deferred");
    static uint32_t seen[64][2]; static unsigned nseen;
    uint32_t st = c->r[1], v = c->r[2]; unsigned i;               /* __fastcall: ecx = state, edx = value */
    for (i = 0; i < nseen; ++i) if (seen[i][0] == st && seen[i][1] == v) break;
    if (i == nseen && nseen < 64) { seen[nseen][0] = st; seen[nseen][1] = v; nseen++; float f; memcpy(&f, &v, 4); D3DLOG("deferred rs[%u] = %08X (%g)\n", st, v, (double)f); }
    X_RET(0);
}
#define RS1(name) void xv_hle_D3DDevice_SetRenderState_##name(xctx *c) { X_RET(1); }
RS1(BackFillMode)
void xv_hle_D3DDevice_SetRenderState_CullMode(xctx *c) { XD3D_COUNT("D3DDevice_SetRenderState_CullMode"); xd3d_state.cull = X_ARG(0); X_RET(1); } RS1(DoNotCullUncompressed) RS1(Dxt1NoiseEnable) RS1(EdgeAntiAlias) RS1(FillMode)
/* Halo sets the fog colour through this dedicated inline helper, never via the generic
   render-state table (no 0x2A8 in it) - so a no-op stub here left the fog black. */
void xv_hle_D3DDevice_SetRenderState_FogColor(xctx *c) { XD3D_COUNT("D3DDevice_SetRenderState_FogColor"); uint32_t v = X_ARG(0); if (v != xd3d_state.fog_color) { xd3d_state.fog_color = v; static unsigned n; if (n++ < 8) D3DLOG("fog color %08X\n", v); } X_RET(1); }
RS1(FrontFace) RS1(LineWidth) RS1(LogicOp) RS1(MultiSampleAntiAlias) RS1(MultiSampleMask) RS1(MultiSampleType) RS1(NormalizeNormals)
RS1(OcclusionCullEnable) RS1(RopZCmpAlwaysRead) RS1(RopZRead) RS1(ShadowFunc) RS1(StencilCullEnable)
void xv_hle_D3DDevice_SetRenderState_PSTextureModes(xctx *c) {
    XD3D_COUNT("D3DDevice_SetRenderState_PSTextureModes");
    rs_method(0x1E70, X_ARG(0)); X_RET(1);
}
void xv_hle_D3DDevice_SetRenderState_StencilEnable(xctx *c)
{ XD3D_COUNT("D3DDevice_SetRenderState_StencilEnable"); rs_method(0x32c, X_ARG(0)); X_RET(1); }
void xv_hle_D3DDevice_SetRenderState_StencilFail(xctx *c)
{ XD3D_COUNT("D3DDevice_SetRenderState_StencilFail"); rs_method(0x370, X_ARG(0)); X_RET(1); }
 RS1(TextureFactor) RS1(TwoSidedLighting) RS1(VertexBlend) RS1(YuvEnable) RS1(ZBias)
void xv_hle_D3DDevice_SetRenderState_ZEnable(xctx *c) { XD3D_COUNT("D3DDevice_SetRenderState_ZEnable"); xd3d_state.z_enable = X_ARG(0); X_RET(1); }

/* ---- vertex / pixel shaders ------------------------------------------------------------------ */
static uint32_t fnv1a(const uint8_t *p, unsigned n) { uint32_t h = 0x811C9DC5u; while (n--) { h ^= *p++; h *= 0x01000193u; } return h; }
/* HRESULT D3DDevice_CreateVertexShader(pDeclaration, pFunction, pHandle, Usage) */
void xv_hle_D3DDevice_CreateVertexShader(xctx *c)
{ XD3D_COUNT("D3DDevice_CreateVertexShader");
    uint32_t decl = X_ARG(0), func = X_ARG(1), ph = X_ARG(2);
    uint32_t sh = xk_kalloc(64);                 /* guest-visible shader object: { decl, func, size, hash } */
    X_W32(sh) = decl; X_W32(sh + 4) = func;
    uint32_t size = 0, hash = 0;
    if (func) { size = 4 + 16 * X_M16(func + 2); hash = fnv1a(X_G(func), size); }
    X_W32(sh + 8) = size; X_W32(sh + 12) = hash;
    X_W32(ph) = sh | 1;
    D3DLOG("CreateVertexShader(decl %08X, func %08X [%u B, fnv %08X]) -> %08X\n", decl, func, size, hash, sh | 1);
    c->r[0] = 0; X_RET(4);
}
void xv_hle_D3DDevice_DeleteVertexShader(xctx *c) { XD3D_COUNT("D3DDevice_DeleteVertexShader"); c->r[0] = 0; X_RET(1); }
static uint32_t vs_instruction_count(uint32_t handle)
{
    uint32_t bytes = (handle & 1) ? X_M32((handle & ~1u) + 8) : 0;
    return bytes >= 4 ? (bytes - 4) / 16 : 0;
}
static void vs_load(uint32_t handle, uint32_t address)
{
    uint32_t count = vs_instruction_count(handle);
    if (!count || address >= XD3D_VS_SLOTS || count > XD3D_VS_SLOTS - address) return;
    if (g_vs_program[address] == handle) return; /* immutable program already resident */
    for (uint32_t i = address; i < address + count; ++i) {
        if (g_vs_owner[i]) {
            uint32_t start = g_vs_owner[i] - 1;
            /* A shorter replacement at the same start leaves old ownership
             * tags beyond its end; those must not invalidate the new program. */
            if (i < start + g_vs_length[start]) g_vs_program[start] = 0;
        }
        g_vs_owner[i] = (uint16_t)(address + 1);
    }
    g_vs_program[address] = handle;
    g_vs_length[address] = (uint16_t)count;
}
uint32_t xd3d_vs_resident(uint32_t address) { return address < XD3D_VS_SLOTS ? g_vs_program[address] : 0; }
void xv_hle_D3DDevice_SetVertexShader(xctx *c)
{
    XD3D_COUNT("D3DDevice_SetVertexShader"); XD3D_RET("SetVertexShader");
    uint32_t handle = X_ARG(0);
    xd3d_state.vs_handle = handle;
    if (handle) xd3d_state.vs_addr = 0;  /* a declaration/FVF draw; 0 leaves the direct selection */
    xd3d_state.vs_program = handle;
    if (handle & 1) vs_load(handle, 0);
    c->r[0] = 0; X_RET(1);
}
void xv_hle_D3DDevice_SelectVertexShader(xctx *c)
{
    XD3D_COUNT("D3DDevice_SelectVertexShader");
    uint32_t handle = X_ARG(0), address = X_ARG(1);
    if (handle) xd3d_state.vs_handle = handle;
    xd3d_state.vs_addr = address + 1;
    xd3d_state.vs_program = address < XD3D_VS_SLOTS ? g_vs_program[address] : 0;
    if (xd3d_hist_active()) D3DLOG("[hist] SelectVertexShader %08X address %u declaration %08X program %08X\n",
        handle, address, xd3d_state.vs_handle, xd3d_state.vs_program);
    c->r[0] = 0; X_RET(2);
}
void xv_hle_D3DDevice_LoadVertexShader(xctx *c)
{
    XD3D_COUNT("D3DDevice_LoadVertexShader");
    vs_load(X_ARG(0), X_ARG(1));
    if (xd3d_hist_active()) D3DLOG("[hist] LoadVertexShader %08X address %u instructions %u\n",
        X_ARG(0), X_ARG(1), vs_instruction_count(X_ARG(0)));
    c->r[0] = 0; X_RET(2);
}
void xv_hle_D3DDevice_GetVertexShaderSize(xctx *c)
{
    XD3D_COUNT("D3DDevice_GetVertexShaderSize");
    /* Xbox 3925 returns the instruction count from the function header,
     * not the byte length of our HLE shader object (GetVertexShaderSize 183C30). */
    if (X_ARG(1)) X_W32(X_ARG(1)) = vs_instruction_count(X_ARG(0));
    X_RET(2);
}
/* SetVertexShaderConstant(Register (-96..95), pConstantData, ConstantCount) */
void xv_hle_D3DDevice_SetVertexShaderConstant(xctx *c)
{ XD3D_COUNT("D3DDevice_SetVertexShaderConstant");
    int64_t reg = (int64_t)(int32_t)X_ARG(0) + 96;
    uint32_t src = X_ARG(1), n = X_ARG(2);
    if (xd3d_hist_active()) { const float *f = (const float *)X_G(src); D3DLOG("[hist] SetVertexShaderConstant(reg %d, n %u) from %08X: %.3f %.3f %.3f %.3f\n", (int32_t)X_ARG(0), n, X_M32(c->r[4]), f[0], f[1], f[2], f[3]); }
    /* NV2A's vertex ALU defines 0 * (inf|NaN) = 0, so Halo happily uploads non-finite constants (e.g. the
     * texture-transform row c[17].z = 1/scale^2 with scale 0 for a non-animated stage) and the dph against a
     * texcoord with a 0 component still comes out right.  GXM is IEEE: NaN texcoords sampled the second stage
     * along one column (the striped hull/base walls).  Replace non-finite components with 0 - identical to
     * the hardware result wherever the hardware result was sane. */
    int64_t lo = reg < 0 ? 0 : reg, hi = reg + n;
    if (hi > 192) hi = 192;
    if (lo < hi) {
        /* Range arithmetic is wide only at the boundary; the accepted row
         * loop remains 32-bit on Cortex-A9 and visits at most 192 registers. */
#if defined(XV_GAME_DPL) && XD3D_N14
        if (__builtin_expect(xd3d_state.vsc_ntag != 0, 0)) n14_untag((uint32_t)lo, (uint32_t)(hi - lo) * 4u);   /* R450 N14 */
#endif
        for (uint32_t row = (uint32_t)lo; row < (uint32_t)hi; ++row) {
            uint32_t i = row - (uint32_t)reg;
            float *d = xd3d_state.vsc[row]; memcpy(d, X_G(src + i * 16u), 16);
            for (int k = 0; k < 4; ++k) if (!isfinite(d[k])) { d[k] = 0.0f; static unsigned nn; if (nn++ < 8) D3DLOG("vs const c[%d].%c non-finite from %08X -> 0\n", (int)row - 96, "xyzw"[k], X_M32(c->r[4])); }
        }
        if ((uint32_t)lo < xd3d_state.vsc_dirty_lo) xd3d_state.vsc_dirty_lo = (uint32_t)lo;
        if ((uint32_t)hi > xd3d_state.vsc_dirty_hi) xd3d_state.vsc_dirty_hi = (uint32_t)hi;
    }
    c->r[0] = 0; X_RET(3);
}
/* Halo builds its register-combiner programs at run time into one scratch X_D3DPIXELSHADERDEF and
 * re-submits it before each material.  Hash the program fields (everything except the constant colours)
 * so the renderer can pick the fragment program compiled offline for that combiner setup, and route the
 * def's constants (PSConstant0/1[stage] -> D3D c[PSC0/1Mapping nibble]) to psc[]. */
static uint32_t psdef_hash(const uint8_t *d)
{
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < 0xF0; ++i) {
        if ((i >= 0x28 && i < 0x68) || (i >= 0xAC && i < 0xB4)) continue;       /* PSConstant0/1[8], final combiner constants */
        h = (h ^ d[i]) * 16777619u;
    }
    return h;
}
#include "../../runtime/xv_ps_key.h"
#include "../../runtime/xv_ps_identity.h"
static xv_ps_identity_cache ps_identity_cache;
static uint32_t ps_packed_colors[18];
static unsigned ps_colors_reused, ps_colors_computed;
void xd3d_prepare_report(unsigned frames)
{
    D3DLOG("[draw-state-cache] %u frames lookups %u adjacent %u reused %u computed %u\n",
        frames,ps_identity_cache.lookups,ps_identity_cache.adjacent_hits,
        ps_identity_cache.table_hits,ps_identity_cache.misses);
    ps_identity_cache.lookups=ps_identity_cache.adjacent_hits=0;
    ps_identity_cache.table_hits=ps_identity_cache.misses=0;
    D3DLOG("[material-prep] %u frames colors reused %u expanded %u\n",
        frames,ps_colors_reused,ps_colors_computed);
    ps_colors_reused=ps_colors_computed=0;
}
static void psdef_load(uint32_t def)
{
    uint32_t incoming[0xF0/4];
    x_guest_read(incoming,def,sizeof incoming);
    _Static_assert(sizeof incoming % 16u == 0 && sizeof incoming <= sizeof xd3d_state.ps_shadow, "psdef_load: xd3d_eq_16n's 16-byte blocks");
    if (!ps_synced || !xd3d_eq_16n(xd3d_state.ps_shadow,incoming,sizeof incoming)) {   /* R428 B5: was memcmp(..) != 0 */
        memcpy(xd3d_state.ps_shadow,incoming,sizeof incoming);
        xd3d_state.ps_dirty = 1;
    }
}
/* NV2A method (push-buffer offset) -> byte offset of the same field in X_D3DPIXELSHADERDEF, or -1.
 * D3DDevice_SetPixelShaderProgram writes exactly these registers from the def; Halo then patches
 * individual stages/constants per material through the fastcall push helper. */
static int ps_method_to_def(uint32_t m)
{
    if (m >= 0x0260 && m < 0x0280) return 0x00 + (m - 0x0260);   /* ALPHA_ICW[8]   PSAlphaInputs   */
    if (m == 0x0288) return 0x20;                                  /* SPECULAR_FOG_CW0  final ABCD   */
    if (m == 0x028C) return 0x24;                                  /* SPECULAR_FOG_CW1  final EFG    */
    if (m >= 0x0A60 && m < 0x0A80) return 0x28 + (m - 0x0A60);   /* FACTOR0[8]     PSConstant0     */
    if (m >= 0x0A80 && m < 0x0AA0) return 0x48 + (m - 0x0A80);   /* FACTOR1[8]     PSConstant1     */
    if (m >= 0x0AA0 && m < 0x0AC0) return 0x68 + (m - 0x0AA0);   /* ALPHA_OCW[8]   PSAlphaOutputs  */
    if (m >= 0x0AC0 && m < 0x0AE0) return 0x88 + (m - 0x0AC0);   /* COLOR_ICW[8]   PSRGBInputs     */
    if (m == 0x17F8) return 0xA8;                                  /* SHADER_CLIP_PLANE_MODE PSCompareMode */
    if (m == 0x1E20) return 0xAC;                                  /* SPECULAR_FOG_FACTOR0 final c0  */
    if (m == 0x1E24) return 0xB0;                                  /* SPECULAR_FOG_FACTOR1 final c1  */
    if (m >= 0x1E40 && m < 0x1E60) return 0xB4 + (m - 0x1E40);   /* COLOR_OCW[8]   PSRGBOutputs    */
    if (m == 0x1E60) return 0xD4;                                  /* COMBINER_CONTROL PSCombinerCount */
    if (m == 0x1E70) return 0xD8;                                  /* SHADER_STAGE_PROGRAM PSTextureModes (1D90 is COLOR_CLEAR_VALUE) */
    if (m == 0x1E74) return 0xDC;                                  /* DOT_RGBMAPPING PSDotMapping    */
    if (m == 0x1E78) return 0xE0;                                  /* SHADER_OTHER_STAGE_INPUT PSInputTexture */
    return -1;
}
void xd3d_ps_sync(void)
{
    if (!xd3d_state.ps_dirty) return;
    xd3d_state.ps_dirty = 0;
    const uint8_t *d = (const uint8_t *)xd3d_state.ps_shadow;
    static int cache_enabled=-1;
    if (cache_enabled<0) {
        const char *e=getenv("XV_PREP_STATE_CACHE");
        cache_enabled=!e || atoi(e)!=0;
        D3DLOG("draw preparation: shader identity cache %s\n",cache_enabled?"on":"off");
    }
    if (cache_enabled) xv_ps_identity_lookup(&ps_identity_cache,d,&xd3d_state.ps_hash,&xd3d_state.ps_key);
    else { xd3d_state.ps_hash=psdef_hash(d); xd3d_state.ps_key=xv_ps_program_key(d); }
    /* NV2A constants are per stage (UNIQUE_C0/C1, which Halo always sets); PSC0/1Mapping only matters for
     * SetPixelShaderConstant, which Halo never calls.  Layout matches pixelshader_recomp_gen.py's psc[18]. */
    /* Program changes frequently leave stage colors alone. Compare their exact
     * packed values, never shader hashes or guest pointers. ps_synced gates the
     * first expansion (including an all-zero program) and state-reset paths. */
    #define PSC_SET(idx, col) do { uint32_t col_ = (col); \
        if (cache_enabled && ps_synced && ps_packed_colors[(idx)] == col_) { ++ps_colors_reused; break; } \
        ps_packed_colors[(idx)] = col_; ++ps_colors_computed; \
        float *o_ = xd3d_state.psc[(idx)]; \
        o_[0] = ((col_ >> 16) & 0xFF) / 255.0f; o_[1] = ((col_ >> 8) & 0xFF) / 255.0f; o_[2] = (col_ & 0xFF) / 255.0f; o_[3] = (col_ >> 24) / 255.0f; } while (0)
    for (unsigned i = 0; i < 8; ++i) {
        PSC_SET(i, xd3d_state.ps_shadow[0x28 / 4 + i]);
        PSC_SET(8 + i, xd3d_state.ps_shadow[0x48 / 4 + i]);
    }
    PSC_SET(16, xd3d_state.ps_shadow[0xAC / 4]);
    PSC_SET(17, xd3d_state.ps_shadow[0xB0 / 4]);
    #undef PSC_SET
    ps_synced=1;
    static uint32_t seen[512]; static unsigned nseen;
    /* This is a bounded diagnostic capture, not a shader cache. Once full,
     * stop before scanning/formatting: uncached hashes otherwise log on every
     * draw. Shader identity and constants above must still update normally. */
    if (nseen == 512) return;
    for (unsigned i = 0; i < nseen; ++i) if (seen[i] == xd3d_state.ps_hash) return;
    seen[nseen++] = xd3d_state.ps_hash;
    static const char digits[] = "0123456789ABCDEF";
    char hex[0xF0 * 2 + 1];
    for (unsigned i = 0; i < 0xF0; ++i) {
        hex[2 * i] = digits[d[i] >> 4];
        hex[2 * i + 1] = digits[d[i] & 15];
    }
    hex[sizeof hex - 1] = 0;
    D3DLOG("[psdef] %08X %s\n", xd3d_state.ps_hash, hex);
    if (nseen == 512)
        D3DLOG("shader definition capture limit reached (512); further dumps suppressed, shader updates remain active\n");
}
void xv_hle_D3DDevice_SetPixelShaderProgram(xctx *c) { XD3D_COUNT("D3DDevice_SetPixelShaderProgram"); xd3d_state.ps_def = X_ARG(0); if (X_ARG(0)) psdef_load(X_ARG(0)); else { memset(xd3d_state.ps_shadow, 0, sizeof xd3d_state.ps_shadow); xd3d_state.ps_dirty = 1; } c->r[0] = 0; X_RET(1); }

/* ---- resources ------------------------------------------------------------------------------ */
static uint32_t make_pixel_container(unsigned w, unsigned h, unsigned d, unsigned levels, unsigned fmt, int cube, int volume, uint32_t *out_bytes)
{
    if (!levels) { levels = 1; unsigned m = w > h ? w : h; while (m > 1) { m >>= 1; levels++; } }
    uint32_t total = 0; unsigned lw = w, lh = h, ld = d;
    for (unsigned l = 0; l < levels; ++l) { total += level_bytes(fmt, lw, lh, ld) * (cube ? 6 : 1); lw = lw > 1 ? lw >> 1 : 1; lh = lh > 1 ? lh >> 1 : 1; ld = ld > 1 ? ld >> 1 : 1; }
    total = (total + 127) & ~127u;
    uint32_t hdr = new_header(X_D3DCOMMON_TYPE_TEXTURE, 64);
    uint32_t phys = xk_phys_alloc(total ? total : 128, 128, 0, 0, 1);
    RES_DATA(hdr) = phys;
    int linear = fmt_is_linear(fmt);
    uint32_t f = 1u | (cube ? 4u : 0) | ((volume ? 3u : 2u) << 4) | ((fmt & 0xFF) << 8) | ((levels & 0xF) << 16);
    if (!linear) f |= (log2u(w) << 20) | (log2u(h) << 24) | (log2u(d) << 28);
    PC_FORMAT(hdr) = f;
    PC_SIZE(hdr) = linear ? (((w - 1) & 0xFFF) | (((h - 1) & 0xFFF) << 12) | (((((w * fmt_bits(fmt) / 8 + 63) & ~63u) / 64) - 1) << 24)) : 0;
    if (out_bytes) *out_bytes = total;
    if (!phys) D3DLOG("out of physical memory for %ux%ux%u fmt %02X (%u KB)\n", w, h, d, fmt, total >> 10);
    return hdr;
}
/* HRESULT D3DDevice_CreateTexture(Width, Height, Levels, Usage, Format, Pool, ppTexture) */
void xv_hle_D3DDevice_CreateTexture(xctx *c)
{ XD3D_COUNT("D3DDevice_CreateTexture");
    uint32_t bytes; uint32_t t = make_pixel_container(X_ARG(0), X_ARG(1), 1, X_ARG(2), X_ARG(4), 0, 0, &bytes);
    static unsigned n; if (n++ < 16) D3DLOG("CreateTexture(%ux%u, levels %u, fmt %02X) -> %08X data %08X (%u KB)\n", X_ARG(0), X_ARG(1), X_ARG(2), X_ARG(4), t, RES_DATA(t), bytes >> 10);
    X_W32(X_ARG(6)) = t; c->r[0] = RES_DATA(t) ? 0 : 0x8007000Eu; X_RET(7);
}
/* HRESULT CreateImageSurface(Width, Height, Format, ppSurface). This Halo symbol
 * manifest has no named entry; guest-created headers still use the same layout. */
void xv_hle_D3DDevice_CreateImageSurface(xctx *c)
{
    XD3D_COUNT("D3DDevice_CreateImageSurface");
    uint32_t s = make_pixel_container(X_ARG(0), X_ARG(1), 1, 1, X_ARG(2), 0, 0, NULL);
    RES_COMMON(s) = (RES_COMMON(s) & ~0x00070000u) | X_D3DCOMMON_TYPE_SURFACE;
    SURF_PARENT(s) = 0;
    X_W32(X_ARG(3)) = s; c->r[0] = RES_DATA(s) ? 0 : 0x8007000Eu; X_RET(4);
}
/* HRESULT D3DDevice_CreateVolumeTexture(Width, Height, Depth, Levels, Usage, Format, Pool, ppVolumeTexture) */
void xv_hle_D3DDevice_CreateVolumeTexture(xctx *c) { XD3D_COUNT("D3DDevice_CreateVolumeTexture"); uint32_t t = make_pixel_container(X_ARG(0), X_ARG(1), X_ARG(2), X_ARG(3), X_ARG(5), 0, 1, NULL); X_W32(X_ARG(7)) = t; c->r[0] = RES_DATA(t) ? 0 : 0x8007000Eu; X_RET(8); }
/* HRESULT D3DDevice_CreateCubeTexture(EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture) */
void xv_hle_D3DDevice_CreateCubeTexture(xctx *c) { XD3D_COUNT("D3DDevice_CreateCubeTexture"); uint32_t t = make_pixel_container(X_ARG(0), X_ARG(0), 1, X_ARG(1), X_ARG(3), 1, 0, NULL); X_W32(X_ARG(5)) = t; c->r[0] = RES_DATA(t) ? 0 : 0x8007000Eu; X_RET(6); }
/* HRESULT D3DDevice_CreateVertexBuffer(Length, Usage, FVF, Pool, ppVertexBuffer) */
void xv_hle_D3DDevice_CreateVertexBuffer(xctx *c)
{ XD3D_COUNT("D3DDevice_CreateVertexBuffer");
    uint32_t vb = new_header(X_D3DCOMMON_TYPE_VERTEXBUFFER, 64); uint32_t len = (X_ARG(0) + 127) & ~127u;
    RES_DATA(vb) = xk_phys_alloc(len ? len : 128, 128, 0, 0, 1);
    static unsigned n; if (n++ < 8) D3DLOG("CreateVertexBuffer(%u B) -> %08X data %08X\n", X_ARG(0), vb, RES_DATA(vb));
    X_W32(X_ARG(4)) = vb; c->r[0] = RES_DATA(vb) ? 0 : 0x8007000Eu; X_RET(5);
}
/* HRESULT D3DDevice_CreateIndexBuffer(Length, Usage, Format, Pool, ppIndexBuffer) */
void xv_hle_D3DDevice_CreateIndexBuffer(xctx *c)
{ XD3D_COUNT("D3DDevice_CreateIndexBuffer");
    uint32_t ib = new_header(X_D3DCOMMON_TYPE_INDEXBUFFER, 64); uint32_t len = (X_ARG(0) + 127) & ~127u;
    RES_DATA(ib) = xk_phys_alloc(len ? len : 128, 128, 0, 0, 1);
    X_W32(X_ARG(4)) = ib; c->r[0] = RES_DATA(ib) ? 0 : 0x8007000Eu; X_RET(5);
}
/* HRESULT D3DDevice_CreatePalette(Size (0=256,1=128,2=64,3=32 entries), ppPalette) */
void xv_hle_D3DDevice_CreatePalette(xctx *c)
{ XD3D_COUNT("D3DDevice_CreatePalette");
    uint32_t p = new_header(X_D3DCOMMON_TYPE_PALETTE, 64); unsigned entries = 256u >> (X_ARG(0) & 3);
    RES_DATA(p) = xk_phys_alloc(entries * 4, 128, 0, 0, 1); RES_COMMON(p) |= (X_ARG(0) & 3) << 30;
    X_W32(X_ARG(1)) = p; c->r[0] = 0; X_RET(2);
}
/* D3DResource_Register(pThis, pBase): fix up a resource whose Data is an offset from pBase (Halo cache resources) */
void xv_hle_D3DResource_Register(xctx *c)
{ XD3D_COUNT("D3DResource_Register");
    uint32_t r = X_ARG(0), base = X_ARG(1);
    uint32_t data = RES_DATA(r);
    RES_DATA(r) = (base + data) & 0x03FFFFFFu;              /* physical */
    RES_COMMON(r) = (RES_COMMON(r) & ~X_D3DCOMMON_REFCOUNT_MASK) | 1;
    static unsigned n; if (n++ < 6) D3DLOG("Register(%08X: common %08X data %08X + base %08X -> %08X)\n", r, RES_COMMON(r), data, base, RES_DATA(r));
    c->r[0] = 0; X_RET(2);
}
static uint32_t release_resource(uint32_t r)
{
    uint32_t common = RES_COMMON(r), rc = common & X_D3DCOMMON_REFCOUNT_MASK;
    if (!(r & 3u)) {                          /* atomic (res_ref): only the release that takes it to 0 frees */
        uint32_t *w = (uint32_t *)X_G(r);
        common = __atomic_load_n(w, __ATOMIC_ACQUIRE);
        for (;;) {
            rc = common & X_D3DCOMMON_REFCOUNT_MASK;
            if (!rc) return 0;
            uint32_t nv = rc > 1 ? common - 1u : common & ~X_D3DCOMMON_REFCOUNT_MASK;
            if (__atomic_compare_exchange_n(w, &common, nv, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
        }
        if (rc > 1) return rc - 1;
    } else if (rc > 1) { RES_COMMON(r)--; return rc - 1; }
    if (rc) {
        if (r & 3u) RES_COMMON(r) &= ~X_D3DCOMMON_REFCOUNT_MASK;
        if ((common & 0x00070000u) == X_D3DCOMMON_TYPE_SURFACE && SURF_PARENT(r)) {
            uint32_t parent = SURF_PARENT(r); SURF_PARENT(r) = 0;
            release_resource(parent);
        } else if ((common & X_D3DCOMMON_D3DCREATED) && RES_DATA(r)) {
            xd3d_r_state("ReleaseRenderTarget", RES_DATA(r), 0, 0);
            xk_phys_free(RES_DATA(r));
        }
        RES_DATA(r) = 0;
    }
    return rc ? rc - 1 : 0;
}
void xv_hle_D3DResource_Release(xctx *c)
{ XD3D_EXEMPT("D3DResource_Release", X_ARG(0) == g_dev.backbuffer); c->r[0] = release_resource(X_ARG(0)); X_RET(1); }
void xv_hle_D3DResource_AddRef(xctx *c) { XD3D_COUNT("D3DResource_AddRef"); res_ref(X_ARG(0)); c->r[0] = RES_COMMON(X_ARG(0)) & X_D3DCOMMON_REFCOUNT_MASK; X_RET(1); }
void xv_hle_D3DResource_IsBusy(xctx *c) { XD3D_COUNT("D3DResource_IsBusy"); c->r[0] = 0; X_RET(1); }
void xv_hle_D3DResource_BlockUntilNotBusy(xctx *c) { XD3D_COUNT("D3DResource_BlockUntilNotBusy"); X_RET(1); }
void xv_hle_D3DResource_GetDevice(xctx *c) { XD3D_COUNT("D3DResource_GetDevice"); X_W32(X_ARG(1)) = g_xd3d_device; c->r[0] = 0; X_RET(2); }

/* ---- locking: hand the game CPU pointers into the physical storage ---------------------------- */
static void level_geom(uint32_t hdr, unsigned level, unsigned *w, unsigned *h, unsigned *d, unsigned *fmt, uint32_t *offset, unsigned *pitch)
{
    uint32_t f = PC_FORMAT(hdr), s = PC_SIZE(hdr); *fmt = (f >> 8) & 0xFF;
    unsigned W, H, D = 1;
    if (s) { W = (s & 0xFFF) + 1; H = ((s >> 12) & 0xFFF) + 1; } else { W = 1u << ((f >> 20) & 0xF); H = 1u << ((f >> 24) & 0xF); D = 1u << ((f >> 28) & 0xF); }
    int cube = (f & 4) != 0; uint32_t off = 0;
    for (unsigned l = 0; l < level; ++l) { off += level_bytes(*fmt, W, H, D) * (cube ? 6 : 1); W = W > 1 ? W >> 1 : 1; H = H > 1 ? H >> 1 : 1; D = D > 1 ? D >> 1 : 1; }
    *w = W; *h = H; *d = D; *offset = off;
    *pitch = fmt_is_dxt(*fmt) ? ((W + 3) / 4) * (*fmt == 0x0C ? 8 : 16) : (s ? (level ? ((W * fmt_bits(*fmt) / 8 + 63) & ~63u) : (((s >> 24) & 0xFF) + 1) * 64) : W * fmt_bits(*fmt) / 8);
}
/* D3DTexture_LockRect(pThis, Level, pLockedRect { INT Pitch; void *pBits; }, pRect, Flags) */
void xv_hle_D3DTexture_LockRect(xctx *c)
{ XD3D_COUNT("D3DTexture_LockRect");
    uint32_t t = X_ARG(0), lr = X_ARG(2); unsigned w, h, d, fmt, pitch; uint32_t off;
    level_geom(t, X_ARG(1), &w, &h, &d, &fmt, &off, &pitch);
    X_W32(lr) = pitch; X_W32(lr + 4) = GUEST_PTR(RES_DATA(t) + off);
    c->r[0] = 0; X_RET(5);
}
void xv_hle_D3DSurface_LockRect(xctx *c) { XD3D_COUNT("D3DSurface_LockRect"); uint32_t s = X_ARG(0), lr = X_ARG(1); unsigned w, h, d, fmt, pitch; uint32_t off; level_geom(s, 0, &w, &h, &d, &fmt, &off, &pitch); X_W32(lr) = pitch; X_W32(lr + 4) = GUEST_PTR(RES_DATA(s)); c->r[0] = 0; X_RET(4); }
/* D3DCubeTexture_LockRect(pThis, FaceType, Level, pLockedRect, pRect, Flags) */
void xv_hle_D3DCubeTexture_LockRect(xctx *c)
{ XD3D_COUNT("D3DCubeTexture_LockRect");
    uint32_t t = X_ARG(0), lr = X_ARG(3); unsigned w, h, d, fmt, pitch; uint32_t off;
    level_geom(t, X_ARG(2), &w, &h, &d, &fmt, &off, &pitch);
    uint32_t face = level_bytes(fmt, w, h, 1) * X_ARG(1);
    X_W32(lr) = pitch; X_W32(lr + 4) = GUEST_PTR(RES_DATA(t) + off + face);
    c->r[0] = 0; X_RET(6);
}
/* D3DVolumeTexture_LockBox(pThis, Level, pLockedBox { RowPitch, SlicePitch, pBits }, pBox, Flags) */
void xv_hle_D3DVolumeTexture_LockBox(xctx *c)
{ XD3D_COUNT("D3DVolumeTexture_LockBox");
    uint32_t t = X_ARG(0), lb = X_ARG(2); unsigned w, h, d, fmt, pitch; uint32_t off;
    level_geom(t, X_ARG(1), &w, &h, &d, &fmt, &off, &pitch);
    X_W32(lb) = pitch; X_W32(lb + 4) = pitch * h; X_W32(lb + 8) = GUEST_PTR(RES_DATA(t) + off);
    c->r[0] = 0; X_RET(5);
}
/* D3DVertexBuffer_Lock(pThis, OffsetToLock, SizeToLock, ppbData, Flags) */
void xv_hle_D3DVertexBuffer_Lock(xctx *c) { XD3D_COUNT("D3DVertexBuffer_Lock"); X_W32(X_ARG(3)) = GUEST_PTR(RES_DATA(X_ARG(0)) + X_ARG(1)); c->r[0] = 0; X_RET(5); }
void xv_hle_D3DIndexBuffer_Lock(xctx *c) { XD3D_COUNT("D3DIndexBuffer_Lock"); X_W32(X_ARG(3)) = GUEST_PTR(RES_DATA(X_ARG(0)) + X_ARG(1)); c->r[0] = 0; X_RET(5); }
void xv_hle_D3DPalette_Lock(xctx *c) { XD3D_COUNT("D3DPalette_Lock"); X_W32(X_ARG(1)) = GUEST_PTR(RES_DATA(X_ARG(0))); c->r[0] = 0; X_RET(3); }
/* Xbox 3925 D3DSURFACE_DESC is 28 bytes, with no PC Pool field.
 * Get2DSurfaceDesc @189940 writes Width/Height at +14/+18, not +18/+1C. */
static void fill_desc(uint32_t s, unsigned level, uint32_t desc)
{
    unsigned w, h, d, fmt, pitch; uint32_t off;
    level_geom(s, level, &w, &h, &d, &fmt, &off, &pitch);
    uint32_t f=PC_FORMAT(s), type=1, usage=0;
    if ((RES_COMMON(s)&0x00070000u)==X_D3DCOMMON_TYPE_TEXTURE)
        type=(f&4u) ? 5u : ((f>>4)&15u)==3u ? 4u : 3u;
    else if (((f>>4)&15u)==3u) type=2;
    /* Base-level capabilities from Halo 3925's format table at 18DF10. */
    if (!level) switch (fmt) {
    case 0x03: case 0x05: case 0x06: case 0x07: case 0x11:
    case 0x12: case 0x13: case 0x17: case 0x1C: case 0x1E: usage=1; break;
    case 0x2A: case 0x2B: case 0x2C: case 0x2D:
    case 0x2E: case 0x2F: case 0x30: case 0x31: usage=2; break;
    }
    uint32_t size=fmt_is_dxt(fmt) ? level_bytes(fmt,w,h,d) : pitch*h*d;
    uint32_t words[7]={fmt,type,usage,size,0x11u,w,h}; /* Xbox MULTISAMPLE_NONE */
    x_guest_write(desc,words,sizeof words);
}
void xv_hle_D3DSurface_GetDesc(xctx *c) { XD3D_EXEMPT("D3DSurface_GetDesc", X_ARG(0) == g_dev.backbuffer); fill_desc(X_ARG(0), 0, X_ARG(1)); c->r[0] = 0; X_RET(2); }
void xv_hle_Get2DSurfaceDesc(xctx *c) { XD3D_COUNT("Get2DSurfaceDesc"); fill_desc(X_ARG(0), X_ARG(1), X_ARG(2)); X_RET(3); }
/* D3DTexture_GetSurfaceLevel(pThis, Level, ppSurface): a surface header aliasing the level */
void xv_hle_D3DTexture_GetSurfaceLevel(xctx *c)
{ XD3D_COUNT("D3DTexture_GetSurfaceLevel");
    uint32_t t = X_ARG(0); unsigned w, h, d, fmt, pitch; uint32_t off; level_geom(t, X_ARG(1), &w, &h, &d, &fmt, &off, &pitch);
    uint32_t s = new_header(X_D3DCOMMON_TYPE_SURFACE, 64);
    RES_DATA(s) = RES_DATA(t) + off; RES_COMMON(s) &= ~X_D3DCOMMON_D3DCREATED;
    PC_FORMAT(s) = (PC_FORMAT(t) & ~0xFFF00000u) | (log2u(w) << 20) | (log2u(h) << 24); PC_SIZE(s) = PC_SIZE(t) ? ((w - 1) | ((h - 1) << 12) | ((pitch / 64 - 1) << 24)) : 0; SURF_PARENT(s) = t;
    res_ref(t);
    X_W32(X_ARG(2)) = s; c->r[0] = 0; X_RET(3);
}

/* ---- DirectSound ------------------------------------------------------------------------ */
static uint32_t ds_obj(unsigned size) { uint32_t o = xk_kalloc(size); X_W32(o) = 1; { static unsigned n; if (n++ < 200 && getenv("XV_LOG_DS")) D3DLOG("ds_obj %08X (%u B)\n", o, size); } return o; }
/* Sound STREAMS are XMediaObjects: Halo drives them through the COM vtable ({QI, AddRef, Release, GetInfo,
 * GetStatus, Process, Discontinuity, Flush}), not the IDirectSoundStream_* C wrappers.  Point our objects
 * at the XBE's real CDirectSoundStream vtable (3925: 0x1D6CF4) and dispatch its methods here - they are
 * HLE symbols the recompiler only tables when called directly (xv_hle_extra is xv_call's second table). */
#if defined(XV_GAME_DPL)
/* DPL: CDirectSoundStream constructor 0x2AA4ED sets [obj] = 0x2F83C0 (AddRef 2A9073, Release 2A90BA, GetInfo
 */
#define DS_STREAM_VTBL  0x002F83C0u
#define DS_STREAM_VTBL2 0x002F83B0u
#else
#define DS_STREAM_VTBL  0x001D6CF0u
#define DS_STREAM_VTBL2 0x001D6CE4u
#endif
/* Halo 3925: CDirectSoundStream::vtbl AddRef, Release, GetInfo, GetStatus, Process, Discontinuity, Flush (from the constructor at 0x1946EA) */
/* Stream packet pacing.  Bink (and the game's sound streamer) submit XMEDIAPACKETs through Process() and
 * spin until *pdwStatus leaves PENDING - with a silent sink that never happens and the intro movie hangs
 * the main thread.  Complete each packet after its real-time duration at the stream's byte rate, so the
 * movie runs at the speed its audio track dictates.  Completion is checked whenever the game touches the
 * sound system (DoWork once per frame, GetStatus/Process from the feeder). */
#include "xk_audio.h"
#include "dsound_state.h"
/* R443 (port, 11-15): FIXED DT. With Recchain's switch on (dpl_fixdt_hz != 0; weak until its package is linked) the DirectSound
 * layer's clock is the guest's virtual clock V (dpl_fixdt_now, 733,333,333 ticks a second), read on the game thread inside the
 * guest's own call: a packet is due at its queue time on V plus its length at the stream's byte rate, it completes only inside
 * the guest's DirectSound calls (Process, GetStatus, DoWork, Flush; at a preempt only by the backstop, xd3d_dpl.inc
 * dpl_ds_preempt_v: 256 of core 0's preempts with no DirectSound call), and a buffer's status and play cursor
 * come from V. The mixer is not asked: it plays what it has (it may starve or skip in slow motion). Never ON this run: the
 * monotonic clock and the mixer, exactly as before. The clock is continuous across a switch (an offset); ON from boot the
 * offset is 0, so a replay reads V only. */
#include "xk_fixdt.h"   /* R443 (port, 11-15): FIXED DT: the replay clock V (weak until the package is linked) */
#if defined(XV_GAME_DPL)
#define DS_FIXDT() xk_fixdt_on()
#define DS_V_US() (xk_fixdt_now() * 3u / 2200u)      /* V in microseconds */
#else
#define DS_FIXDT() 0
#define DS_V_US() 0ull
#endif
static int g_ds_clk_mode;             /* 0: never ON (the monotonic clock), 1: ON (V), 2: OFF after ON */
static int g_ds_clk_read;             /* the clock was read in mode 0 (so a later ON continues from it) */
static int64_t g_ds_clk_ofs;          /* added to the mode's source: no jump at a switch */
static uint64_t g_ds_clk_last;        /* the last value read in modes 1 and 2 */
static uint64_t ds_clk_switch(int on)
{
    const uint64_t src = on ? DS_V_US() : xk_os_monotonic_us();
    uint64_t prev = src;                                               /* ON from boot: V itself */
    if (g_ds_clk_mode == 1) prev = (uint64_t)((int64_t)DS_V_US() + g_ds_clk_ofs);
    else if (g_ds_clk_mode == 2) prev = (uint64_t)((int64_t)xk_os_monotonic_us() + g_ds_clk_ofs);
    else if (g_ds_clk_read) prev = xk_os_monotonic_us();
    if (prev < g_ds_clk_last) prev = g_ds_clk_last;                     /* never back */
    g_ds_clk_ofs = (int64_t)prev - (int64_t)src;
    g_ds_clk_mode = on ? 1 : 2;
    { static unsigned n; if (n++ < 8) xk_os_log("[fixdt] [audio] DirectSound now on %s (clock offset %lld us)%s\n", on ? "the virtual clock V: packets complete on V inside the guest's calls (at a preempt only by the backstop)" : "the monotonic clock and the mixer again",
          (long long)g_ds_clk_ofs, on && !g_ds_clk_ofs ? ", from boot" : ""); }
    return g_ds_clk_last = prev;
}
/* the DS layer's microseconds: today's monotonic clock until the switch is first seen on */
static uint64_t ds_now_us(void)
{
    if (__builtin_expect(DS_FIXDT(), 0)) {
        if (__builtin_expect(g_ds_clk_mode != 1, 0)) return ds_clk_switch(1);
        if (__builtin_expect(xk_on_aux(), 0)) { static int said; if (!said) { said = 1; xk_os_log("[fail] [fixdt] [audio] DirectSound read V on the tick thread (a timing row is on with FIXED DT): its completions are not deterministic\n"); } }
        return g_ds_clk_last = (uint64_t)((int64_t)DS_V_US() + g_ds_clk_ofs);
    }
    if (__builtin_expect(!g_ds_clk_mode, 1)) { g_ds_clk_read = 1; return xk_os_monotonic_us(); }
    if (g_ds_clk_mode == 1) return ds_clk_switch(0);
    return g_ds_clk_last = (uint64_t)((int64_t)xk_os_monotonic_us() + g_ds_clk_ofs);
}
/* R443 (port, 11-15): FIXED DT: the DS BACKSTOP's state (ON only; xd3d_dpl.inc dpl_ds_preempt_v, the 5 s line ds_v_report).
 * g_ds_v_idle: core 0's preempts since the guest's last DirectSound call that completes packets (a pump: Process, GetStatus,
 * DoWork) while an unpaused stream has a packet queued, due or not. g_ds_v_force: set around the backstop's pump, where each
 * unpaused stream's oldest packet completes even if V has not reached its due time (then the ones due on V). The rest count
 * that pump's deliveries, for its line. */
#define DS_V_BACKSTOP 256
static int g_ds_v_idle, g_ds_v_force;
static unsigned g_ds_v_fn, g_ds_v_early;
static uint32_t g_ds_v_fobj;
static int ds_log_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) { const char *e = getenv("XV_DSOUND_LOG"); enabled = e && !strcmp(e, "1"); }
    return enabled;
}
static void ds_state_format(ds_state *s, uint32_t wfx)
{
    s->tag = 1; s->channels = 2; s->rate = 48000; s->bits = 16; s->align = 4;
    if (!wfx) return;
    s->tag = X_M16(wfx);
    uint32_t ch = X_M16(wfx + 2), rate = X_M32(wfx + 4);
    if (ch == 1 || ch == 2) s->channels = ch;
    if (rate >= 4000 && rate <= 96000) s->rate = rate;
    s->bits = X_M16(wfx + 14) == 8 ? 8 : 16;
    s->align = s->tag == 0x69 ? (X_M16(wfx + 12) ? X_M16(wfx + 12) : 36 * s->channels) : s->channels * (s->bits / 8);
}
static void ds_state_log(const char *event, uint32_t obj, ds_state *s, int queued)
{
    if (ds_log_enabled()) D3DLOG("dsound %s obj=%08X bytes=%u format=%X ch=%u bits=%u rate=%u loop=%d duration_us=%llu start_us=%llu end_us=%llu queued=%d\n",
        event, obj, s->size, s->tag, s->channels, s->bits, ds_state_rate(s), s->looping,
        (unsigned long long)s->duration_us, (unsigned long long)s->start_us, (unsigned long long)s->end_us, queued);
}
static int ds_state_report(uint32_t obj, ds_state *s, int playing, int queued)
{
    static unsigned transitions;
    if (playing != s->last_report) {
        if (ds_log_enabled() && transitions++ < 256) ds_state_log(playing ? "IsPlaying 0->1" : "IsPlaying 1->0", obj, s, queued);
        s->last_report = playing;
    }
    return playing;
}
/* With a second host thread running guest code (the port's tick thread, xk_aux_register: xk_aux_tp set) core 0 and
 * the tick can both be in DirectSound - the tick's batch runs the game's sound streams (CDirectSoundStream_Process)
 * while core 0's frame calls DirectSoundDoWork. The stream and buffer tables and a stream's packet queue change under
 * this lock: recursive, its owner the host thread's TLS base, a host yield while another holds it. Guest callbacks
 * run outside it (one could wait on a guest lock the other side holds). Without the tick thread it is never taken. */
static volatile uint32_t g_ds_owner;
static unsigned g_ds_depth;
static int ds_lock(void)
{
#if defined(__vita__)
    if (!xk_aux_tp) return 0;
    const uint32_t me = xk_host_tp();
    if (__atomic_load_n(&g_ds_owner, __ATOMIC_ACQUIRE) == me) { ++g_ds_depth; return 1; }
    for (uint32_t free_ = 0; !__atomic_compare_exchange_n(&g_ds_owner, &free_, me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED); free_ = 0)
        xk_os_sleep_us(0);
    g_ds_depth = 1;
    return 1;
#else
    return 0;
#endif
}
static void ds_unlock(int locked) { if (locked && !--g_ds_depth) __atomic_store_n(&g_ds_owner, 0u, __ATOMIC_RELEASE); }
#define DS_MAX_STREAMS 128
/* XMEDIAPACKET status words. The XDK's are HRESULTs: PENDING = E_PENDING, FLUSHED = E_ABORT. Halo only tests
 * for non-zero, so Xita used 1 and 2; DPL's music frees a packet slot unless its status is exactly
 * E_PENDING (0x001CF0E3), so with 1 it refilled packets still queued, overran the stream and restarted the
 * track - no music. */
#if defined(XV_GAME_DPL)
#define DS_PKT_PENDING 0x8000000Au
#define DS_PKT_FLUSHED 0x80004004u
#else
#define DS_PKT_PENDING 1u
#define DS_PKT_FLUSHED 2u
#endif
/* DSSTREAMDESC.dwMaxAttachedPackets is honoured up to this. DPL's music stream asks for 20 (0x001CFAA0) and
 * keeps 20 in flight; at 8 its 9th packet was refused (E_FAIL), the music update failed and the game
 * dropped the track and started it again, several times a second - no music. */
#define DS_MAX_PKTS    32
/* R443 (port, 11-15): FIXED DT: mixed = the mixer took the packet (ON, its completion on V lets the mixer's copy go); it sits in
 * the padding before due_us, so the struct keeps its 40 bytes */
typedef struct { uint32_t status_ptr, completed_ptr, size, event, context; int mixed; uint64_t due_us, report_due_us; } ds_pkt;
/* fed_aux: the last Process came from the tick thread - while its batch overlaps core 0 the global pumps (DoWork, the
 * preemption's) complete a stream's packets only on the host thread that feeds it, so its callbacks run where the
 * game's sound code for it runs (ds_pump_all) */
/* R443 (port, 11-15): FIXED DT (ON only): v_paused / v_pause_at = IDirectSoundStream_Pause on V (no packet completes while
 * paused; the queue's due times move on by the pause at the resume); v_done = bytes completed on V (the WMA layer's end of track) */
typedef struct { uint32_t obj; uint32_t bytes_per_sec; uint32_t callback, cb_context, max_pkts; uint64_t tail_us; ds_pkt q[DS_MAX_PKTS]; int nq; int voice; ds_state state; int refs; int pull_bound; int fed_aux;
                 int v_paused; uint64_t v_pause_at, v_done; } ds_stream;
#if defined(XV_GAME_DPL)
int dpl_wma_bind(uint32_t buf, int voice);       /* dpl/dpl_wma_hle.c: the music decoder behind this packet buffer */
#endif
static ds_stream g_ds_streams[DS_MAX_STREAMS];
static ds_stream *ds_stream_find(uint32_t obj) { for (int i = 0; i < DS_MAX_STREAMS; ++i) if (g_ds_streams[i].obj == obj) return &g_ds_streams[i]; return NULL; }
/* Completion: status/size out-params, the completion event, and - what Halo's mixer actually relies on -
 * the stream's DSSTREAMDESC.lpfnCallback(pStreamContext, pPacketContext, dwStatus) (__stdcall), which
 * decrements the channel's pending-packet count.  Without it the pump loop (0x28B00) spins forever once
 * a channel has 4 packets outstanding: that was the "freeze when the highlight moves" on hardware. */
static void ds_stream_pump(xctx *c, ds_stream *s)
{
    uint64_t now = ds_now_us();
    ds_pkt done[DS_MAX_PKTS]; int nd = 0;
    const int locked = ds_lock();
    if (__builtin_expect(g_ds_clk_mode == 1, 0)) {
        /* R443 (port, 11-15): FIXED DT: a packet completes at its due time on V (its queue time plus its length), here inside the
         * guest's call; the mixer lets its copy go then (it plays what it reached). The backstop's pump (g_ds_v_force, at a
         * preempt) also takes the oldest packet before its time; the mixer then drops a copy it has not played (host audio). */
        g_ds_v_idle = 0;
        while (s->nq && nd < DS_MAX_PKTS && !s->v_paused && (s->q[0].due_us <= now || (g_ds_v_force && !nd))) {
            if (__builtin_expect(g_ds_v_force, 0)) { g_ds_v_fn++; if (s->q[0].due_us > now) g_ds_v_early++; if (!g_ds_v_fobj) g_ds_v_fobj = s->obj; }
            done[nd++] = s->q[0]; memmove(&s->q[0], &s->q[1], (size_t)(s->nq - 1) * sizeof s->q[0]); s->nq--;
            s->v_done += done[nd - 1].size;
            if (done[nd - 1].mixed && xk_audio_stream_pop_head(s->voice) < 0) { static int said; if (!said) { said = 1; xk_os_log("[fail] [fixdt] [audio] stream %08X: the mixer had no copy of a completed packet (its queue and ours disagree; host audio only)\n", s->obj); } }
        }
    } else {
    /* complete a packet once the mixer has consumed it; fall back to its real-time due date (+300 ms slack)
     * so a stalled or absent audio device can never wedge Halo's packet pump */
    const uint64_t wall = g_ds_clk_mode ? xk_os_monotonic_us() : now;   /* R443 (port, 11-15): FIXED DT: the mixer's stamps are on the monotonic clock */
    int mixer_alive = xk_audio_available() && s->voice >= 0 && wall - xk_audio_last_mix_us() < 1000000;   /* produced a grain in the last second */
    while (s->nq && nd < DS_MAX_PKTS && (mixer_alive ? xk_audio_stream_pop_consumed(s->voice) : s->q[0].due_us + 300000 <= now)) {
        done[nd++] = s->q[0]; memmove(&s->q[0], &s->q[1], (size_t)(s->nq - 1) * sizeof s->q[0]); s->nq--;
    }
    }
    const uint32_t callback = s->callback, cb_context = s->cb_context;
    ds_unlock(locked);
    for (int i = 0; i < nd; ++i) {                                         /* outside the lock: the guest's callback */
        const ds_pkt p = done[i];
        if (p.completed_ptr) X_W32(p.completed_ptr) = p.size;
        if (p.status_ptr) X_W32(p.status_ptr) = 0;                        /* XMEDIAPACKET_STATUS_SUCCESS */
        if (p.event) { xk_obj *ev = xk_handle_get_type(p.event, XO_EVENT); if (ev) { ev->u.event.signaled = 1; xk_signal_check(); } }
        if (callback && c) { X_PUSH32(0); X_PUSH32(p.context); X_PUSH32(cb_context); X_PUSH32(0xDEAD0011u); xv_call(c, callback); }
    }
}
/* While the tick thread's batch overlaps core 0 (xk_aux_busy, TICK THREAD ON) each side completes only the streams
 * it feeds (fed_aux); otherwise - one side waiting, or no tick thread - every stream, as before */
static void ds_pump_all(xctx *c)
{
    const int aux = xk_on_aux(), split = xk_aux_busy;
    for (int i = 0; i < DS_MAX_STREAMS; ++i)
        if (g_ds_streams[i].obj && (!split || g_ds_streams[i].fed_aux == aux)) ds_stream_pump(c, &g_ds_streams[i]);
}
#if defined(XV_GAME_DPL)
/* R443 (port, 11-15): FIXED DT for dpl_wma_hle.c (the switch itself is xk_fixdt.h's): the bytes the stream on this mixer
 * voice has completed on V (its end of a track while ON; game thread; 0 = no stream has that voice) */
int xd3d_ds_voice_played(int voice, uint64_t *bytes)
{
    *bytes = 0;
    if (voice < 0) return 0;
    for (int i = 0; i < DS_MAX_STREAMS; ++i) if (g_ds_streams[i].obj && g_ds_streams[i].voice == voice) { *bytes = g_ds_streams[i].v_done; return 1; }
    return 0;
}
#endif
/* debug: detect a stream object whose vtable word got clobbered (called from the scheduler) */
void xd3d_ds_check(const char *where, uint32_t eip)
{
    static int reported;
    if (reported) return;
    for (int i = 0; i < DS_MAX_STREAMS; ++i) if (g_ds_streams[i].obj && X_M32(g_ds_streams[i].obj) != DS_STREAM_VTBL) {
        reported = 1;
        D3DLOG("STREAM OBJECT %08X CLOBBERED: word0 %08X word1 %08X (%s, eip~%08X)\n", g_ds_streams[i].obj, X_M32(g_ds_streams[i].obj), X_M32(g_ds_streams[i].obj + 4), where, eip);
        if (xk_cur) { char sb[400]; int k = 0; uint32_t esp = xk_cur->ctx.r[4];
            for (unsigned j = 0; j < 96 && k < 380; ++j) { uint32_t w = X_M32(esp + 4 * j); if (w >= 0x11000 && w < 0x3A0000) k += snprintf(sb + k, sizeof sb - k, " %X", w); }
            D3DLOG("  thread %d esp %08X regs eax %08X ecx %08X edx %08X edi %08X esi %08X stack:%s\n", xk_cur->id, esp, xk_cur->ctx.r[0], xk_cur->ctx.r[1], xk_cur->ctx.r[2], xk_cur->ctx.r[7], xk_cur->ctx.r[6], sb);
            D3DLOG("  kernel heap sample: dev %08X kthread8 word %08X | host ptr of obj now %p (page-table entry %08X)\n", X_M32(0x03D00B40), X_M32(0x03D00640), X_G(g_ds_streams[i].obj), g_xpt[g_ds_streams[i].obj >> 12]); }
    }
}
static uint32_t ds_stream_obj(uint32_t desc)
{
    uint32_t o = xk_kalloc(256); X_W32(o) = DS_STREAM_VTBL; X_W32(o + 4) = DS_STREAM_VTBL2;   /* second interface vtbl, as the real ctor sets */
    { static unsigned n; if (n++ < 200 && getenv("XV_LOG_DS")) D3DLOG("ds_stream_obj %08X host %p pte %08X\n", o, X_G(o), g_xpt[o >> 12]); }
    const int locked = ds_lock();
    ds_stream *s = ds_stream_find(0);
    if (!s) { static unsigned n; if (n++ < 4) D3DLOG("ds_stream_obj: all %d stream slots in use - this stream has no state (packets complete at once)\n", DS_MAX_STREAMS); }
    if (s) {
        memset(s, 0, sizeof *s); s->obj = o; s->bytes_per_sec = 192000; s->max_pkts = DS_MAX_PKTS; s->refs = 1;   /* 48 kHz 16-bit stereo default */
        s->fed_aux = xk_on_aux();
        /* DSSTREAMDESC { dwFlags, dwMaxAttachedPackets, lpwfxFormat, lpMixBins, lpfnCallback, lpvContext } */
        uint32_t wfx = desc ? X_M32(desc + 8) : 0;
        s->voice = xk_audio_voice_new(2, wfx);
        ds_state_format(&s->state, wfx); s->state.stopped = 1; ds_state_log("create stream", o, &s->state, 0);
        if (wfx) { uint32_t bps = X_M32(wfx + 8); if (bps >= 8000 && bps <= 2000000) s->bytes_per_sec = bps; }
        /* XDK 3925 DSSTREAMDESC has no lpMixBins: callback at +12, context at +16 (verified from Halo's calls) */
        if (desc) { uint32_t mp = X_M32(desc + 4); if (mp >= 1 && mp <= DS_MAX_PKTS) s->max_pkts = mp; s->callback = X_M32(desc + 12); s->cb_context = X_M32(desc + 16); }
        { static unsigned n; if (n++ < 3) D3DLOG("CreateSoundStream -> %08X desc %08X: %08X %08X %08X %08X %08X %08X %08X\n", o, desc, desc ? X_M32(desc) : 0, desc ? X_M32(desc + 4) : 0, desc ? X_M32(desc + 8) : 0, desc ? X_M32(desc + 12) : 0, desc ? X_M32(desc + 16) : 0, desc ? X_M32(desc + 20) : 0, desc ? X_M32(desc + 24) : 0); }
    }
    ds_unlock(locked);
    return o;
}
static void xv_hle_CDirectSoundStream_GetInfo(xctx *c)      { XD3D_COUNT("CDirectSoundStream_GetInfo"); uint32_t i = X_ARG(1); if (i) { X_W32(i) = 0; X_W32(i + 4) = 0; X_W32(i + 8) = 0; X_W32(i + 12) = 0; } c->r[0] = 0; X_RET(2); }   /* XMEDIAINFO: no fixed sizes */
static void xv_hle_CDirectSoundStream_GetStatus(xctx *c)
{ XD3D_COUNT("CDirectSoundStream_GetStatus");
    ds_stream *s = ds_stream_find(X_ARG(0)); if (s) ds_stream_pump(c, s);
    if (X_ARG(1)) X_W32(X_ARG(1)) = (!s || (uint32_t)s->nq < s->max_pkts) ? 0x1 : 0;   /* XMO_STATUSF_ACCEPT_INPUT_DATA */
    c->r[0] = 0; X_RET(2);
}
static void xv_hle_CDirectSoundStream_Process(xctx *c)
{ XD3D_COUNT("CDirectSoundStream_Process");
    ds_stream *s = ds_stream_find(X_ARG(0)); uint32_t pkt = X_ARG(1);      /* XMEDIAPACKET { pvBuffer, dwMaxSize, pdwCompletedSize, pdwStatus, hCompletionEvent, pContext } */
    if (s) ds_stream_pump(c, s);
    const int locked = ds_lock();                                          /* the queue (the pump took and left it) */
    if (s) s->fed_aux = xk_on_aux();
    if (pkt && s && (uint32_t)s->nq < s->max_pkts) {
        uint32_t size = X_M32(pkt + 4);
        /* R443 (port, 11-15): FIXED DT: ON, the queue time is V at the guest's submit (the pause's start while the stream is paused:
         * the resume moves the queue on by the pause) */
        uint64_t now = ds_now_us(), qnow = s->v_paused && g_ds_clk_mode == 1 ? s->v_pause_at : now, start = s->tail_us > qnow ? s->tail_us : qnow;
        ds_pkt *p = &s->q[s->nq++];
        /* 3925 XMEDIAPACKET = { pvBuffer, dwMaxSize, pdwCompletedSize, pdwStatus, pContext }: +0x10 is the packet
         * context Halo's callback keys on (a tag-data pointer, never an event handle) */
        p->size = size; p->completed_ptr = X_M32(pkt + 8); p->status_ptr = X_M32(pkt + 12); p->event = 0; p->context = X_M32(pkt + 16);
        p->due_us = start + (uint64_t)size * 1000000ull / (s->bytes_per_sec ? s->bytes_per_sec : 192000);
        s->tail_us = p->due_us;
        ds_state *st = &s->state;
        uint64_t report_start = !st->stopped && st->end_us > now ? st->end_us : now;
        st->size = size; st->duration_us = ds_state_duration(st, size);
        st->start_us = now; st->end_us = report_start + st->duration_us;
        p->report_due_us = st->end_us;
        st->stopped = st->paused = 0;
        ds_state_log("play packet", s->obj, st, s->nq);
        if (p->status_ptr) X_W32(p->status_ptr) = DS_PKT_PENDING;          /* XMEDIAPACKET_STATUS_PENDING */
        p->mixed = s->voice >= 0 && xk_audio_stream_push(s->voice, X_M32(pkt), size) == 0;   /* pvBuffer; R443 (port, 11-15): FIXED DT: mixed */
#if defined(XV_GAME_DPL)
        /* a packet the WMA decoder filled: the voice plays the decoder itself from now on (dpl_wma_hle.c) */
        if (s->voice >= 0 && !s->pull_bound && dpl_wma_bind(X_M32(pkt), s->voice)) s->pull_bound = 1;
#endif
        { static unsigned n; if (n++ < 3) D3DLOG("stream packet %u bytes = %u ms at %u B/s (max %u queued)\n", size, (unsigned)((uint64_t)size * 1000u / (s->bytes_per_sec ? s->bytes_per_sec : 1)), s->bytes_per_sec, s->max_pkts); }
        c->r[0] = 0;
    } else if (pkt && s) {
        c->r[0] = 0x80004005u;                                             /* E_FAIL: no packet slot (caller polls GetStatus) */
    } else if (pkt) {
        if (X_M32(pkt + 12)) X_W32(X_M32(pkt + 12)) = 0; if (X_M32(pkt + 8)) X_W32(X_M32(pkt + 8)) = X_M32(pkt + 4);   /* no stream state: complete now */
        c->r[0] = 0;
    } else c->r[0] = 0;
    ds_unlock(locked);
    X_RET(3);
}
static void xv_hle_CDirectSoundStream_Discontinuity(xctx *c){ XD3D_COUNT("CDirectSoundStream_Discontinuity"); c->r[0] = 0; X_RET(1); }
static void xv_hle_CDirectSoundStream_Flush(xctx *c)
{
    { ds_stream *fs = ds_stream_find(X_ARG(0)); if (fs && fs->voice >= 0) xk_audio_stream_flush(fs->voice); } XD3D_COUNT("CDirectSoundStream_Flush");
    ds_stream *s = ds_stream_find(X_ARG(0));
    if (s) { const int locked = ds_lock();                                 /* the queue is taken under the lock, the callbacks run outside it */
        ds_state_stop(&s->state, ds_now_us()); ds_state_log("stop flush", s->obj, &s->state, 0); int n = s->nq; ds_pkt q[DS_MAX_PKTS]; memcpy(q, s->q, sizeof q); s->nq = 0; s->tail_us = 0;
        const uint32_t callback = s->callback, cb_context = s->cb_context;
        ds_unlock(locked);
        for (int i = 0; i < n; ++i) { if (q[i].status_ptr) X_W32(q[i].status_ptr) = DS_PKT_FLUSHED;                        /* FLUSHED */
            if (callback) { X_PUSH32(DS_PKT_FLUSHED); X_PUSH32(q[i].context); X_PUSH32(cb_context); X_PUSH32(0xDEAD0011u); xv_call(c, callback); } } }
    c->r[0] = 0; X_RET(1);
}
#if defined(XV_GAME_DPL)
/* AddRef/Release (vtbl+0x00/+0x04, 0x2A9073/0x2A90BA), counted: Release used to stop the stream and keep
 * its slot, so every stream the game made and let go of stayed - DPL makes a new music stream with every
 * track, and after 128 the slots were gone: new streams had no state, their packets completed at once and
 * the music loop (0x001D0C91) spun refilling them, stalling the game for the length of each track. */
void xv_hle_CDirectSoundStream_AddRef(xctx *c)
{
    ds_stream *s = ds_stream_find(X_ARG(0));
    c->r[0] = s ? (uint32_t)++s->refs : 1; X_RET(1);
}
void xv_hle_CDirectSoundStream_Release(xctx *c)
{
    uint32_t o = X_ARG(0);
    ds_stream *s = o ? ds_stream_find(o) : NULL;
    if (!s) { c->r[0] = 0; X_RET(1); }
    if (--s->refs > 0) { c->r[0] = (uint32_t)s->refs; X_RET(1); }
    const int locked = ds_lock();
    ds_state_stop(&s->state, ds_now_us());
    if (s->voice >= 0) { xk_audio_stream_flush(s->voice); xk_audio_voice_free(s->voice); }
    memset(s, 0, sizeof *s);
    ds_unlock(locked);
    X_W32(o) = 0;
    xk_kfree(o);
    { static unsigned n; if (n++ < 4) D3DLOG("stream %08X released\n", o); }
    c->r[0] = 0; X_RET(1);
}
#endif
static void xv_hle_CDirectSoundStream_QueryInterface(xctx *c){ XD3D_COUNT("CDirectSoundStream_QueryInterface"); if (X_ARG(2)) X_W32(X_ARG(2)) = X_ARG(0); c->r[0] = 0; X_RET(3); }
const xv_fn_entry_t xv_hle_extra[] = {
#if defined(XV_GAME_DPL)
    { 0x002A9108u, xv_hle_CDirectSoundStream_GetInfo },          /* vtbl+0x08 */
    { 0x002A9207u, xv_hle_CDirectSoundStream_GetStatus },        /* vtbl+0x0C */
    { 0x002A9258u, xv_hle_CDirectSoundStream_Process },          /* vtbl+0x10 */
    { 0x002A916Fu, xv_hle_CDirectSoundStream_Discontinuity },    /* vtbl+0x14 */
    { 0x002A91BCu, xv_hle_CDirectSoundStream_Flush },            /* vtbl+0x18 */
#else
    { 0x001943BDu, xv_hle_CDirectSoundStream_QueryInterface },
    { 0x001937AAu, xv_hle_CDirectSoundStream_GetInfo },          /* vtbl+0x08 */
    { 0x0019384Fu, xv_hle_CDirectSoundStream_GetStatus },        /* vtbl+0x0C: Halo tests bit 0 (ACCEPT_INPUT_DATA) */
    { 0x00193884u, xv_hle_CDirectSoundStream_Process },          /* vtbl+0x10: (this, pPacket, NULL) */
    { 0x001937F5u, xv_hle_CDirectSoundStream_Discontinuity },    /* vtbl+0x14 */
    { 0x00193822u, xv_hle_CDirectSoundStream_Flush },            /* vtbl+0x18 */
#endif
    { 0, 0 } };
void xv_hle_DirectSoundCreate(xctx *c) { XD3D_COUNT("DirectSoundCreate"); { static int up; if (!up) { up = 1; extern int xk_audio_start(void); extern void xv_prof_start(void) __attribute__((weak)); if (xv_prof_start) xv_prof_start(); xk_audio_init(); if (xk_audio_start() != 0) D3DLOG("audio thread failed\n"); } } uint32_t ds = ds_obj(256); D3DLOG("DirectSoundCreate -> %08X\n", ds); X_W32(X_ARG(1)) = ds; c->r[0] = 0; X_RET(3); }
void xv_hle_DirectSoundDoWork(xctx *c) { XD3D_COUNT("DirectSoundDoWork"); ds_pump_all(c); X_RET(0); }
void xv_hle_DirectSoundUseFullHRTF(xctx *c) { XD3D_COUNT("DirectSoundUseFullHRTF"); X_RET(0); }
void xv_hle_DirectSoundEnterCriticalSection(xctx *c) { XD3D_COUNT("DirectSoundEnterCriticalSection"); X_RET(0); }
/* Sound BUFFERS.  Bink feeds the intro/attract movies through a looping DirectSound buffer and paces the
 * video off GetCurrentPosition, so the buffer needs real semantics: backing memory (app-supplied via
 * SetBufferData or allocated from DSBUFFERDESC.dwBufferBytes), Lock returning pointers into it, and a play
 * cursor that advances in real time at the format's byte rate while playing.  Silent otherwise. */
#define DS_MAX_BUFFERS 256
typedef struct { uint32_t obj, data, size, bytes_per_sec, base_pos; uint64_t start_us; int playing, looping; int voice; ds_state state; } ds_buffer;
static ds_buffer g_ds_buffers[DS_MAX_BUFFERS];
static ds_buffer *ds_buffer_scan(uint32_t obj) { for (int i = 0; i < DS_MAX_BUFFERS; ++i) if (g_ds_buffers[i].obj == obj) return &g_ds_buffers[i]; return NULL; }
/* Port 12-18 (ADD96 BA305): SOUND CALLS FAST PATH (menu "dsfast"; 0 = every sound call as before).
 * The look-up: an object's slot from a hint table, believed only if the slot holds the object now, else the scan. An object is in one slot at
 * most (ds_buffer_obj makes a fresh guest object for each), so a checked slot is the scan's answer. 0 (a free slot, a NULL pointer) always scans.
 * Any thread running guest code may read or write a hint: a stale one costs a scan, never a wrong slot. Every 64th answer (every one in a
 * checked build) is compared with the scan: dpl_ds_fast_bad, a [fail] line. The counts are plain: with two threads a few can be lost. */
int dpl_ds_fast = 1;
uint32_t dpl_ds_fast_bad;
static uint32_t g_dsf_hit, g_dsf_scan, g_dsf_same, g_dsf_noclk, g_dsf_full;
#define DSF_INC(v) __atomic_store_n(&(v), __atomic_load_n(&(v), __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED)
static uint16_t g_dsf_hint[256][2];  /* slot + 1, the newer first; 0 = none */
__attribute__((noinline, cold)) static void dsf_bad(uint32_t obj, const ds_buffer *got, const ds_buffer *want)
{
    const uint32_t n = __atomic_add_fetch(&dpl_ds_fast_bad, 1u, __ATOMIC_RELAXED);
    if (n <= 4) xk_os_log("[fail] [ds] SOUND CALLS FAST PATH: object %08X: slot %d, the scan says %d (%u so far)\n", obj,
                          got ? (int)(got - g_ds_buffers) : -1, want ? (int)(want - g_ds_buffers) : -1, n);
}
static ds_buffer *ds_buffer_find(uint32_t obj)
{
    if (!dpl_ds_fast || !obj) return ds_buffer_scan(obj);
    uint16_t *const h = g_dsf_hint[(obj * 0x9E3779B1u) >> 24];
    unsigned k = __atomic_load_n(&h[0], __ATOMIC_RELAXED);
    if (!(k && g_ds_buffers[k - 1u].obj == obj)) k = __atomic_load_n(&h[1], __ATOMIC_RELAXED);
    if (__builtin_expect(k && g_ds_buffers[k - 1u].obj == obj, 1)) {
        ds_buffer *const b = &g_ds_buffers[k - 1u];
        DSF_INC(g_dsf_hit);
#if !defined(XV_CHECK_GUEST_ADDRESS)
        if (!(g_dsf_hit & 63u))
#endif
        {   /* not on a slot another thread just released: the scan must still find this object */
            const ds_buffer *const w = ds_buffer_scan(obj);
            if (__builtin_expect(w != b, 0) && b->obj == obj) dsf_bad(obj, b, w);
        }
        return b;
    }
    DSF_INC(g_dsf_scan);
    ds_buffer *const b = ds_buffer_scan(obj);
    if (b) {
        __atomic_store_n(&h[1], __atomic_load_n(&h[0], __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        __atomic_store_n(&h[0], (uint16_t)(b - g_ds_buffers + 1), __ATOMIC_RELAXED);
    }
    return b;
}
/* SetFrequency's bookkeeping (what IsPlaying / GetStatus report; the mixer gets every call as before). The same pitch again moves nothing: start,
 * offset and end describe the same play-through. A stopped or paused buffer has no running time: the clock's value is never used. */
static void ds_fast_frequency(ds_buffer *b, uint32_t f)
{
    ds_state *const s = &b->state;
    if (f == s->frequency && s->size == b->size && s->duration_us) { DSF_INC(g_dsf_same); return; }
    const uint64_t old = s->size == b->size ? s->duration_us : ds_state_duration(s, b->size);   /* duration_us is always size's at this pitch */
    const int run = !s->stopped && !s->paused;
    s->frequency = f;
    if (run) DSF_INC(g_dsf_full); else DSF_INC(g_dsf_noclk);
    ds_state_retime(s, run ? ds_now_us() : s->start_us, old);
}
#if defined(XV_GAME_DPL)
/* The buffer's 3D setters do nothing here (the generated stubs' behaviour: eax = 0). Each call went through the fail watch's table; with the fast
 * path on, the first call of each still does (its one log line), the others are counted: the 5 s line (dpl_ds_fast_line). */
enum { DSQ_SetPosition, DSQ_SetVelocity, DSQ_SetMode, DSQ_SetMinDistance, DSQ_SetMaxDistance, DSQ_N };
static uint32_t g_dsq_n[DSQ_N];
extern int xv_trace_enabled; void xv_trace_call(xctx *c, const char *name, unsigned nargs);   /* xv_trace_stub.c: what the generated stubs call */
#define DS_QUIET(name, n) void xv_hle_IDirectSoundBuffer_##name(xctx *c) { \
    if (dpl_ds_fast && g_dsq_n[DSQ_##name] && !xv_trace_enabled) { DSF_INC(g_dsq_n[DSQ_##name]); } \
    else { xv_trace_call(c, "IDirectSoundBuffer_" #name, n); if (dpl_ds_fast) DSF_INC(g_dsq_n[DSQ_##name]); } \
    c->r[0] = 0; X_RET(n); }
DS_QUIET(SetPosition, 5) DS_QUIET(SetVelocity, 5) DS_QUIET(SetMode, 3) DS_QUIET(SetMinDistance, 3) DS_QUIET(SetMaxDistance, 3)
/* the 5 s line (dpl_menu.c, core 0): counts since the last one; 0 = nothing to say */
int dpl_ds_fast_line(char *b, unsigned cap)
{
    static uint32_t l[11]; uint32_t v[11] = { g_dsf_hit, g_dsf_scan, g_dsf_same, g_dsf_noclk, g_dsf_full, g_dsq_n[0], g_dsq_n[1], g_dsq_n[2], g_dsq_n[3], g_dsq_n[4], dpl_ds_fast_bad }, d[11];
    for (int i = 0; i < 11; ++i) { d[i] = v[i] - l[i]; l[i] = v[i]; }
    if (!dpl_ds_fast) return 0;
    return snprintf(b, cap, "[ds] fast path, 5 s: look-ups %u by hint, %u by scan; pitch calls: %u the same, %u stopped, %u with the clock; calls that do nothing: position %u, velocity %u, "
                            "mode %u, min distance %u, max distance %u; wrong slots %u (%u in all)\n", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], v[10]);
}
#endif
static uint32_t ds_buffer_obj(uint32_t desc)
{
    uint32_t o = ds_obj(256);
    const int locked = ds_lock();                                       /* the slot: the tick thread may make one too */
    ds_buffer *b = ds_buffer_find(0);
    if (b) { memset(b, 0, sizeof *b); b->bytes_per_sec = 192000; b->voice = -1; b->obj = o; }   /* Port 12-19 (BA311): cleared inside the lock; after it, obj
                                                                         * was 0 for a moment and a second thread making a buffer could take this slot */
    ds_unlock(locked);
    if (!b) return o;
    ds_state_format(&b->state, desc ? X_M32(desc + 12) : 0); b->state.stopped = 1;
    if (desc) {
        uint32_t bytes = X_M32(desc + 8), wfx = X_M32(desc + 12);                /* DSBUFFERDESC { dwSize, dwFlags, dwBufferBytes, lpwfxFormat, lpMixBins, dwInputMixBin } */
        if (wfx) { uint32_t bps = X_M32(wfx + 8); if (bps >= 8000 && bps <= 2000000) b->bytes_per_sec = bps; }
        if (bytes && bytes <= (8u << 20)) { b->size = bytes; b->data = xk_kalloc(bytes); }
        b->voice = xk_audio_voice_new(1, wfx);
        if (b->data) xk_audio_voice_set_data(b->voice, b->data, b->size);
    } else b->voice = xk_audio_voice_new(1, 0);
    b->state.size = b->size; b->state.duration_us = ds_state_duration(&b->state, b->size); ds_state_log("create buffer", o, &b->state, 0);
    return o;
}
static uint32_t ds_buffer_pos(ds_buffer *b)
{
    if (!b->size) return 0;
    /* R443 (port, 11-15): FIXED DT: ON, the cursor below on V ((V - start) x byte rate, wrapped / one-shot clamped); never the mixer's */
    if (!DS_FIXDT() && xk_audio_available() && b->voice >= 0) {        /* the mixer's cursor is the truth */
        if (b->playing && !xk_audio_voice_playing(b->voice)) { b->playing = 0; b->base_pos = 0; return 0; }
        return xk_audio_voice_pos(b->voice) % b->size;
    }
    if (!b->playing) return b->base_pos % b->size;
    uint64_t adv = (ds_now_us() - b->start_us) * b->bytes_per_sec / 1000000ull + b->base_pos;
    if (b->looping) return (uint32_t)(adv % b->size);
    if (adv >= b->size) { b->playing = 0; b->base_pos = 0; return 0; }   /* one-shot finished */
    return (uint32_t)adv;
}
/* 3925 helper returns a normalized BOOL in EAX (ret 4), not HRESULT/status.
 * HLE objects replace the whole interface; only native wrappers need +0x24. */
static ds_state *ds_voice_state(uint32_t obj, uint32_t *resolved, int *queued)
{
    if (!obj) return NULL;
    ds_buffer *b = ds_buffer_find(obj); ds_stream *s = ds_stream_find(obj);
    if (!b && !s) { obj = X_M32(obj + 0x24); if (!obj) return NULL; b = ds_buffer_find(obj); s = ds_stream_find(obj); }
    *resolved = obj; *queued = 0;
    /* Callback-pending packets may already have drained. Never require DoWork
     * from a caller spinning in IsPlaying; do not dispatch callbacks here. */
    if (s) { uint64_t now = ds_now_us();
        for (int i = 0; i < s->nq; ++i) if (now < s->q[i].report_due_us) ++*queued;
    }
    return b ? &b->state : s ? &s->state : NULL;
}
void xv_hle_DSoundVoiceIsPlaying(xctx *c)
{
    XD3D_COUNT("DSoundVoiceIsPlaying");
    uint32_t obj = X_ARG(0); int queued = 0;
    ds_state *s = ds_voice_state(obj, &obj, &queued);
    c->r[0] = s ? ds_state_report(obj, s, ds_state_playing(s, ds_now_us()) ||
        (!s->stopped && !s->paused && queued > 0), queued) : 0;
    X_RET(1);
}
void xv_hle_DSoundVoiceStop(xctx *c)
{
    XD3D_COUNT("DSoundVoiceStop");
    uint32_t obj = X_ARG(0); int queued = 0;
    ds_state *s = ds_voice_state(obj, &obj, &queued);
    if (s) {
        ds_state_stop(s, ds_now_us());
        ds_stream *stream = ds_stream_find(obj);
        if (stream) for (int i = 0; i < stream->nq; ++i) stream->q[i].report_due_us = 0;
        ds_state_log("stop helper", obj, s, queued);
    }
    c->r[0] = 0; X_RET(1);
}
void xv_hle_DirectSoundCreateBuffer(xctx *c) { XD3D_COUNT("DirectSoundCreateBuffer"); X_W32(X_ARG(1)) = ds_buffer_obj(X_ARG(0)); c->r[0] = 0; X_RET(2); }
void xv_hle_IDirectSound_CreateSoundBuffer(xctx *c) { XD3D_COUNT("IDirectSound_CreateSoundBuffer"); X_W32(X_ARG(2)) = ds_buffer_obj(X_ARG(1)); c->r[0] = 0; X_RET(4); }
void xv_hle_IDirectSound_CreateSoundStream(xctx *c) { XD3D_COUNT("IDirectSound_CreateSoundStream"); X_W32(X_ARG(2)) = ds_stream_obj(X_ARG(1)); c->r[0] = 0; X_RET(4); }
void xv_hle_IDirectSound_DownloadEffectsImage(xctx *c) { XD3D_COUNT("IDirectSound_DownloadEffectsImage"); if (X_ARG(4)) X_W32(X_ARG(4)) = ds_obj(64); c->r[0] = 0; X_RET(5); }
/* DSCAPS { dwFree2DBuffers, dwFree3DBuffers, dwFreeBufferSGEs, dwMemoryAllocated } */
void xv_hle_IDirectSound_GetCaps(xctx *c) { XD3D_COUNT("IDirectSound_GetCaps"); X_W32(X_ARG(1)) = 256; X_W32(X_ARG(1) + 4) = 64; X_W32(X_ARG(1) + 8) = 4096; X_W32(X_ARG(1) + 12) = 0; c->r[0] = 0; X_RET(2); }
void xv_hle_IDirectSound_GetSpeakerConfig(xctx *c) { XD3D_COUNT("IDirectSound_GetSpeakerConfig"); X_W32(X_ARG(1)) = 0x00000001; c->r[0] = 0; X_RET(2); }   /* DSSPEAKER_STEREO */
void xv_hle_IDirectSound_Release(xctx *c) { XD3D_COUNT("IDirectSound_Release"); c->r[0] = 0; X_RET(1); }
void xv_hle_DSound_CRefCount_AddRef(xctx *c) { XD3D_COUNT("DSound_CRefCount_AddRef"); c->r[0] = 2; X_RET(1); }
void xv_hle_DSound_CRefCount_Release(xctx *c) { XD3D_COUNT("DSound_CRefCount_Release"); c->r[0] = 1; X_RET(1); }
#define DS_OK(name, n) void xv_hle_##name(xctx *c) { c->r[0] = 0; X_RET(n); }
DS_OK(IDirectSound_CommitDeferredSettings, 1) DS_OK(IDirectSound_SetDistanceFactor, 3) DS_OK(IDirectSound_SetI3DL2Listener, 3)
DS_OK(IDirectSound_SetMixBinHeadroom, 3) DS_OK(IDirectSound_SetOrientation, 8) DS_OK(IDirectSound_SetPosition, 5)
DS_OK(IDirectSound_SetRolloffFactor, 3) DS_OK(IDirectSound_SetVelocity, 5)
void xv_hle_IDirectSoundBuffer_GetStatus(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_GetStatus");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b) ds_buffer_pos(b);
    int playing = b ? ds_state_report(b->obj, &b->state, ds_state_playing(&b->state, ds_now_us()), 0) : 0;
    if (X_ARG(1)) X_W32(X_ARG(1)) = playing ? (1u | (b->state.looping ? 4u : 0)) : 0;
    c->r[0] = 0;
    X_RET(2);
}
/* Lock(pThis, dwOffset, dwBytes, ppvAudioPtr1, pdwAudioBytes1, ppvAudioPtr2, pdwAudioBytes2, dwFlags) */
void xv_hle_IDirectSoundBuffer_Lock(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_Lock");
    ds_buffer *b = ds_buffer_find(X_ARG(0)); uint32_t off = X_ARG(1), bytes = X_ARG(2);
    uint32_t p1 = 0, n1 = 0, p2 = 0, n2 = 0;
    if (b && b->data && b->size) {
        if (X_ARG(7) & 0x2) bytes = b->size;                                   /* DSBLOCK_ENTIREBUFFER */
        off %= b->size; if (bytes > b->size) bytes = b->size;
        n1 = b->size - off < bytes ? b->size - off : bytes; p1 = b->data + off;
        if (bytes > n1) { n2 = bytes - n1; p2 = b->data; }
    }
    if (X_ARG(3)) X_W32(X_ARG(3)) = p1; if (X_ARG(4)) X_W32(X_ARG(4)) = n1;
    if (X_ARG(5)) X_W32(X_ARG(5)) = p2; if (X_ARG(6)) X_W32(X_ARG(6)) = n2;
    c->r[0] = (b && b->data) ? 0 : 0x88780032u;                              /* DSERR_INVALIDPARAM */
    X_RET(8);
}
void xv_hle_IDirectSoundBuffer_Play(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_Play");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b) {
        b->base_pos = ds_buffer_pos(b);
        b->start_us = ds_now_us();
        b->playing = 1;
        b->looping = (X_ARG(3) & 1) != 0;
        xk_audio_voice_play(b->voice, b->looping);
        ds_state_stop(&b->state, b->start_us);
        ds_state_play(&b->state, b->start_us, b->looping);
        ds_state_log("play buffer", b->obj, &b->state, 0);
    }
    c->r[0] = 0;
    X_RET(4);
}
void xv_hle_IDirectSoundBuffer_Release(xctx *c) { XD3D_COUNT("IDirectSoundBuffer_Release"); const int locked = ds_lock(); ds_buffer *b = ds_buffer_find(X_ARG(0)); if (b) { ds_state_stop(&b->state, ds_now_us()); ds_state_log("stop release", b->obj, &b->state, 0); xk_audio_voice_free(b->voice); b->obj = 0; } ds_unlock(locked); c->r[0] = 0; X_RET(1); }
void xv_hle_IDirectSoundBuffer_SetBufferData(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_SetBufferData");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b && X_ARG(1)) {
        if (!ds_state_playing(&b->state, ds_now_us())) b->state.stopped = 1;
        b->data = X_ARG(1);
        b->size = X_ARG(2);
        b->state.size = b->size;
        b->state.offset_us = 0;
        b->state.duration_us = ds_state_duration(&b->state, b->size);
        b->state.start_us = ds_now_us();
        b->state.end_us = b->state.start_us + b->state.duration_us;
        xk_audio_voice_set_data(b->voice, b->data, b->size);
    }
    c->r[0] = 0;
    X_RET(3);
}
void xv_hle_IDirectSoundBuffer_SetCurrentPosition(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_SetCurrentPosition");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b) {
        if (!ds_state_playing(&b->state, ds_now_us())) b->state.stopped = 1;
        b->base_pos = X_ARG(1);
        b->start_us = ds_now_us();
        xk_audio_voice_set_pos(b->voice, X_ARG(1));
        uint32_t pos = X_ARG(1);
        if (b->state.align) pos -= pos % b->state.align;
        b->state.offset_us = ds_state_duration(&b->state, pos < b->size ? pos : b->size);
        b->state.start_us = b->start_us;
        b->state.end_us = b->start_us + ds_state_duration(&b->state, b->size) - b->state.offset_us;
    }
    c->r[0] = 0;
    X_RET(2);
}
void xv_hle_IDirectSoundBuffer_SetFrequency(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_SetFrequency");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b) {
        if (dpl_ds_fast) ds_fast_frequency(b, X_ARG(1) >= 100 && X_ARG(1) <= 192000 ? X_ARG(1) : 0);   /* Port 12-18 (BA305) */
        else {
        uint64_t old = ds_state_duration(&b->state, b->size);
        b->state.frequency = X_ARG(1) >= 100 && X_ARG(1) <= 192000 ? X_ARG(1) : 0;
        ds_state_retime(&b->state, ds_now_us(), old);
        }
        xk_audio_voice_set_frequency(b->voice, X_ARG(1));
    }
    c->r[0] = 0;
    X_RET(2);
}
void xv_hle_IDirectSoundBuffer_SetVolume(xctx *c) { XD3D_COUNT("IDirectSoundBuffer_SetVolume"); ds_buffer *b = ds_buffer_find(X_ARG(0)); if (b) xk_audio_voice_set_volume_db100(b->voice, (int32_t)X_ARG(1)); c->r[0] = 0; X_RET(2); }
void xv_hle_IDirectSoundBuffer_SetLoopRegion(xctx *c) { XD3D_COUNT("IDirectSoundBuffer_SetLoopRegion"); ds_buffer *b = ds_buffer_find(X_ARG(0)); if (b) xk_audio_voice_set_loop(b->voice, X_ARG(1), X_ARG(2)); c->r[0] = 0; X_RET(3); }
void xv_hle_IDirectSoundBuffer_SetFormat(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_SetFormat");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b && X_ARG(1)) {
        uint64_t old = ds_state_duration(&b->state, b->size);
        ds_state_format(&b->state, X_ARG(1));
        ds_state_retime(&b->state, ds_now_us(), old);
        xk_audio_voice_set_format(b->voice, X_ARG(1));
        uint32_t bps = X_M32(X_ARG(1) + 8);
        if (bps >= 8000 && bps <= 2000000) b->bytes_per_sec = bps;
    }
    c->r[0] = 0;
    X_RET(2);
}
DS_OK(IDirectSoundBuffer_SetHeadroom, 2) DS_OK(IDirectSoundBuffer_SetMixBins, 2)
DS_OK(IDirectSoundBuffer_SetPitch, 2) DS_OK(IDirectSoundBuffer_Unlock, 5)
void xv_hle_IDirectSoundBuffer_Stop(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_Stop");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b) {
        b->base_pos = ds_buffer_pos(b);
        b->playing = 0;
        xk_audio_voice_stop(b->voice);
        ds_state_stop(&b->state, ds_now_us());
        ds_state_log("stop buffer", b->obj, &b->state, 0);
    }
    c->r[0] = 0;
    X_RET(1);
}
DS_OK(IDirectSoundStream_SetConeAngles, 4) DS_OK(IDirectSoundStream_SetConeOrientation, 5) DS_OK(IDirectSoundStream_SetConeOutsideVolume, 3)
DS_OK(IDirectSoundStream_SetI3DL2Source, 3) DS_OK(IDirectSoundStream_SetMaxDistance, 3) DS_OK(IDirectSoundStream_SetMinDistance, 3)
DS_OK(IDirectSoundStream_SetMixBinVolumes_12, 3) DS_OK(IDirectSoundStream_SetMode, 3) DS_OK(IDirectSoundStream_SetPosition, 5)
DS_OK(IDirectSoundStream_SetVelocity, 5) DS_OK(CDirectSoundBufferSettings_SetBufferData, 2)
#if !defined(XV_GAME_DPL)     /* DPL: counted and freed (above, by ds_stream_obj) */
DS_OK(CDirectSoundStream_AddRef, 1)
void xv_hle_CDirectSoundStream_Release(xctx *c)
{
    ds_stream *s = ds_stream_find(X_ARG(0));
    if (s) { ds_state_stop(&s->state, ds_now_us()); ds_state_log("stop release", s->obj, &s->state, s->nq); }
    c->r[0] = 0; X_RET(1);
}
#endif
DS_OK(CDirectSoundStream_SetMixBins, 2)
void xv_hle_CDirectSoundStream_SetFrequency(xctx *c) { XD3D_COUNT("CDirectSoundStream_SetFrequency"); ds_stream *s = ds_stream_find(X_ARG(0)); if (s) { uint64_t now = ds_now_us(); uint32_t old = ds_state_rate(&s->state);
        s->state.frequency = X_ARG(1) >= 100 && X_ARG(1) <= 192000 ? X_ARG(1) : 0;
        if (s->state.end_us > now) s->state.end_us = now + (s->state.end_us - now) * old / ds_state_rate(&s->state);
        for (int i = 0; i < s->nq; ++i) if (s->q[i].report_due_us > now)
            s->q[i].report_due_us = now + (s->q[i].report_due_us - now) * old / ds_state_rate(&s->state);
        s->state.duration_us = ds_state_duration(&s->state, s->state.size);
        xk_audio_voice_set_frequency(s->voice, X_ARG(1)); } c->r[0] = 0; X_RET(2); }
void xv_hle_CDirectSoundStream_SetVolume(xctx *c) { XD3D_COUNT("CDirectSoundStream_SetVolume"); ds_stream *s = ds_stream_find(X_ARG(0)); if (s) xk_audio_voice_set_volume_db100(s->voice, (int32_t)X_ARG(1)); c->r[0] = 0; X_RET(2); }
DS_OK(CMcpxAPU_Commit3dSettings, 1) DS_OK(CMcpxStream_Flush, 0) DS_OK(CMcpxVoiceClient_Commit3dSettings_4, 1)
static void ds_report_pos(ds_buffer *b, uint32_t pplay, uint32_t pwrite)
{
    uint32_t play = 0, write = 0;
    if (b && b->size) { play = ds_buffer_pos(b); write = (play + b->bytes_per_sec / 16) % b->size; }   /* write cursor ~62 ms ahead */
    if (pplay) X_W32(pplay) = play; if (pwrite) X_W32(pwrite) = write;
}
void xv_hle_IDirectSoundBuffer_GetCurrentPosition(xctx *c) { XD3D_COUNT("IDirectSoundBuffer_GetCurrentPosition"); ds_report_pos(ds_buffer_find(X_ARG(0)), X_ARG(1), X_ARG(2)); c->r[0] = 0; X_RET(3); }
void xv_hle_CMcpxBuffer_GetCurrentPosition(xctx *c) { XD3D_COUNT("CMcpxBuffer_GetCurrentPosition"); ds_report_pos(ds_buffer_find(X_ARG(0)), X_ARG(0) ? X_ARG(1) : 0, X_ARG(2)); c->r[0] = 0; X_RET(2); }

/* ---- Bink ------------------------------------------------------------------------------------------ */
/* Movies are skipped: BinkOpen returns NULL and Halo falls through to the menu.  Decoding 640x480 Bink in
 * recompiled C is far beyond the Vita's CPU budget, and the movie code path was only ever reached once the
 * recompiler's block-order bug was fixed (before that the game skipped them by accident). */
void xv_hle_BinkOpen(xctx *c) { XD3D_COUNT("BinkOpen"); D3DLOG("BinkOpen(\"%s\", %08X) -> NULL (movies disabled)\n", xk_gstr(X_ARG(0)), X_ARG(1)); c->r[0] = 0; X_RET(2); }

#if defined(XV_GAME_DPL)
#include "xd3d_dpl.inc"
#endif
