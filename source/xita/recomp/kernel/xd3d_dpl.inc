/* xd3d_dpl.inc - Driver: Parallel Lines (retail, XDK 5849) additions to the D3D HLE layer.
 * Included at the end of xd3d.c under XV_GAME_DPL, so it shares that file's statics (vs_load, psdef_load,
 * g_dev, the resource macros).
 *
 * DPL's D3D boundary (54 functions called from game code, dpl_retail/analysis) differs from Halo CE's:
 * no fixed-function transforms; raw NV2A vertex programs (LoadVertexShaderProgram, SelectVertexShaderDirect
 * with a vertex attribute format), the "Fast" constant setters, user-pointer draws, SwitchTexture, and the
 * 5849 "...2" getters that return their result in eax. Every address below is from the retail XBE;
 * the encodings were read from the original functions (comments name them).
 *
 * Pure-CPU resource functions are not here: the profile lifts them (D3DDevice_CreateTexture2 allocates
 * through the game's own memory manager 0x1DF620, which the original must keep doing). */

#include <math.h>

/* ---- device queries -------------------------------------------------------------------------- */
/* D3DDevice_GetDisplayMode(D3DDISPLAYMODE *) 0x294D50: { Width, Height, RefreshRate, Flags, Format } */
void xv_hle_D3DDevice_GetDisplayMode(xctx *c)
{
    XD3D_COUNT("D3DDevice_GetDisplayMode");
    uint32_t m = X_ARG(0);
    if (m) {
        X_W32(m) = g_dev.width ? g_dev.width : 640;
        X_W32(m + 4) = g_dev.height ? g_dev.height : 480;
        X_W32(m + 8) = 60;
        X_W32(m + 12) = 0;
        X_W32(m + 16) = 0x1Eu;                      /* X_D3DFMT_LIN_X8R8G8B8 */
    }
    X_RET(1);
}
/* 5849 variants that return the surface in eax, with a reference (D3DDevice_GetBackBuffer2 0x2950A0,
 * D3DDevice_GetDepthStencilSurface2 0x2950F0) */
void xv_hle_D3DDevice_GetBackBuffer2(xctx *c)
{
    XD3D_EXEMPT("D3DDevice_GetBackBuffer2", 1);   /* B3: S's back-buffer reads (xd3d.c) */
    if (g_dev.backbuffer) res_ref(g_dev.backbuffer);
    c->r[0] = g_dev.backbuffer; X_RET(1);
}
void xv_hle_D3DDevice_GetDepthStencilSurface2(xctx *c)
{
    XD3D_COUNT("D3DDevice_GetDepthStencilSurface2");
    if (g_dev.depth) res_ref(g_dev.depth);
    c->r[0] = g_dev.depth; X_RET(0);
}
void xv_hle_D3DDevice_AddRef(xctx *c) { XD3D_COUNT("D3DDevice_AddRef"); c->r[0] = 2; X_RET(0); }

/* ---- display / clip state --------------------------------------------------------------------- */
void xv_hle_D3DDevice_SetGammaRamp(xctx *c) { XD3D_COUNT("D3DDevice_SetGammaRamp"); X_RET(2); }
void xv_hle_D3DDevice_SetBackBufferScale(xctx *c)
{
    XD3D_COUNT("D3DDevice_SetBackBufferScale");
    xd3d_state.bb_scale_x = f32arg(c, 0); xd3d_state.bb_scale_y = f32arg(c, 1);
    { static unsigned n; if (n++ < 4) D3DLOG("SetBackBufferScale(%.3f, %.3f)\n", (double)xd3d_state.bb_scale_x, (double)xd3d_state.bb_scale_y); }
    X_RET(2);
}
void xv_hle_D3DDevice_SetDepthClipPlanes(xctx *c)
{
    XD3D_COUNT("D3DDevice_SetDepthClipPlanes");
    xd3d_state.clip_near = f32arg(c, 0); xd3d_state.clip_far = f32arg(c, 1); xd3d_state.clip_flags = X_ARG(2);
    c->r[0] = 0; X_RET(3);
}

/* ---- resources --------------------------------------------------------------------------------- */
/* D3DVertexBuffer_Lock2(pVB, Flags) 0x29B1F0: returns Data | 0x80000000 (after an optional GPU wait,
 * which the HLE never needs: nothing is ever in flight on the guest side) */
void xv_hle_D3DVertexBuffer_Lock2(xctx *c)
{
    XD3D_COUNT("D3DVertexBuffer_Lock2");
    uint32_t vb = X_ARG(0);
    c->r[0] = vb ? (RES_DATA(vb) | 0x80000000u) : 0;
    X_RET(2);
}
/* D3DBaseTexture_GetLevelCount(pThis) 0x2930D0: Format[19:16] */
void xv_hle_D3DBaseTexture_GetLevelCount(xctx *c)
{
    XD3D_COUNT("D3DBaseTexture_GetLevelCount");
    uint32_t t = X_ARG(0);
    c->r[0] = t ? ((PC_FORMAT(t) >> 16) & 0xFu) : 0;
    X_RET(1);
}

/* D3DDevice_SwitchTexture(ecx = method header, edx = Data, [esp+4] = Format) 0x294AF0, fastcall: the fast path
 * of the game's per-stage texture cache (0x24A0C0) when only the data changes between two textures of the
 * same format. The header names NV097_SET_TEXTURE_OFFSET(stage) = 0x1B00 + 0x40 * stage. Like the hardware,
 * keep everything else (size, filtering) from the texture last bound to that stage. */
static uint32_t g_switch_hdr[4];
void xv_hle_D3DDevice_SwitchTexture(xctx *c)
{
    XD3D_COUNT("D3DDevice_SwitchTexture");
    uint32_t method = c->r[1] & 0x1FFCu, data = c->r[2], format = X_ARG(0);
    if (method >= 0x1B00u && method < 0x1C00u && ((method - 0x1B00u) & 0x3Fu) == 0) {
        unsigned stage = (method - 0x1B00u) >> 6;
        if (!g_switch_hdr[stage]) g_switch_hdr[stage] = xk_kalloc(32);
        uint32_t h = g_switch_hdr[stage], prev = xd3d_state.texture[stage];
        if (prev && prev != h) for (unsigned i = 0; i < 32; i += 4) X_W32(h + i) = X_M32(prev + i);
        if (!prev) { X_W32(h) = 1u | X_D3DCOMMON_TYPE_TEXTURE; X_W32(h + 8) = 0; X_W32(h + 16) = 0; }
        X_W32(h + 4) = data; X_W32(h + 12) = format;
        xd3d_state.texture[stage] = h;
    } else {
        static unsigned n; if (n++ < 8) D3DLOG("SwitchTexture: unexpected method header %08X\n", c->r[1]);
    }
    X_RET(1);
}

/* ---- vertex programs ------------------------------------------------------------------------- */
/* D3DDevice_LoadVertexShaderProgram(pFunction, Address) 0x298D40: pFunction is a vertex program blob,
 * { u16 type, u16 count, count x 16-byte NV2A instructions }, uploaded to program memory at Address
 * (NV097_SET_TRANSFORM_PROGRAM_LOAD). Give each blob a shader object of the layout CreateVertexShader makes
 * ({ decl 0, func, size, fnv }), so the resident-program bookkeeping (vs_load) and the renderer see one model. */
#define DPL_VS_OBJS 256
static struct { uint32_t func, obj; } g_dpl_vs[DPL_VS_OBJS];
static unsigned g_dpl_nvs;
static uint32_t dpl_vs_object(uint32_t func)
{
    for (unsigned i = 0; i < g_dpl_nvs; ++i) if (g_dpl_vs[i].func == func) return g_dpl_vs[i].obj;
    uint32_t size = 4 + 16u * X_M16(func + 2);
    uint32_t sh = xk_kalloc(64);
    X_W32(sh) = 0; X_W32(sh + 4) = func; X_W32(sh + 8) = size; X_W32(sh + 12) = fnv1a(X_G(func), size);
    if (g_dpl_nvs < DPL_VS_OBJS) { g_dpl_vs[g_dpl_nvs].func = func; g_dpl_vs[g_dpl_nvs].obj = sh; g_dpl_nvs++; }
    D3DLOG("vertex program %08X: %u instructions, fnv %08X (%u distinct)\n", func, X_M16(func + 2), X_M32(sh + 12), g_dpl_nvs);
    return sh;
}
void xv_hle_D3DDevice_LoadVertexShaderProgram(xctx *c)
{
    XD3D_COUNT("D3DDevice_LoadVertexShaderProgram");
    uint32_t func = X_ARG(0), address = X_ARG(1);
    if (func) vs_load(dpl_vs_object(func) | 1u, address);
    c->r[0] = 0; X_RET(2);
}
/* D3DDevice_SelectVertexShaderDirect(pVAF, Address) 0x298AE0: run the resident program at Address with the
 * vertex attribute format pVAF (16 x { StreamIndex, Offset, Format, TessType, TessSource, pad[2] }, 16 bytes
 * each) instead of a declaration. The renderer reads the format from xd3d_state.vaf. */
void xv_hle_D3DDevice_SelectVertexShaderDirect(xctx *c)
{
    XD3D_COUNT("D3DDevice_SelectVertexShaderDirect");
    uint32_t vaf = X_ARG(0), address = X_ARG(1);
    xd3d_state.vaf = vaf;
    xd3d_state.vs_handle = 0;
    xd3d_state.vs_addr = address + 1;
    xd3d_state.vs_program = address < XD3D_VS_SLOTS ? g_vs_program[address] : 0;
    c->r[0] = 0; X_RET(2);
}

/* SetVertexShaderConstant1Fast(ecx = Register, edx = pConstantData) 0x298B20 and NotInlineFast(ecx, edx,
 * [esp+4] = count) 0x298B70, fastcall: the register goes straight into NV097_SET_TRANSFORM_CONSTANT_LOAD,
 * so it is already the hardware slot (D3D register + 96) - the index xd3d_state.vsc uses.
 * NotInlineFast's count is in DWORDS (4 a constant): it becomes the NV097_SET_TRANSFORM_CONSTANT method's
 * count and the rep movsd's (0x298B9E..0x298BAB). Read as constants, every upload copied four times its
 * size, and the slots after it got whatever followed the game's data - pointers and counters, e.g. c[-1]
 * (the (0, 0.5, 1, 2) the vertex programs unpack normals and scale lighting with), which turned the
 * whole city's vertex colours and fog factors to 0: a black world. */
/* the renderer's rtrig.txt garbcheck=1: each upload is looked at for NaN, infinity or |v| > 1e7 and the first
 * such value logged with its source and the game's call site (the giant flat triangles near traffic) */
int xd3d_garbcheck;
/* The renderer's rtrig.txt vscdedup=0/1 (default 1): an upload row whose values (made finite, as below) are bit for bit
 * the register's is dropped - nothing written, the row not marked dirty - so the renderer's changed-rows records
 * (vscdelta) carry only real changes. The register then holds exactly what the write would have left, so nothing
 * downstream can tell. 71-76% of DPL's vertex-constant uploads re-write what the register already holds (the decomp
 * coordinator's count over 8 frames, decomp/results/d3d_calls_per_frame.txt). */
int xd3d_vsc_dedup = 1;
uint32_t xd3d_vsc_rows_same, xd3d_vsc_rows_set;   /* rows dropped / written since the renderer's last stats line */
#if XD3D_N14
/* N14 MATRICES ON RENDER THREAD (R450, the Port's half; decomp/results/n14_interface_v2_1117.md, research/
 * n14_port_review_1117/V_final.txt (b)-(d) and threads/V_answer.txt G1-G5; xd3d.h's N14 notes). With the switch on (decomp
 * dpl_matdefer, menu MATRICES ON RENDER THREAD) DrawConstants (0x26888D) leaves a mark where its 4x4 product W would go,
 * and DplEffectCommit (0x264EE0) uploads that value store by the SAME NotInlineFast call, with the pending pair
 * dpl_n14_pend = { c, slot, src, token } set around it. The handlers below match the pair (c, ecx, edx all equal) BEFORE
 * dpl_vs_constants' garbcheck and dedup, which would see the mark (V_final d8), and then:
 *   - deferring (n14_defer_now: the switch on, SEND CHANGED CONSTANTS ONLY on, DRAW MERGE off; the Vita only): the rows
 *     [slot, slot + min(dwords / 4, 4)) are TAGGED - a token copy (xd3d_state.vsc_tc: the operands' values, the FPSCR, a new
 *     serial), a sentinel in each row (n14_sentinel), the rows marked dirty. The renderer's records carry the copies
 *     (xd3d_n14_span) and the render thread evaluates them (xd3d_n14_apply). Rows from 4 up come from src + 64 as before.
 *   - else (the switch off with a late mark, vscdelta off, DRAW MERGE on, the host build): the token is EVALUATED IN PLACE -
 *     its raw W takes the mark's place in dpl_vs_constants' buffer (g_n14_splice), so the upload is today's, bit for bit
 *     (garbcheck on the raw values, made finite, the dedup, the dirty rows).
 * Tags never outlive the mode (V_final d1): a write of values over a tagged row drops its tag (n14_untag; a partial row is made
 * values first), and a draw made while the deferral is off first turns every tagged row into values (n14_draw). More than
 * XD3D_VTOK_N copies live: the oldest is made values in place, [fail] once (V_final d12). All of it runs on the thread that
 * runs the draw passes - one at a time, ordered by the hand-off joins (V_answer (a)) - as dpl_vs_constants does; the
 * evaluator (xd3d_n14_core) is pure, so the render thread runs it too. A value made in place is the same bits as the render
 * thread's: the same body under the same FPSCR (H5). */
#include "decomp/dpl_n14.h"                /* dpl_n14_pend, dpl_matdefer, DPL_N14_FPSCR_CTL, dpl_mm44, dpl_n14_finite */
static const float *g_n14_splice;          /* the in-place token upload's raw W, for dpl_vs_constants' buffer (its own thread) */
static uint32_t g_n14_splice_n;            /* its words (0: none) */
static void n14_untag(uint32_t slot, uint32_t dwords);   /* below: rows about to get values lose their tags */
#endif
static void dpl_vs_constants(uint32_t slot, uint32_t src, uint32_t dwords, uint32_t ret)
{
    if (slot >= 192) return;
    uint32_t room = (192 - slot) * 4u;
    if (dwords > room) dwords = room;
    if (!dwords) return;
    static float in[192 * 4];                  /* the game thread's own (the setters run only there) */
    x_guest_read(in, src, dwords * 4u);
#if XD3D_N14
    if (__builtin_expect(g_n14_splice_n != 0, 0)) memcpy(in, g_n14_splice, (g_n14_splice_n < dwords ? g_n14_splice_n : dwords) * 4u);   /* N14 in place: W over the mark */
#endif
    if (xd3d_garbcheck)
        for (uint32_t k = 0; k < dwords; ++k)
            if (in[k] != in[k] || in[k] > 1.0e7f || in[k] < -1.0e7f) {
                static unsigned n;
                if (n++ < 60) D3DLOG("[garbage] constant upload: slot %u.%c = %g from %08X (+%u of %u dwords), called from %08X\n",
                                     slot + k / 4u, "xyzw"[k & 3u], (double)in[k], src, k * 4u, dwords, ret);
                break;
            }
    for (uint32_t k = 0; k < dwords; ++k) if (!isfinite(in[k])) in[k] = 0.0f;   /* NV2A: 0 * inf = 0 (see xd3d.c) */
#if XD3D_N14
    if (__builtin_expect(xd3d_state.vsc_ntag != 0, 0)) n14_untag(slot, dwords);   /* N14: these rows get values (a tagged row's
                                                         * sentinel never equals a value made finite: the dedup below writes it) */
#endif
    float *d = &xd3d_state.vsc[slot][0];
    uint32_t lo = 192, hi = 0;
    for (uint32_t r = 0, k = 0; k < dwords; ++r, k += 4u) {
        uint32_t n = dwords - k < 4u ? dwords - k : 4u;
        if (xd3d_vsc_dedup && xd3d_eq_w(d + k, in + k, n)) { xd3d_vsc_rows_same++; continue; }   /* R428 B5: was !memcmp(.., n * 4u) */
        memcpy(d + k, in + k, n * 4u);
        xd3d_vsc_rows_set++;
        if (slot + r < lo) lo = slot + r;
        hi = slot + r + 1u;
    }
    if (lo >= hi) return;
    if (lo < xd3d_state.vsc_dirty_lo) xd3d_state.vsc_dirty_lo = lo;
    if (hi > xd3d_state.vsc_dirty_hi) xd3d_state.vsc_dirty_hi = hi;
}
/* For the decomp's typed callers (DplEffectCommit 0x264EE0, which issues ~99.9% of the vertex-constant uploads): 1 when
 * an upload of `dwords` dwords at guest `src` into hardware slot `slot` would change nothing - its values, made finite
 * as dpl_vs_constants makes them, are bit for bit the registers' - so the caller may skip the HLE call altogether (and
 * its own bookkeeping of it). 0 when the dedup is off (rtrig vscdedup=0), the range is not all in the register file,
 * or any value differs. Read-only: the game thread only.
 * N14: 0 for any range holding a tagged row, with no test of its own: a sentinel word's exponent is all ones, and both paths
 * compare the register with input that cannot have one (the page path maps such a word to 0 first, the other makes it
 * finite). The commit never asks for a token's upload (decomp dpl_effect_hle.c: same = !tk && ...). */
int xd3d_vsc_unchanged(uint32_t slot, uint32_t src, uint32_t dwords)
{
#if defined(XD3D_S)
    if (__builtin_expect(xs_mine(), 0)) return 0;   /* B3 (v2): inside S's window - the setter runs, and closes it */
#endif
    if (!xd3d_vsc_dedup || !dwords || slot >= 192 || dwords > (192 - slot) * 4u) return 0;
    if ((src & 0xFFFu) + dwords * 4u <= 0x1000u) {
        /* r297 (material's ask 3b): the span in one guest page - compared where it is, word by word, with the same
         * answers (a non-finite value - exponent all ones - counts as 0.0f, bits 0), instead of a copy through
         * x_guest_read. The VM profiler (r292) had this function and its memcmp at ~4.6% of the region thread. */
        const uint8_t *g = (const uint8_t *)X_G(src);
        const uint32_t *r = (const uint32_t *)(const void *)&xd3d_state.vsc[slot][0];
        for (uint32_t i = 0; i < dwords; ++i) {
            uint32_t v;
            memcpy(&v, g + i * 4u, 4);
            if ((v & 0x7F800000u) == 0x7F800000u) v = 0;
            if (v != r[i]) return 0;
        }
        xd3d_vsc_rows_same += (dwords + 3u) / 4u;
        return 1;
    }
    float in[16];
    for (uint32_t k = 0; k < dwords; k += 16u) {
        uint32_t n = dwords - k < 16u ? dwords - k : 16u;
        x_guest_read(in, src + k * 4u, n * 4u);
        for (uint32_t i = 0; i < n; ++i) if (!isfinite(in[i])) in[i] = 0.0f;
        if (!xd3d_eq_w(&xd3d_state.vsc[slot][0] + k, in, n)) return 0;   /* R428 B5: was memcmp(.., n * 4u) != 0 */
    }
    xd3d_vsc_rows_same += (dwords + 3u) / 4u;
    return 1;
}
/* ---- B (2) THE DIRECT STORE, v2 (material 11-22, decomp/results/b_store_v2_1122; for R456 or later, reviewed and applied by
 * the Port; v2 = the Port's review of v1, PORT_POSITION 318d62087229, changes 1-5). For DplEffectCommit (decomp
 * src/dpl_effect_hle.c, switch dpl_fx_vscstore, menu VSC DIRECT STORE): ONE call in place of xd3d_vsc_unchanged + the HLE
 * SetVertexShaderConstant1Fast / NotInlineFast + its dpl_vs_constants, for an upload it can make exactly as they would
 * (decomp/results/b_price_1122: a changed 1-row upload ~325 -> ~155 instructions). Returns
 *    0  UNCHANGED: every word, made finite, bit for bit the register's - nothing written; rows_same += rows, as
 *       xd3d_vsc_unchanged counts the upload it lets the commit skip;
 *    1  STORED: rows before the first differing word's row are counted as dpl_vs_constants counts equal rows (rows_same);
 *       from that row on each row is made finite (an exponent of all ones -> +0: dpl_vs_constants' !isfinite), compared
 *       with the register by its bits (xd3d_eq_w) and written whole if it differs (rows_set), and the dirty range grows by
 *       the rows written - dpl_vs_constants' rows, counts and range, in its order;
 *   -1  NOT HANDLED: nothing done, nothing of the state counted (only this block's own not-handled count); the caller makes
 *       today's calls. That is: S's window open on S's own thread (xs_mine: there the setter's XD3D_COUNT closes the window;
 *       another thread's call inside the window is handled - XD3D_COUNT's xs_check only lets it be counted), the D3D
 *       histogram / ds_check envs, rgx_note's condition (a D3D call from another thread while the region runs), the dedup
 *       off, 0 dwords, a range past c191, more than 64 dwords, a span across a page, garbcheck on, and N14: a tagged row
 *       (vsc_tok) among the upload's own rows [slot, slot + (dwords + 3) / 4) - the only rows dpl_vs_constants' n14_untag
 *       touches - the pending pair (dpl_n14_pend.c) or the splice. In each the HLE path does something this does not (a
 *       close, a count, a note, a join, a clamp, a log, a token, an untag), so it keeps that path.
 * In the handled cases the handler's XD3D_COUNT does nothing for the game (its conditions are the S / hist / rgx tests above)
 * and its X_RET is the caller's own pop of the pushes (decomp: the same path as the skip of an unchanged upload). What a
 * return of 1 leaves out besides is diagnostic only (the Port's review list, 11-22): XV_HLE_CALL's xv_cur_fn mark
 * (xv_recomp_protos.h), xv_aux_hle's unwatched[] cache (dpl_offload.c), dpl_tick_note's count (dpl_tick.c), dpl_par_hle's
 * report_once (dpl_par.c), and in checked builds one X_G policy check where today's path makes two (xv_x86rt.h).
 * how: bit 0 is informational and never read (the commit passes 1 for the NotInlineFast form); the 1-row / 4-row / other
 * split below is by dwords. Bit 1 VERIFY: PREDICT only - nothing written or counted in the state, the prediction kept for
 * xd3d_vsc_store_check(), which the commit calls after making today's calls: the rows, the dirty range and both counters
 * compared with the prediction, [fail] on a difference (the first 8 logged; later ones in the 5 s line's FAIL count).
 * The counts are running totals (never reset); xd3d_vsc_store_report() prints the deltas in the house 5 s block (xd3d.c's
 * xd3d_rgx_report, beside ds_v_report), and nothing in a period with no calls (the switch off). */
enum { XD3D_VS_STORED = 0, XD3D_VS_SAME = 3, XD3D_VS_PSTORED = 6, XD3D_VS_PSAME = 9, XD3D_VS_NOT = 12, XD3D_VS_VOK = 15,
       XD3D_VS_VFAIL, XD3D_VS_VSKIP, XD3D_VS_N };
uint32_t xd3d_vsc_store_n[XD3D_VS_N];      /* running totals: [0..2] stored 1 / 4 / other rows, [3..5] unchanged; VERIFY's
                                            * predictions [6..8] stored, [9..11] unchanged; [12..14] not handled: S / hist /
                                            * rgx, range / page / garbcheck / dedup / more than 64 dwords, N14;
                                            * [15] verify ok, [16] verify FAIL, [17] verify: the counters were reset meanwhile
                                            * (not compared). The commit's thread writes them (an rgx -1 may come from another
                                            * thread: a diagnostic count) */
static struct {
    int armed, r;                           /* a VERIFY prediction waiting for its check; its result (0 / 1) */
    uint32_t slot, rows, lo, hi, same, set; /* its rows [slot, slot + rows), the dirty range after, the counters' deltas */
    uint32_t same0, set0;                   /* the counters before */
    uint32_t v[16][4];                      /* the rows' contents after */
} g_vsp;
int xd3d_vsc_store(uint32_t slot, uint32_t src, uint32_t dwords, uint32_t how)
{
    const unsigned kind = dwords == 4u ? 0u : dwords == 16u ? 1u : 2u;   /* 1 row, 4 rows (a matrix), other */
#if defined(XD3D_S)
    if (__builtin_expect(xs_mine(), 0)) { ++xd3d_vsc_store_n[XD3D_VS_NOT + 0]; return -1; }   /* v2 (change 1): S's own thread */
#endif
    { static int hist = -1; if (hist < 0) hist = getenv("XV_D3D_HIST") != NULL || getenv("XV_DS_CHECK") != NULL;
      if (hist) { ++xd3d_vsc_store_n[XD3D_VS_NOT + 0]; return -1; } }
#if defined(__vita__)
    if (__builtin_expect(&dpl_render_rg_busy != NULL && dpl_render_rg_busy, 0) && xd3d_rg_tp && xk_host_tp() != xd3d_rg_tp) {
        ++xd3d_vsc_store_n[XD3D_VS_NOT + 0]; return -1;
    }
#endif
    if (!xd3d_vsc_dedup || !dwords || slot >= 192u || dwords > (192u - slot) * 4u || (src & 0xFFFu) + dwords * 4u > 0x1000u
        || xd3d_garbcheck || dwords > 64u) { ++xd3d_vsc_store_n[XD3D_VS_NOT + 1]; return -1; }
    const uint32_t rows = (dwords + 3u) / 4u;  /* 1..16, all in the register file (above) */
#if XD3D_N14
    if (__builtin_expect(xd3d_state.vsc_ntag != 0, 0)) {   /* v2 (change 2): only the upload's own rows, as n14_untag */
        for (uint32_t r = slot; r < slot + rows; ++r)
            if (xd3d_state.vsc_tok[r]) { ++xd3d_vsc_store_n[XD3D_VS_NOT + 2]; return -1; }
    }
    if (__atomic_load_n(&dpl_n14_pend.c, __ATOMIC_RELAXED) != NULL || g_n14_splice_n) {
        ++xd3d_vsc_store_n[XD3D_VS_NOT + 2]; return -1;
    }
#endif
    const uint8_t *const g = (const uint8_t *)X_G(src);   /* the span in one page (above), as xd3d_vsc_unchanged reads it */
    uint32_t *const reg = (uint32_t *)(void *)&xd3d_state.vsc[slot][0];
    const int pred = (how & 2u) != 0;
    uint32_t i = 0;
    for (; i < dwords; ++i) {                 /* xd3d_vsc_unchanged's compare */
        uint32_t v; memcpy(&v, g + i * 4u, 4);
        if ((v & 0x7F800000u) == 0x7F800000u) v = 0;
        if (v != reg[i]) break;
    }
    if (pred) {                               /* VERIFY: the state as it is now; the prediction below */
        g_vsp.armed = 1; g_vsp.slot = slot; g_vsp.rows = rows; g_vsp.same0 = xd3d_vsc_rows_same; g_vsp.set0 = xd3d_vsc_rows_set;
        g_vsp.lo = xd3d_state.vsc_dirty_lo; g_vsp.hi = xd3d_state.vsc_dirty_hi;
        memcpy(g_vsp.v, reg, rows * 16u);
    }
    if (i == dwords) {
        if (pred) { ++xd3d_vsc_store_n[XD3D_VS_PSAME + kind]; g_vsp.r = 0; g_vsp.same = rows; g_vsp.set = 0; return 0; }
        ++xd3d_vsc_store_n[XD3D_VS_SAME + kind];
        xd3d_vsc_rows_same += rows;
        return 0;
    }
    uint32_t k = i & ~3u, lo = 192u, hi = 0u, same = k / 4u, set = 0u;
    for (; k < dwords; k += 4u) {             /* dpl_vs_constants' rows, from the first differing one */
        const uint32_t n = dwords - k < 4u ? dwords - k : 4u, r = slot + k / 4u;
        uint32_t w[4], d = 0;
        for (uint32_t j = 0; j < n; ++j) {
            uint32_t v; memcpy(&v, g + (k + j) * 4u, 4);
            if ((v & 0x7F800000u) == 0x7F800000u) v = 0;
            w[j] = v; d |= v ^ reg[k + j];
        }
        if (!d) { ++same; continue; }
        if (pred) memcpy(&g_vsp.v[k / 4u][0], w, n * 4u); else memcpy(reg + k, w, n * 4u);
        ++set;
        if (r < lo) lo = r;
        hi = r + 1u;
    }
    if (pred) {
        ++xd3d_vsc_store_n[XD3D_VS_PSTORED + kind];
        g_vsp.r = 1; g_vsp.same = same; g_vsp.set = set;
        if (lo < hi) { if (lo < g_vsp.lo) g_vsp.lo = lo; if (hi > g_vsp.hi) g_vsp.hi = hi; }
        return 1;
    }
    ++xd3d_vsc_store_n[XD3D_VS_STORED + kind];
    xd3d_vsc_rows_same += same; xd3d_vsc_rows_set += set;
    if (lo < hi) {
        if (lo < xd3d_state.vsc_dirty_lo) xd3d_state.vsc_dirty_lo = lo;
        if (hi > xd3d_state.vsc_dirty_hi) xd3d_state.vsc_dirty_hi = hi;
    }
    return 1;
}
/* VERIFY's half: after today's calls for the upload xd3d_vsc_store(.., how | 2) predicted, the state against the prediction */
void xd3d_vsc_store_check(void)
{
    if (!g_vsp.armed) return;
    g_vsp.armed = 0;
    const int rows_ok = !memcmp(&xd3d_state.vsc[g_vsp.slot][0], g_vsp.v, g_vsp.rows * 16u);
    const int range_ok = xd3d_state.vsc_dirty_lo == g_vsp.lo && xd3d_state.vsc_dirty_hi == g_vsp.hi;
    const int reset = xd3d_vsc_rows_same < g_vsp.same0 || xd3d_vsc_rows_set < g_vsp.set0;   /* the stats line zeroed them */
    const int counts_ok = reset || (xd3d_vsc_rows_same - g_vsp.same0 == g_vsp.same && xd3d_vsc_rows_set - g_vsp.set0 == g_vsp.set);
    if (reset) ++xd3d_vsc_store_n[XD3D_VS_VSKIP];
    if (rows_ok && range_ok && counts_ok) { ++xd3d_vsc_store_n[XD3D_VS_VOK]; return; }
    ++xd3d_vsc_store_n[XD3D_VS_VFAIL];
    static unsigned told;
    if (told++ < 8)
        D3DLOG("[fail] vsc direct store VERIFY: slot %u rows %u predicted %s: rows %s, dirty %u..%u (predicted %u..%u), counts same +%u set +%u "
               "(predicted +%u +%u)%s\n", g_vsp.slot, g_vsp.rows, g_vsp.r ? "stored" : "unchanged", rows_ok ? "equal" : "DIFFER",
               xd3d_state.vsc_dirty_lo, xd3d_state.vsc_dirty_hi, g_vsp.lo, g_vsp.hi, xd3d_vsc_rows_same - g_vsp.same0,
               xd3d_vsc_rows_set - g_vsp.set0, g_vsp.same, g_vsp.set, reset ? " (counters reset)" : "");
}
/* ---- GPU-24 (gxm76, research/gpu_vscrows_1214): WHOLE ROWS FROM A C ARRAY, for Material's MA-22 (a repeated draw's parameters and commit made as one native function).
 * The rules of xd3d_vsc_store / dpl_vs_constants: a word with an exponent of all ones becomes +0, a row equal to the register's bits is dropped, else it is written whole and
 * the dirty range grows by it; rows_same / rows_set count as there. What the direct store can refuse is asked ONCE A DRAW, before the caller's first write of any kind
 * (the caller writes the effect's words too: after that there is no way back to the two calls):
 *   xd3d_vsc_rows_open(0)    1: every xd3d_vsc_rows call of this draw is taken. 0: nothing happened, the caller makes today's two calls.
 *   xd3d_vsc_rows            slot = the hardware slot (D3D register + 96), p = a host pointer (4-byte aligned), n whole rows.
 * VERIFY (nothing of the real state is touched): open(1) copies the 192 rows and the dirty range, xd3d_vsc_rows_shadow writes there, the caller makes today's two calls,
 * xd3d_vsc_rows_check compares all 192 rows and the range: 1 equal, 0 different ([fail], the first 8 logged), -1 not compared (no shadow open, or a token row since).
 * The counts are not compared: an entry named by two handles comes twice from the caller and once from the commit.
 * open says 0: S's window on its own thread; the histogram / ds_check envs; another thread than the region's while a region runs; dedup off, garbcheck on; N14: ANY tagged
 * row, a pending pair, the splice. (The direct store looks only at the upload's rows: here the rows are not known yet. With no tag the register file holds only finite
 * values - its writers are dpl_vs_constants, the direct store, SetVertexShaderConstant, n14_values and this - so a word equal to the register's is finite.)
 * THE DIRTY RANGE: written here and taken (reset to 192, 0) by the draw - xd3d_r_draw's record or the series door's se_append - on one thread. A row written before the
 * draw is in that draw's range, a row written after it in the next one's. */
enum { XD3D_VR_OPEN = 0, XD3D_VR_NPLACE, XD3D_VR_NSET, XD3D_VR_NN14, XD3D_VR_BAD, XD3D_VR_VOK, XD3D_VR_VFAIL, XD3D_VR_VSKIP, XD3D_VR_N };
uint32_t xd3d_vsc_rows_n[XD3D_VR_N];       /* running totals (statistics only): draws opened; refused: S / hist / rgx, settings, N14; rows calls outside the file;
                                            * VERIFY: equal, different, not compared */
static struct { int open; uint32_t lo, hi, v[192][4]; } g_vsr;   /* VERIFY's shadow: the opener's thread */
int xd3d_vsc_rows_open(int shadow)
{
#if defined(XD3D_S)
    if (__builtin_expect(xs_mine(), 0)) { ++xd3d_vsc_rows_n[XD3D_VR_NPLACE]; return 0; }
#endif
    { static int hist = -1; if (__builtin_expect(hist, 0)) { if (hist < 0) hist = getenv("XV_D3D_HIST") != NULL || getenv("XV_DS_CHECK") != NULL;
      if (hist) { ++xd3d_vsc_rows_n[XD3D_VR_NPLACE]; return 0; } } }
#if defined(__vita__)
    if (__builtin_expect(&dpl_render_rg_busy != NULL && dpl_render_rg_busy, 0) && xd3d_rg_tp && xk_host_tp() != xd3d_rg_tp) { ++xd3d_vsc_rows_n[XD3D_VR_NPLACE]; return 0; }
#endif
    if (__builtin_expect(!xd3d_vsc_dedup || xd3d_garbcheck, 0)) { ++xd3d_vsc_rows_n[XD3D_VR_NSET]; return 0; }
#if XD3D_N14
    if (__builtin_expect(xd3d_state.vsc_ntag != 0 || __atomic_load_n(&dpl_n14_pend.c, __ATOMIC_RELAXED) != NULL || g_n14_splice_n != 0, 0)) { ++xd3d_vsc_rows_n[XD3D_VR_NN14]; return 0; }
#endif
    ++xd3d_vsc_rows_n[XD3D_VR_OPEN];
    if (__builtin_expect(shadow, 0)) {
        if (g_vsr.open) { static unsigned told; if (told++ < 8) D3DLOG("[fail] vsc rows VERIFY: a draw was opened and never checked\n"); }
        g_vsr.open = 1; g_vsr.lo = xd3d_state.vsc_dirty_lo; g_vsr.hi = xd3d_state.vsc_dirty_hi; memcpy(g_vsr.v, xd3d_state.vsc, sizeof g_vsr.v);
    }
    return 1;
}
static __attribute__((noinline, cold)) void vsr_bad(uint32_t slot, uint32_t n)
{
    if (!n) return;                        /* no rows: nothing to do */
    if (xd3d_vsc_rows_n[XD3D_VR_BAD]++ < 8) D3DLOG("[fail] vsc rows: slot %u, %u rows are not all in the register file: not written\n", slot, n);
}
/* a row that differs and has a word that is not finite: that word becomes 0, then the register's bits decide. 1 = written */
static __attribute__((noinline, cold)) uint32_t vsr_nonfin(uint32_t *r, const uint32_t *p)
{
    uint32_t v[4], diff = 0;
    for (unsigned k = 0; k < 4; ++k) { v[k] = (p[k] << 1) >= 0xFF000000u ? 0u : p[k]; diff |= v[k] ^ r[k]; }
    if (!diff) return 0;
    memcpy(r, v, 16);
    return 1;
}
/* the rows into a file[192][4] with its dirty range; how many were written */
static inline __attribute__((always_inline)) uint32_t vsr_put(uint32_t (*file)[4], uint32_t *lo_, uint32_t *hi_, uint32_t slot, const uint32_t *p, uint32_t n)
{
    uint32_t *r = file[slot], set = 0u;
    const uint32_t end = slot + n;
    do {
        uint32_t a = p[0], b = p[1], d = p[2], e = p[3];
        __asm__("" : "+r"(a), "+r"(b), "+r"(d), "+r"(e));             /* core registers: gcc's NEON pairs cost a trip back for every test */
        if ((a ^ r[0]) | (b ^ r[1]) | (d ^ r[2]) | (e ^ r[3])) {      /* (equal to the register: finite, above) */
            if (__builtin_expect((a << 1) >= 0xFF000000u || (b << 1) >= 0xFF000000u || (d << 1) >= 0xFF000000u || (e << 1) >= 0xFF000000u, 0)) { if (!vsr_nonfin(r, p)) goto next; }
            else { r[0] = a; r[1] = b; __asm__ volatile("" ::: "memory"); r[2] = d; r[3] = e; }
            if (slot < *lo_) *lo_ = slot;
            if (slot >= *hi_) *hi_ = slot + 1u;
            ++set;
        }
    next:
        p += 4; r += 4; ++slot;
    } while (slot != end);
    return set;
}
void xd3d_vsc_rows(uint32_t slot, const uint32_t *p, uint32_t n)
{
    if (__builtin_expect(slot >= 192u || n - 1u >= 192u - slot, 0)) { vsr_bad(slot, n); return; }
    const uint32_t set = vsr_put((uint32_t (*)[4])(void *)xd3d_state.vsc, &xd3d_state.vsc_dirty_lo, &xd3d_state.vsc_dirty_hi, slot, p, n);
    xd3d_vsc_rows_set += set; xd3d_vsc_rows_same += n - set;
}
void xd3d_vsc_rows_shadow(uint32_t slot, const uint32_t *p, uint32_t n)
{
    if (slot >= 192u || n - 1u >= 192u - slot) { vsr_bad(slot, n); return; }
    if (g_vsr.open) (void)vsr_put(g_vsr.v, &g_vsr.lo, &g_vsr.hi, slot, p, n);
}
int xd3d_vsc_rows_check(void)
{
    if (!g_vsr.open) { ++xd3d_vsc_rows_n[XD3D_VR_VSKIP]; return -1; }
    g_vsr.open = 0;
#if XD3D_N14
    if (xd3d_state.vsc_ntag) { ++xd3d_vsc_rows_n[XD3D_VR_VSKIP]; return -1; }   /* today's commit left a token: a sentinel, no value to compare */
#endif
    const uint32_t lo = xd3d_state.vsc_dirty_lo, hi = xd3d_state.vsc_dirty_hi;
    if (lo == g_vsr.lo && hi == g_vsr.hi && !memcmp(g_vsr.v, xd3d_state.vsc, sizeof g_vsr.v)) { ++xd3d_vsc_rows_n[XD3D_VR_VOK]; return 1; }
    if (xd3d_vsc_rows_n[XD3D_VR_VFAIL]++ < 8) {
        uint32_t r = 0, m = 0, first = 192u;
        for (; r < 192u; ++r) if (memcmp(g_vsr.v[r], xd3d_state.vsc[r], 16)) { ++m; if (first == 192u) first = r; }
        const uint32_t k = first < 192u ? first : 0u; uint32_t w[4]; memcpy(w, xd3d_state.vsc[k], 16);
        D3DLOG("[fail] vsc rows VERIFY: %u rows differ, the first is slot %u: native %08X %08X %08X %08X, today %08X %08X %08X %08X; dirty %u..%u native, %u..%u today\n", m, first,
               g_vsr.v[k][0], g_vsr.v[k][1], g_vsr.v[k][2], g_vsr.v[k][3], w[0], w[1], w[2], w[3], g_vsr.lo, g_vsr.hi, lo, hi);
    }
    return 0;
}
/* the 5 s line, from xd3d_vsc_store_report: the period's deltas a frame; nothing when there was no call */
static void vsr_report(void)
{
    static uint32_t last[XD3D_VR_N]; static unsigned last_frame; uint32_t d[XD3D_VR_N], any = 0;
    for (unsigned j = 0; j < XD3D_VR_N; ++j) { const uint32_t v = __atomic_load_n(&xd3d_vsc_rows_n[j], __ATOMIC_RELAXED); d[j] = v - last[j]; last[j] = v; any |= d[j]; }
    const unsigned fr = g_dev.frame - last_frame; last_frame = g_dev.frame;
    if (!any) return;
    const double k = fr ? 1.0 / fr : 0.0;
    D3DLOG("%svsc rows (native parameters, MA-22), 5 s, %u frames, a frame: opened %.1f, refused: S/hist/rgx %.1f, garbcheck/dedup %.1f, N14 %.1f; verify equal %u DIFFERENT %u not compared %u%s\n",
           d[XD3D_VR_VFAIL] | d[XD3D_VR_BAD] ? "[fail] " : "", fr, d[XD3D_VR_OPEN] * k, d[XD3D_VR_NPLACE] * k, d[XD3D_VR_NSET] * k, d[XD3D_VR_NN14] * k,
           d[XD3D_VR_VOK], d[XD3D_VR_VFAIL], d[XD3D_VR_VSKIP], d[XD3D_VR_BAD] ? "; rows outside the register file" : "");
}
/* v2 (change 3): the house 5 s block's line (xd3d.c's xd3d_rgx_report calls this beside ds_v_report): the period's deltas of
 * the running totals (no reset), a frame; nothing when the period had no calls. Mode by what was counted: ON (stored /
 * unchanged), VERIFY (predicted stored / unchanged - nothing stored), both when the switch changed in the period.
 * "[fail] " first when the period has a VERIFY FAIL (past the 8 logged lines too). */
void xd3d_vsc_store_report(void)
{
    static uint32_t last[XD3D_VS_N];
    static unsigned last_frame;
    uint32_t d[XD3D_VS_N], any = 0;
    vsr_report();                          /* gxm76 */
    for (unsigned j = 0; j < XD3D_VS_N; ++j) {
        const uint32_t v = __atomic_load_n(&xd3d_vsc_store_n[j], __ATOMIC_RELAXED);
        d[j] = v - last[j]; last[j] = v; any |= d[j];
    }
    const unsigned fr = g_dev.frame - last_frame;
    last_frame = g_dev.frame;
    if (!any) return;
    const double k = fr ? 1.0 / fr : 0.0;
    const int on = (d[0] | d[1] | d[2] | d[3] | d[4] | d[5]) != 0, vf = (d[6] | d[7] | d[8] | d[9] | d[10] | d[11]) != 0;
    char line[640]; int o = snprintf(line, sizeof line, "%svsc direct store (menu VSC DIRECT STORE, dpl_fx_vscstore: %s), 5 s, %u frames, a frame:",
                                     d[XD3D_VS_VFAIL] ? "[fail] " : "", on && vf ? "1 ON and 2 VERIFY" : vf ? "2 VERIFY" : on ? "1 ON" : "no handled call", fr);
    if (on)
        o += snprintf(line + o, sizeof line - o, " stored 1-row %.1f 4-row %.1f other %.1f, unchanged 1-row %.1f 4-row %.1f other %.1f;",
                      d[0] * k, d[1] * k, d[2] * k, d[3] * k, d[4] * k, d[5] * k);
    if (vf && o < (int)sizeof line)
        o += snprintf(line + o, sizeof line - o, " predicted stored 1-row %.1f 4-row %.1f other %.1f, predicted unchanged 1-row %.1f 4-row %.1f other %.1f;",
                      d[6] * k, d[7] * k, d[8] * k, d[9] * k, d[10] * k, d[11] * k);
    if (o < (int)sizeof line)
        snprintf(line + o, sizeof line - o, " not handled %.1f (S/hist/rgx %.1f, range/page/garbcheck/dedup/>64 dwords %.1f, N14 %.1f); verify ok %u FAIL %u (counters reset %u)",
                 (d[12] + d[13] + d[14]) * k, d[12] * k, d[13] * k, d[14] * k, d[XD3D_VS_VOK], d[XD3D_VS_VFAIL], d[XD3D_VS_VSKIP]);
    D3DLOG("%s\n", line);
}
#if XD3D_N14
/* ---- N14: the token rows (the notes above dpl_vs_constants) ------------------------------------------------------------ */
#if defined(__vita__)
#include "dpl_menu.h"                      /* dpl_render_get(DPL_RS_VSC_DELTA): the renderer's live switch */
extern int dpl_draw_merge;                 /* gxm/merge.inc (dpl_render_vgl.c) */
/* R450 fix (review M1): the GPU half's capability - `int dpl_render_n14 = 1;` in dpl_render_vgl.c (GPU_HALF_SPEC section 0a),
 * defined only by a renderer whose records carry the token entries (xd3d_n14_span) and whose exec_draw evaluates them
 * (xd3d_n14_apply). Weak: without it (NULL, or 0) nothing is deferred - every token is evaluated in place (today's upload) -
 * since a tagged row in a record with no entry would reach the GPU as a NaN W row. The menu hides its row then (dpl_menu.c). */
extern int dpl_render_n14 __attribute__((weak));
#endif
uint32_t xd3d_n14_n[XD3D_N14_NCOUNT];      /* xd3d.h: counts since boot (the menu's 5 s [n14] line reads them relaxed) */
_Static_assert(XD3D_N14_NCOUNT == 11, "dpl_menu.c's [n14] 5 s line reads xd3d_n14_n[11]: change both together");   /* review N3 */
#if defined(__vita__)
static __attribute__((noinline, cold)) int n14_no_gpu(void)   /* the switch on, no GPU half: [fail] once, never defer */
{
    static int said;
    if (!said) {
        said = 1;
        D3DLOG("[fail] n14: MATRICES ON RENDER THREAD is on, but this build's renderer has no N14 half (dpl_render_n14 %s): "
               "every token is evaluated in place\n", &dpl_render_n14 ? "0" : "absent");
    }
    return 0;
}
#endif
/* defer now? Tags only while the renderer's records carry the changed rows (vscdelta) and no draw merges: the policy (merge's
 * bitwise joins and VERIFY stay exact on tags anyway: the sentinels, xd3d_vsc_values). The live switches, never the menu's
 * rows (V_final (a) 4); the menu holds its row at 0 too. The host build has no renderer: never (every token in place).
 * R450 fix (M1): and only with the GPU half in the build (dpl_render_n14 defined and nonzero). */
static int n14_defer_now(void)
{
#if defined(__vita__)
    if (!dpl_matdefer) return 0;
    if (__builtin_expect(!&dpl_render_n14 || !dpl_render_n14, 0)) return n14_no_gpu();
    return dpl_render_get(DPL_RS_VSC_DELTA) && !dpl_draw_merge;
#else
    return 0;
#endif
}
/* row r's sentinel for the copy with serial ser: 4 quiet NaNs (exponent all ones, quiet bit set) - ser's low 22 bits; its
 * high 10 bits and r; a fixed tag; r again. Distinct (ser, r) give distinct bits, so equal rows mean the same token. */
static inline void n14_sentinel(float *row, uint32_t ser, uint32_t r)
{
    const uint32_t w[4] = { 0x7FC00000u | (ser & 0x3FFFFFu), 0x7FC00000u | (ser >> 22) | (r << 10), 0xFFC00E14u, 0xFFC00000u | r };
    memcpy(row, w, sizeof w);
}
/* THE evaluator, for every place a token becomes values (the render thread's xd3d_n14_apply, the uploads in place, the rows
 * made values here): dpl_mm44 into a stack R (it writes R in place, so R must not alias the operands: H5 2d), the garbcheck
 * test on the RAW R (as dpl_vs_constants tests the raw upload; *gv its value), then dpl_n14_finite unless the caller takes the
 * raw R (the upload in place: dpl_vs_constants makes it finite itself). noinline, so the FPSCR pair in n14_eval goes around a
 * call: a "memory" clobber does not order register arithmetic (V_final d5). Exported, noclone: every caller runs this one
 * generic body, which no call site's constants can specialize - the body H5 checks (port/h5x). Returns the first garbage
 * index, -1 none. */
int xd3d_n14_core(float out[16], const float a[16], const float b[16], int finite, float *gv);
__attribute__((noinline, noclone)) int xd3d_n14_core(float out[16], const float a[16], const float b[16], int finite, float *gv)
{
    float R[16], t0[4], t1[4];
    dpl_mm44(R, t0, t1, a, b);
    int g = -1;
    for (int k = 0; k < 16; ++k) if (R[k] != R[k] || R[k] > 1.0e7f || R[k] < -1.0e7f) { g = k; break; }
    if (g >= 0 && gv) *gv = R[g];
    if (finite) dpl_n14_finite(R);
    memcpy(out, R, sizeof R);
    return g;
}
/* under the token's FPSCR control bits (the capturing thread's AHP / DN / FZ / RMode), restored right after the call */
static int n14_eval(float out[16], const float a[16], const float b[16], uint32_t fpscr, int finite, float *gv)
{
#if defined(__arm__)
    uint32_t f0;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f0) :: "memory");
    const uint32_t want = (f0 & ~DPL_N14_FPSCR_CTL) | (fpscr & DPL_N14_FPSCR_CTL);
    if (want != f0) {
        __asm__ volatile("vmsr fpscr, %0" :: "r"(want) : "memory");
        const int g = xd3d_n14_core(out, a, b, finite, gv);
        __asm__ volatile("vmsr fpscr, %0" :: "r"(f0) : "memory");
        return g;
    }
#else
    (void)fpscr;                           /* the host: its own mode (tokens there carry 0) */
#endif
    return xd3d_n14_core(out, a, b, finite, gv);
}
static void n14_garb_log(const xd3d_vtok_t *t, int k, float v, const char *where)
{
    static unsigned n;
    if (xd3d_garbcheck && n++ < 60)
        D3DLOG("[garbage] constant upload (N14 token %u, %s): slot %u.%c = %g from %08X (+%u of %u dwords), called from %08X\n",
               t->ser, where, t->row + (unsigned)k / 4u, "xyzw"[k & 3], (double)v, t->src, (unsigned)k * 4u, t->rows * 4u, t->ret);
}
static uint32_t g_n14_live;                /* copies live now (mask != 0) */
static void n14_untag_row(uint32_t r)      /* r tagged: its copy loses it (and is free once it has none) */
{
    xd3d_vtok_t *t = &xd3d_state.vsc_tc[xd3d_state.vsc_tok[r] - 1u];
    t->mask &= (uint8_t)~(1u << (r - t->row));
    if (!t->mask) g_n14_live--;
    xd3d_state.vsc_tok[r] = 0;
    xd3d_state.vsc_ntag--;
}
/* copy t's tagged rows (only: just that row, else -1 all) made values in place: evaluated, written, untagged, dirty */
static void n14_values(xd3d_vtok_t *t, int only)
{
    float R[16], gv = 0.0f;
    const int g = n14_eval(R, t->a, t->b, t->fpscr, 1, &gv);
    if (g >= 0) n14_garb_log(t, g, gv, "in place");
    for (uint32_t j = 0; j < t->rows; ++j) {
        const uint32_t r = t->row + j;
        if (!((t->mask >> j) & 1u) || (only >= 0 && r != (uint32_t)only)) continue;
        memcpy(&xd3d_state.vsc[r][0], &R[4u * j], 16);
        n14_untag_row(r);
        if (r < xd3d_state.vsc_dirty_lo) xd3d_state.vsc_dirty_lo = r;
        if (r + 1u > xd3d_state.vsc_dirty_hi) xd3d_state.vsc_dirty_hi = r + 1u;
    }
}
/* rows [slot, slot + ceil(dwords / 4)) are about to be written with values: their tags go; a partial last row (no DPL caller
 * makes one: V_final W1) is made values first, so its words the write leaves are W's */
static __attribute__((noinline)) void n14_untag(uint32_t slot, uint32_t dwords)
{
    const uint32_t full = slot + dwords / 4u, end = slot + (dwords + 3u) / 4u;
    for (uint32_t r = slot; r < end && r < 192u; ++r) {
        if (!xd3d_state.vsc_tok[r]) continue;
        if (r < full) n14_untag_row(r);
        else { n14_values(&xd3d_state.vsc_tc[xd3d_state.vsc_tok[r] - 1u], (int)r); xd3d_n14_n[XD3D_N14_PARTIAL]++; }
    }
}
/* a draw (xd3d.c's draw HLEs, before the renderer reads the registers): the deferral off now, so every tagged row becomes
 * values first - tags made before a switch went off never reach a record made after it (V_final d1) */
static __attribute__((noinline)) void n14_draw(void)
{
    if (n14_defer_now()) return;
    for (uint32_t k = 0; k < XD3D_VTOK_N; ++k)
        if (xd3d_state.vsc_tc[k].mask) { n14_values(&xd3d_state.vsc_tc[k], -1); xd3d_n14_n[XD3D_N14_FLIPS]++; }
}
/* a free copy; all XD3D_VTOK_N live: the oldest (by serial) made values in place first, [fail] once (V_final d12) */
static xd3d_vtok_t *n14_copy_new(void)
{
    xd3d_vtok_t *old = NULL;
    for (uint32_t k = 0; k < XD3D_VTOK_N; ++k) {
        xd3d_vtok_t *t = &xd3d_state.vsc_tc[k];
        if (!t->mask) return t;
        if (!old || (int32_t)(t->ser - old->ser) < 0) old = t;
    }
    if (!xd3d_n14_n[XD3D_N14_ROOM]++)
        D3DLOG("[fail] n14: more than %u token copies live: the oldest (serial %u, slot %u) made values in place\n",
               XD3D_VTOK_N, old->ser, old->row);
    n14_values(old, -1);
    return old;
}
/* R450 fix (review L1, V_answer G4 "count mismatches"): a live pending pair this call does not take. Its upload then goes as
 * values - the mark's 16 signalling NaNs made finite: W = 16 zeros - so each one is counted (XD3D_N14_PAIRMISS, the [n14] 5 s
 * line) and the first is logged. Unreachable under the one-writer rule (the commit sets the pair only around its own call:
 * decomp dpl_effect_hle.c); a count is that rule broken, or a new caller. Any thread (another context's call): atomic. */
static __attribute__((noinline, cold)) int n14_pairmiss(const xctx *c, const xctx *p, const char *why)
{
    if (!__atomic_fetch_add(&xd3d_n14_n[XD3D_N14_PAIRMISS], 1u, __ATOMIC_RELAXED))
        D3DLOG("[fail] n14: pending pair not taken (c %p slot %u src %08X): %s (the pair: c %p slot %u src %08X)\n",
               (const void *)c, c->r[1], c->r[2], why, (const void *)p, dpl_n14_pend.slot, dpl_n14_pend.src);
    return 0;
}
/* the handlers' token branch (a pending pair is live: p, its context, loaded once by XD3D_N14_TOKEN): 1 the upload is done,
 * 0 not the pair's call - another context's, or slot / src / token differ (counted: n14_pairmiss) - and the caller uploads
 * as before */
static __attribute__((noinline)) int n14_token_upload(const xctx *p, xctx *c, uint32_t dwords, uint32_t ret)
{
    if (p != c) return n14_pairmiss(c, p, "the pair is another context's (two threads in the constant setters at once)");
    const uint32_t slot = c->r[1], src = c->r[2];
    const dpl_n14_tok *tk = dpl_n14_pend.tok;
    if (dpl_n14_pend.slot != slot || dpl_n14_pend.src != src || !tk)
        return n14_pairmiss(c, p, !tk ? "the pair has no token" : "slot or src differ from the pair's");
    if (slot >= 192u) return 0;            /* (dpl_vs_constants uploads nothing either: the same as OFF, not counted) */
    const uint32_t room = (192u - slot) * 4u, dw = dwords > room ? room : dwords;
    const uint32_t rows = dw / 4u > 4u ? 4u : dw / 4u;
    if (!rows) return n14_pairmiss(c, p, "no whole row in the register file");   /* (no caller: the commit's n >= 4) */
    xd3d_n14_n[XD3D_N14_TOKENS]++;
    if (!n14_defer_now()) {                /* in place: today's upload, W's raw bits where the mark is */
        if (xd3d_state.vsc_ntag) n14_draw();
        float R[16];
        (void)n14_eval(R, tk->a, tk->b, tk->fpscr, 0, NULL);
        g_n14_splice = R; g_n14_splice_n = rows * 4u;
        dpl_vs_constants(slot, src, dwords, ret);
        g_n14_splice = NULL; g_n14_splice_n = 0;
        xd3d_n14_n[XD3D_N14_INPLACE]++;
        return 1;
    }
    if (xd3d_state.vsc_ntag) n14_untag(slot, rows * 4u);   /* these rows' tags (the last draw's tokens) go first */
    xd3d_vtok_t *t = n14_copy_new();
    const uint32_t k = (uint32_t)(t - xd3d_state.vsc_tc);
    if (!++xd3d_state.vsc_tok_ser) xd3d_state.vsc_tok_ser = 1u;
    t->row = (uint16_t)slot; t->rows = (uint8_t)rows; t->mask = (uint8_t)((1u << rows) - 1u);
    t->fpscr = tk->fpscr & DPL_N14_FPSCR_CTL; t->ser = xd3d_state.vsc_tok_ser; t->src = src; t->ret = ret;
    t->pad[0] = t->pad[1] = t->pad[2] = 0;
    memcpy(t->a, tk->a, sizeof t->a); memcpy(t->b, tk->b, sizeof t->b);
    for (uint32_t j = 0; j < rows; ++j) {
        n14_sentinel(&xd3d_state.vsc[slot + j][0], t->ser, slot + j);
        xd3d_state.vsc_tok[slot + j] = (uint8_t)(k + 1u);
    }
    xd3d_state.vsc_ntag += rows;
    xd3d_vsc_rows_set += rows;
    if (slot < xd3d_state.vsc_dirty_lo) xd3d_state.vsc_dirty_lo = slot;
    if (slot + rows > xd3d_state.vsc_dirty_hi) xd3d_state.vsc_dirty_hi = slot + rows;
    xd3d_n14_n[XD3D_N14_TAGGED]++;
    if (++g_n14_live > xd3d_n14_n[XD3D_N14_LIVE_MAX]) xd3d_n14_n[XD3D_N14_LIVE_MAX] = g_n14_live;
    if (dw > rows * 4u) dpl_vs_constants(slot + rows, src + rows * 16u, dw - rows * 4u, ret);   /* rows from 4 up: values */
    return 1;
}
unsigned xd3d_n14_span(unsigned lo, unsigned n, xd3d_vtok_t *out, unsigned max)
{
    if (!xd3d_state.vsc_ntag || !n || lo >= 192u) return 0;
    if (n > 192u - lo) n = 192u - lo;
    unsigned c = 0;
    for (uint32_t k = 0; k < XD3D_VTOK_N; ++k) {
        const xd3d_vtok_t *t = &xd3d_state.vsc_tc[k];
        if (!t->mask) continue;
        uint8_t m = 0;
        for (uint32_t j = 0; j < t->rows; ++j)
            if (((t->mask >> j) & 1u) && t->row + j >= lo && t->row + j < lo + n) m |= (uint8_t)(1u << j);
        if (!m) continue;
        if (out && c < max) { out[c] = *t; out[c].mask = m; }
        ++c;
    }
    return c;
}
unsigned xd3d_n14_apply(float *rows, unsigned lo, unsigned n, const xd3d_vtok_t *e, unsigned ne)
{
    unsigned w = 0;
#if defined(__arm__)
    if (ne) {                              /* the counts per token mode: the tokens that switched this thread's FPSCR, its bits */
        uint32_t f;
        __asm__ volatile("vmrs %0, fpscr" : "=r"(f));
        unsigned sw = 0;
        for (unsigned i = 0; i < ne; ++i) sw += ((f ^ e[i].fpscr) & DPL_N14_FPSCR_CTL) != 0u;
        if (sw) __atomic_add_fetch(&xd3d_n14_n[XD3D_N14_SWITCHED], sw, __ATOMIC_RELAXED);
        __atomic_store_n(&xd3d_n14_n[XD3D_N14_APPLY_FPSCR], f & DPL_N14_FPSCR_CTL, __ATOMIC_RELAXED);
    }
#endif
    for (unsigned i = 0; i < ne; ++i) {
        float R[16], gv = 0.0f;
        const int g = n14_eval(R, e[i].a, e[i].b, e[i].fpscr, 1, &gv);
        if (g >= 0) n14_garb_log(&e[i], g, gv, "render thread");
        for (uint32_t j = 0; j < e[i].rows; ++j) {
            const uint32_t r = e[i].row + j;
            if (!((e[i].mask >> j) & 1u) || r < lo || r >= lo + n) continue;
            memcpy(rows + (r - lo) * 4u, &R[4u * j], 16);
            ++w;
        }
    }
    if (ne) __atomic_add_fetch(&xd3d_n14_n[XD3D_N14_EVALS], ne, __ATOMIC_RELAXED);
    return w;
}
void xd3d_vsc_values(float *out, unsigned lo, unsigned n)
{
    if (lo >= 192u) return;
    if (n > 192u - lo) n = 192u - lo;
    memcpy(out, &xd3d_state.vsc[lo][0], (size_t)n * 16u);
    if (!xd3d_state.vsc_ntag) return;
    for (uint32_t k = 0; k < XD3D_VTOK_N; ++k) {
        const xd3d_vtok_t *t = &xd3d_state.vsc_tc[k];
        if (!t->mask || t->row >= lo + n || t->row + t->rows <= lo) continue;
        float R[16], gv = 0.0f;
        const int g = n14_eval(R, t->a, t->b, t->fpscr, 1, &gv);
        if (g >= 0) n14_garb_log(t, g, gv, "values");
        for (uint32_t j = 0; j < t->rows; ++j) {
            const uint32_t r = t->row + j;
            if (((t->mask >> j) & 1u) && r >= lo && r < lo + n) memcpy(out + (r - lo) * 4u, &R[4u * j], 16);
        }
    }
}
/* the handlers' test: is a pending pair live (one relaxed load; OFF and every call outside a token's window: this load, a
 * compare with 0 and a branch)? Then n14_token_upload: this call's context takes it, any other is counted (R450 fix L1). The
 * pair's c is loaded once, so a pair cleared meanwhile is never miscounted. */
#define XD3D_N14_TOKEN(c, dw) __extension__ ({ const xctx *const n14p_ = __atomic_load_n(&dpl_n14_pend.c, __ATOMIC_RELAXED); \
    __builtin_expect(n14p_ != NULL, 0) && n14_token_upload(n14p_, (c), (dw), X_M32((c)->r[4])); })
#else
#define XD3D_N14_TOKEN(c, dw) 0
#endif
void xv_hle_D3DDevice_SetVertexShaderConstant1Fast(xctx *c)
{ XD3D_COUNT("D3DDevice_SetVertexShaderConstant1Fast"); if (!XD3D_N14_TOKEN(c, 4u)) dpl_vs_constants(c->r[1], c->r[2], 4, X_M32(c->r[4])); X_RET(0); }
void xv_hle_D3DDevice_SetVertexShaderConstantNotInlineFast(xctx *c)
{ XD3D_COUNT("D3DDevice_SetVertexShaderConstantNotInlineFast"); if (!XD3D_N14_TOKEN(c, X_ARG(0))) dpl_vs_constants(c->r[1], c->r[2], X_ARG(0), X_M32(c->r[4])); X_RET(1); }

/* ---- pixel shaders ----------------------------------------------------------------------------- */
/* D3DDevice_SetPixelShader(Handle) 0x2A0480: the definition is at [Handle + 8]; D3D mirrors its first 0x39
 * dwords into the render-state array (D3DRS_PSALPHAINPUTS0..) and pushes it. Handle 0 = the fixed-function
 * combiners D3D derives from the texture stage states. */
static uint32_t g_ps_handle;
void xv_hle_D3DDevice_SetPixelShader(xctx *c)
{
    XD3D_COUNT("D3DDevice_SetPixelShader");
    uint32_t h = X_ARG(0);
    g_ps_handle = h;
    uint32_t def = h ? X_M32(h + 8) : 0;
    xd3d_state.ps_def = def;
    if (def) {
        psdef_load(def);
        for (unsigned i = 0; i < 0x39; ++i) X_W32(D3D_G_RENDERSTATE + i * 4) = X_M32(def + i * 4);
    } else {
        memset(xd3d_state.ps_shadow, 0, sizeof xd3d_state.ps_shadow); xd3d_state.ps_dirty = 1;
        static unsigned n; if (n++ < 4) D3DLOG("SetPixelShader(0): fixed-function combiners\n");
    }
    c->r[0] = 0; X_RET(1);
}
/* D3DDevice_SetPixelShaderConstant(Register, pConstantData, ConstantCount) 0x2A0680: each float4 becomes a
 * D3DCOLOR (clamped to [0,1], x255) and goes to every stage whose PSC0Mapping (def+0xE4) / PSC1Mapping
 * (def+0xE8) nibble names that register (C0/C1 factors 0xA60/0xA80 + 4*stage), and to the final combiner
 * constants named by PSFinalCombinerConstants (def+0xEC). */
static uint32_t ps_color(const float *f)
{
    uint32_t v[4];
    for (int k = 0; k < 4; ++k) { float x = f[k] != f[k] ? 0.0f : f[k] < 0 ? 0 : f[k] > 1 ? 1 : f[k]; v[k] = (uint32_t)(x * 255.0f + 0.5f); }
    return (v[3] << 24) | (v[0] << 16) | (v[1] << 8) | v[2];
}
void xv_hle_D3DDevice_SetPixelShaderConstant(xctx *c)
{
    XD3D_COUNT("D3DDevice_SetPixelShaderConstant");
    uint32_t reg = X_ARG(0), src = X_ARG(1), n = X_ARG(2);
    /* the definition in use, however it was selected: DPL's materials use SetPixelShaderProgram(def), which
     * sets no handle - reading the handle's def found none, every constant went nowhere, and the city's
     * lightmap shaders (c3 -> stage 0 C0, c1 -> stage 1 C0) got 0: a black city */
    uint32_t def = xd3d_state.ps_def ? xd3d_state.ps_def : g_ps_handle ? X_M32(g_ps_handle + 8) : 0;
    uint32_t m0 = def ? X_M32(def + 0xE4) : 0, m1 = def ? X_M32(def + 0xE8) : 0, fc = def ? X_M32(def + 0xEC) : 0;
    { static unsigned k; if (k++ < 24) { float f[4]; memcpy(f, X_G(src), 16);
        D3DLOG("SetPixelShaderConstant(c%u, n %u: %.3f %.3f %.3f %.3f) def %08X maps %08X %08X %08X, from %08X\n", reg, n,
               f[0], f[1], f[2], f[3], def, m0, m1, fc, X_M32(c->r[4])); } }
    for (uint32_t k = reg; k < reg + n && k < 16; ++k) {
        float f[4]; memcpy(f, X_G(src + (k - reg) * 16u), 16);
        uint32_t col = ps_color(f);
        for (unsigned i = 0; i < 8; ++i) {
            if (((m0 >> (4 * i)) & 0xF) == k && xd3d_state.ps_shadow[0x28 / 4 + i] != col) { xd3d_state.ps_shadow[0x28 / 4 + i] = col; xd3d_state.ps_dirty = 1; }
            if (((m1 >> (4 * i)) & 0xF) == k && xd3d_state.ps_shadow[0x48 / 4 + i] != col) { xd3d_state.ps_shadow[0x48 / 4 + i] = col; xd3d_state.ps_dirty = 1; }
        }
        if ((fc & 0xF) == k && xd3d_state.ps_shadow[0xAC / 4] != col) { xd3d_state.ps_shadow[0xAC / 4] = col; xd3d_state.ps_dirty = 1; }   /* r287: dirty only on a change */
        if (((fc >> 4) & 0xF) == k && xd3d_state.ps_shadow[0xB0 / 4] != col) { xd3d_state.ps_shadow[0xB0 / 4] = col; xd3d_state.ps_dirty = 1; }
    }
    c->r[0] = 0; X_RET(3);
}
/* r286, for the decomp's typed callers (material's region work, results/r2_region_findings.txt), like xd3d_vsc_unchanged:
 * 1 when the setter call would change nothing, so the caller may skip it - leaving eax 0 and esp as the stdcall would.
 * Read-only, on the thread that owns the setter (the game thread, or the region thread inside a region).
 * SetTexture keeps the binding in the host's xd3d_state only (no reference counts, no guest writes): a texture already
 * bound to the stage is the same call. */
int xd3d_tex_unchanged(uint32_t stage, uint32_t tex)
{
#if defined(XD3D_S)
    if (__builtin_expect(xs_mine(), 0)) return 0;   /* B3 (v2): inside S's window - the setter runs, and closes it */
#endif
    return xd3d_state.texture[stage & 3] == tex;
}
/* SetPixelShaderConstant: the HLE's own computation through the CURRENT definition's constant maps (a register the
 * definition does not map is dropped by the call anyway); 1 when no mapped shadow slot would change */
int xd3d_psc_unchanged(uint32_t reg, uint32_t src, uint32_t count)
{
#if defined(XD3D_S)
    if (__builtin_expect(xs_mine(), 0)) return 0;   /* B3 (v2): inside S's window - the setter runs, and closes it */
#endif
    uint32_t def = xd3d_state.ps_def ? xd3d_state.ps_def : g_ps_handle ? X_M32(g_ps_handle + 8) : 0;
    uint32_t m0 = def ? X_M32(def + 0xE4) : 0, m1 = def ? X_M32(def + 0xE8) : 0, fc = def ? X_M32(def + 0xEC) : 0;
    for (uint32_t k = reg; k < reg + count && k < 16; ++k) {
        float f[4]; memcpy(f, X_G(src + (k - reg) * 16u), 16);
        const uint32_t col = ps_color(f);
        for (unsigned i = 0; i < 8; ++i) {
            if (((m0 >> (4 * i)) & 0xF) == k && xd3d_state.ps_shadow[0x28 / 4 + i] != col) return 0;
            if (((m1 >> (4 * i)) & 0xF) == k && xd3d_state.ps_shadow[0x48 / 4 + i] != col) return 0;
        }
        if ((fc & 0xF) == k && xd3d_state.ps_shadow[0xAC / 4] != col) return 0;
        if (((fc >> 4) & 0xF) == k && xd3d_state.ps_shadow[0xB0 / 4] != col) return 0;
    }
    return 1;
}
/* SetIndices: the binding and the one guest write it makes, D3D's index-data global (ib's data pointer, or 0) */
int xd3d_indices_unchanged(uint32_t ib, uint32_t base)
{
    return xd3d_state.indices == ib && xd3d_state.index_base == base &&
           X_M32(D3D_G_INDEXDATA) == (ib ? X_M32(ib + 4) : 0u);
}

/* ---- a draw that goes straight into the open series (gxm75, research/gpu_door_1214) --------------------------- */
/* DrawIndexedVertices(prim, count, data) for a caller that knows the state to be the last draw's: the renderer's xd3d_r_member
 * (dpl/gxm/series.inc). 1: drawn, and counted as that HLE counts it. 0: nothing happened, the caller calls the HLE. The HLE's other
 * work is the series' first draw's: g_vp_rows (once a frame) was taken then or earlier, and a tagged row (XD3D_N14_DRAW) refuses.
 * Not counted: xd3d_count's call count */
int xd3d_r_member(uint32_t prim, uint32_t data, uint32_t count) __attribute__((weak));   /* as xd3d_r_draw: a build without the renderer */
int xd3d_r_member(uint32_t prim, uint32_t data, uint32_t count) { (void)prim; (void)data; (void)count; return 0; }
int xd3d_draw_member(uint32_t prim, uint32_t data, uint32_t count)
{
    if (xd3d_hist_active() || !xd3d_r_member(prim, data, count)) return 0;
    g_dev.draws++; g_dev.draws_total++;
    return 1;
}

/* ---- user-pointer draws ------------------------------------------------------------------------ */
/* DrawVerticesUP(PrimitiveType, VertexCount, pVertexStreamZeroData, Stride) 0x29EF20 and
 * DrawIndexedVerticesUP(PrimitiveType, VertexCount, pIndexData, pVertexStreamZeroData, Stride) 0x29F090:
 * stream 0 is a guest *virtual* pointer for the one draw. The renderer sees a scratch vertex buffer header
 * and xd3d_state.up_draw = 1 (its Data is then a virtual address, not a physical one). */
static uint32_t g_up_vb;
static void dpl_up_draw(xctx *c, int indexed, uint32_t prim, uint32_t count, uint32_t indices, uint32_t data, uint32_t stride)
{
    if (!g_up_vb) g_up_vb = xk_kalloc(16);
    X_W32(g_up_vb) = 1u | X_D3DCOMMON_TYPE_VERTEXBUFFER; X_W32(g_up_vb + 4) = data; X_W32(g_up_vb + 8) = 0;
    uint32_t vb0 = xd3d_state.stream_vb[0], st0 = xd3d_state.stream_stride[0];
    xd3d_state.stream_vb[0] = g_up_vb; xd3d_state.stream_stride[0] = stride; xd3d_state.up_draw = 1;
    g_dev.draws++; g_dev.draws_total++;
    XD3D_N14_DRAW();                                         /* N14: the deferral off, tagged rows become values first */
    XD3D_DRAW_TIMED(if (!xd3d_drop_rt()) xd3d_r_draw(c, indexed, prim, count, indexed ? indices : 0));   /* r413: D3D DRAW NO CLOCK */
    xd3d_state.stream_vb[0] = vb0; xd3d_state.stream_stride[0] = st0; xd3d_state.up_draw = 0;
}
void xv_hle_D3DDevice_DrawVerticesUP(xctx *c)
{ XD3D_COUNT("D3DDevice_DrawVerticesUP"); dpl_up_draw(c, 0, X_ARG(0), X_ARG(1), 0, X_ARG(2), X_ARG(3)); c->r[0] = 0; X_RET(4); }
void xv_hle_D3DDevice_DrawIndexedVerticesUP(xctx *c)
{ XD3D_COUNT("D3DDevice_DrawIndexedVerticesUP"); dpl_up_draw(c, 1, X_ARG(0), X_ARG(1), X_ARG(2), X_ARG(3), X_ARG(4)); c->r[0] = 0; X_RET(5); }

/* ---- push-buffer space ---------------------------------------------------------------------- */
/* D3DDevice_MakeSpace 0x2947D0 is only called inside D3D (from the library functions the HLE replaces, and
 * from internal ones the recompiler lifted because data tables point at them). If it is ever reached, a
 * lifted D3D function is about to write NV2A methods through the returned pointer: say so, and hand out a
 * scratch buffer so those writes land nowhere that matters (nothing consumes them). */
void xv_hle_D3DDevice_MakeSpace(xctx *c)
{
    XD3D_COUNT("D3DDevice_MakeSpace");
    static uint32_t scratch; if (!scratch) scratch = xk_kalloc(0x10000);
    static unsigned n; if (n++ < 8) D3DLOG("MakeSpace called from %08X: a lifted D3D function is writing the push buffer (discarded)\n", X_M32(c->r[4]));
    c->r[0] = scratch; X_RET(0);
}

/* ---- DirectSound calls DPL makes that Halo never did ------------------------------------------ */
/* XAudioCreatePcmFormat(nChannels, nSamplesPerSec, wBitsPerSample, pwfx): fills a PCM WAVEFORMATEX. The
 * generated stub did nothing, so the music stream (0x001CFA6F, from the WMA file header) was created with
 * whatever was on the stack as its format - no music, and packets "played" at once. The failure watch's
 * first stub report. */
void xv_hle_XAudioCreatePcmFormat(xctx *c)
{
    uint32_t ch = X_ARG(0) & 0xFFFF, rate = X_ARG(1), bits = X_ARG(2) & 0xFFFF, w = X_ARG(3);
    if (w) {
        uint32_t align = ch * bits / 8;
        X_W16(w) = 1;                                    /* WAVE_FORMAT_PCM */
        X_W16(w + 2) = (uint16_t)ch;
        X_W32(w + 4) = rate;
        X_W32(w + 8) = rate * align;                     /* nAvgBytesPerSec */
        X_W16(w + 12) = (uint16_t)align;                 /* nBlockAlign */
        X_W16(w + 14) = (uint16_t)bits;
        X_W16(w + 16) = 0;                               /* cbSize */
    }
    { static unsigned n; if (n++ < 4) D3DLOG("XAudioCreatePcmFormat(%u ch, %u Hz, %u bits) -> %08X\n", ch, rate, bits, w); }
    c->r[0] = 0; X_RET(4);
}
/* DirectSoundCreateStream(pdssd, ppStream) 0x2AB42B: the global form of IDirectSound_CreateSoundStream.
 * The generated stub returned S_OK and no stream, so the streams the mission loader keeps at 0x375624 (two,
 * by the index at 0x37562C) stayed null and its first Process (vtbl+0x10, 0x1CF157) called 0xFFFFFFFF. */
void xv_hle_DirectSoundCreateStream(xctx *c)
{
    XD3D_COUNT("DirectSoundCreateStream");
    uint32_t s = ds_stream_obj(X_ARG(0));
    if (X_ARG(1)) X_W32(X_ARG(1)) = s;
    { static unsigned n; if (n++ < 8) D3DLOG("DirectSoundCreateStream(%08X) -> %08X\n", X_ARG(0), s); }
    c->r[0] = s ? 0 : 0x8007000Eu;                       /* E_OUTOFMEMORY */
    X_RET(2);
}

/* IDirectSoundStream_FlushEx(pStream, REFERENCE_TIME rtTimeStamp, dwFlags) 0x2A999B and
 * IDirectSoundBuffer_StopEx(pBuffer, REFERENCE_TIME rtTimeStamp, dwFlags) 0x2A98A9 pop 16 bytes (the
 * timestamp is 64-bit); the generated stubs popped 12, leaving the caller's stack 4 bytes off on every call.
 * Both act at once (a timestamp is a scheduled time; 0 is now): FlushEx as Flush, StopEx as Stop - the
 * DSBSTOPEX_ENVELOPE release is not modelled. */
static void dpl_stream_flush(xctx *c, uint32_t obj)
{
    ds_stream *s = ds_stream_find(obj);
    if (!s) return;
    if (s->voice >= 0) xk_audio_stream_flush(s->voice);
    ds_state_stop(&s->state, ds_now_us());
    int n = s->nq; ds_pkt q[DS_MAX_PKTS]; memcpy(q, s->q, sizeof q); s->nq = 0; s->tail_us = 0;
    for (int i = 0; i < n; ++i) {
        if (q[i].status_ptr) X_W32(q[i].status_ptr) = DS_PKT_FLUSHED;                        /* XMEDIAPACKET_STATUS_FLUSHED */
        if (s->callback) { X_PUSH32(DS_PKT_FLUSHED); X_PUSH32(q[i].context); X_PUSH32(s->cb_context); X_PUSH32(0xDEAD0011u); xv_call(c, s->callback); }
    }
}
void xv_hle_IDirectSoundStream_FlushEx(xctx *c)
{ XD3D_COUNT("IDirectSoundStream_FlushEx"); dpl_stream_flush(c, X_ARG(0)); c->r[0] = 0; X_RET(4); }
void xv_hle_IDirectSoundBuffer_StopEx(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_StopEx");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    if (b) {
        b->base_pos = ds_buffer_pos(b);
        b->playing = 0;
        xk_audio_voice_stop(b->voice);
        ds_state_stop(&b->state, ds_now_us());
    }
    c->r[0] = 0; X_RET(4);
}

/* IDirectSoundBuffer_Pause(pBuffer, dwPause) 0x2A98CD and IDirectSoundStream_Pause(pStream, dwPause)
 * 0x2A9996: DSBPAUSE_RESUME 0, DSBPAUSE_PAUSE 1, DSBPAUSE_SYNCHPAUSE 2 (pause until a synchronized play). */
void xv_hle_IDirectSoundBuffer_Pause(xctx *c)
{
    XD3D_COUNT("IDirectSoundBuffer_Pause");
    ds_buffer *b = ds_buffer_find(X_ARG(0));
    uint64_t now = ds_now_us();
    if (b && X_ARG(1) != 0 && b->playing) {
        b->base_pos = ds_buffer_pos(b);
        b->playing = 0;
        xk_audio_voice_stop(b->voice);
        ds_state_stop(&b->state, now);
    } else if (b && X_ARG(1) == 0 && !b->playing) {
        b->start_us = now;
        b->playing = 1;
        xk_audio_voice_set_pos(b->voice, b->base_pos);
        xk_audio_voice_play(b->voice, b->looping);
        ds_state_play(&b->state, now, b->looping);
    }
    c->r[0] = 0; X_RET(2);
}
void xv_hle_IDirectSoundStream_Pause(xctx *c)
{
    XD3D_COUNT("IDirectSoundStream_Pause");
    ds_stream *s = ds_stream_find(X_ARG(0));
    { static unsigned n; if (n++ < 40) D3DLOG("IDirectSoundStream_Pause(%08X, %u) from %08X\n", X_ARG(0), X_ARG(1), X_M32(c->r[4])); }
    if (s && s->voice >= 0) {
        if (X_ARG(1) != 0) xk_audio_voice_stop(s->voice);
        else xk_audio_voice_play(s->voice, 0);
    }
    /* R443 (port, 11-15): FIXED DT: ON, a paused stream is held on V too (its packets do not complete while paused; at the
     * resume the queue's due times move on by the pause), as the mixer's stop above holds them when OFF */
    if (s && X_ARG(1) != 0) { if (!s->v_paused && DS_FIXDT()) { s->v_pause_at = ds_now_us(); s->v_paused = 1; } }
    else if (s && s->v_paused) {
        if (DS_FIXDT()) {
            const int locked = ds_lock();
            const uint64_t d = ds_now_us() - s->v_pause_at;
            for (int i = 0; i < s->nq; ++i) { s->q[i].due_us += d; if (s->q[i].report_due_us) s->q[i].report_due_us += d; }
            if (s->tail_us) s->tail_us += d;
            ds_unlock(locked);
        }
        s->v_paused = 0;
    }
    c->r[0] = 0; X_RET(2);
}
/* Stream completions while a thread spins. On the Xbox a stream's packet-completion callback runs from
 * DirectSound's DPC, interrupting whatever thread is running. Xita completes packets only inside Process and
 * DirectSoundDoWork, so DPL's level loader - which submits its stream packets and then spins until the
 * callback (0x1CF170) has counted them at 0x375610 - waited forever ("preempt #N" at one esp). Here every
 * cooperative preempt of a guest thread delivers the packets the mixer has finished, like that DPC: the
 * interrupted code's whole context is saved and restored around the callback (it is mid-function, so no
 * register is free), and a callback that is itself preempted does not re-enter. */
/* R443 (port, 11-15): FIXED DT: ON, a preempt delivers nothing by itself (where a preempt lands would pick the point): the
 * guest's own DirectSound calls complete packets on V (ds_stream_pump). THE BACKSTOP, for the wait above: a guest spin with no
 * DirectSound call and no QPC call leaves V standing, so no packet ever comes due. Core 0's preempts are counted while an
 * unpaused stream has a packet queued, due or not; a pump (Process, GetStatus, DoWork) zeroes the count. At DS_V_BACKSTOP
 * (256) the due-or-oldest packet of each such stream completes here, as the OFF preempt delivers (the interrupted context
 * saved and restored, its preempt budget kept, no re-entry), with a [fail] line (the first 8; then a count in the renderer's
 * 5 s block, ds_v_report), and the count starts again. A preempt comes every 20000 back-edges, so the point repeats run to
 * run; a frame's DoWork zeroes the count, so steady play never gets there. */
static unsigned g_ds_v_backstops;                 /* the backstop's fires in all (core 0 writes; the 5 s block reads) */
static uint32_t g_ds_v_last_obj;                  /* the last fire's first stream (for the 5 s line) */
static void dpl_ds_preempt_v(xctx *c)
{
    static int busy;                              /* the backstop's callbacks are preempted too: no re-entry */
    if (busy || xk_on_aux()) return;
    int queued = 0;
    for (int i = 0; i < DS_MAX_STREAMS && !queued; ++i)
        queued = g_ds_streams[i].obj && g_ds_streams[i].nq && !g_ds_streams[i].v_paused;
    if (!queued || ++g_ds_v_idle < DS_V_BACKSTOP) return;
    busy = 1;
    const uint32_t esp = c->r[4];
    g_ds_v_fn = g_ds_v_early = 0; g_ds_v_fobj = 0;
    g_ds_v_force = 1;
    xctx saved = *c;
    ds_pump_all(c);
    int32_t budget = c->preempt;
    *c = saved;
    c->preempt = budget;
    g_ds_v_force = 0;
    g_ds_v_idle = 0;
    const unsigned n = g_ds_v_backstops + 1u;
    g_ds_v_last_obj = g_ds_v_fobj;
    __atomic_store_n(&g_ds_v_backstops, n, __ATOMIC_RELAXED);
    if (n <= 8) {
        if (g_ds_v_fn) xk_os_log("[fixdt] [audio] [fail] backstop: %d preempts with no DirectSound call, packet delivered (%u packet(s), %u before their time on V; stream %08X; thread %d, esp %08X; fire %u)\n",
                                 DS_V_BACKSTOP, g_ds_v_fn, g_ds_v_early, g_ds_v_fobj, xk_cur ? xk_cur->id : -1, esp, n);
        else xk_os_log("[fixdt] [audio] [fail] backstop: %d preempts with no DirectSound call, no packet delivered (the queued ones are the tick thread's to complete; thread %d, esp %08X; fire %u)\n",
                       DS_V_BACKSTOP, xk_cur ? xk_cur->id : -1, esp, n);
    }
    busy = 0;
}
/* the renderer's 5 s block (xd3d_rgx_report, from dpl_offload_report): the fires past the first 8; nothing when there are none */
static void ds_v_report(void)
{
    static unsigned last;
    const unsigned n = __atomic_load_n(&g_ds_v_backstops, __ATOMIC_RELAXED);
    if (n <= 8 || n == last) { last = n; return; }
    xk_os_log("[fixdt] [audio] [fail] backstop: %u more in 5 s (%u in all), the last at stream %08X: %d preempts with no DirectSound call each\n",
              n - (last > 8 ? last : 8u), n, g_ds_v_last_obj, DS_V_BACKSTOP);
    last = n;
}
static void dpl_ds_preempt(xctx *c)
{
    if (__builtin_expect(DS_FIXDT(), 0)) { dpl_ds_preempt_v(c); return; }   /* R443 (port, 11-15): FIXED DT: the backstop, above */
    static int busy[2];                           /* per host thread: core 0's fibers, the tick thread (xk_on_aux) */
    const int aux = xk_on_aux();
    if (busy[aux]) return;
    int queued = 0;
    for (int i = 0; i < DS_MAX_STREAMS; ++i) if (g_ds_streams[i].obj && g_ds_streams[i].nq) { queued = 1; break; }
    if (!queued) return;
    busy[aux] = 1;
    xctx saved = *c;
    ds_pump_all(c);
    int32_t budget = c->preempt;
    *c = saved;
    c->preempt = budget;
    busy[aux] = 0;
}

/* IDirectSoundStream_SetVolume(pStream, lVolume) 0x2A9991: hundredths of a dB, as the buffers' */
void xv_hle_IDirectSoundStream_SetVolume(xctx *c)
{
    XD3D_COUNT("IDirectSoundStream_SetVolume");
    ds_stream *s = ds_stream_find(X_ARG(0));
    if (s) xk_audio_voice_set_volume_db100(s->voice, (int32_t)X_ARG(1));
    c->r[0] = 0; X_RET(2);
}
