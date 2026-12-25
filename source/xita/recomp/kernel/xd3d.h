/* xd3d.h - the D3D state the object model (xd3d.c) tracks for the renderer hooks.
 * The host null renderer logs it; the Vita build overrides the hooks and feeds GXM (xv_d3d bridge). */
#pragma once
#include "../xv_x86rt.h"
#include "../../runtime/xv_stencil.h"

/* N14 MATRICES ON RENDER THREAD (R450; decomp/results/n14_interface_v2_1117.md, research/n14_port_review_1117/V_final.txt
 * (b)-(d)): a deferred matrix product's upload (xd3d_dpl.inc: the 1Fast / NotInlineFast handlers that match decomp's
 * dpl_n14_pend) leaves its rows TAGGED - the register file holds a sentinel there, and the values are a token copy's: the
 * product's operands and float mode, evaluated where the rows are read (the render thread, from the record's copy of the
 * token, xd3d_n14_apply; or here in place). One copy per such upload, at most XD3D_VTOK_N live (a copy lives while any of its
 * rows is still tagged). The renderer's record entries (rvtok_t) are this struct, the mask narrowed to the record's span.
 * XD3D_N14 0 compiles N14 out of xd3d.c (the OFF-path object check only, never a build option). */
#ifndef XD3D_N14
#define XD3D_N14 1
#endif
#if XD3D_N14
#define XD3D_VTOK_N 16u
typedef struct xd3d_vtok {
    uint16_t row;                      /* the token's first hardware slot (W's row 0) */
    uint8_t  mask;                     /* its rows still tagged, bit j = slot row + j (0: the copy is free); in a record entry
                                          the tagged rows inside the record's span */
    uint8_t  rows;                     /* W's rows the upload covered (1..4) */
    uint32_t fpscr;                    /* the capturing thread's FPSCR & DPL_N14_FPSCR_CTL (AHP, DN, FZ, RMode) */
    uint32_t ser;                      /* the copy's serial (1.., never 0): its sentinels carry it */
    uint32_t src, ret;                 /* the upload's value store and call site (garbcheck lines) */
    uint32_t pad[3];
    float    a[16], b[16];             /* the operands' values: W = a x b (decomp dpl_mm44) */
} xd3d_vtok_t;                         /* 160 bytes */
#endif

typedef struct {
    /* geometry */
    uint32_t vs_handle;                /* odd = shader object | 1 (guest struct: decl, func, size, fnv) ; even = FVF */
    uint32_t vs_program;               /* resident program selected independently of the input declaration */
    uint32_t stream_vb[4];             /* X_D3DVertexBuffer headers (guest) */
    uint32_t stream_stride[4];
    uint32_t indices;                  /* X_D3DIndexBuffer header (guest) or 0 */
    uint32_t index_base;
    /* textures */
    uint32_t texture[4];               /* X_D3DPixelContainer headers (guest) */
    uint32_t fog_color;                /* NV097_SET_FOG_COLOR (D3DRS_FOGCOLOR): fragment fog colour */
    uint32_t const_mode;               /* D3DDevice_SetShaderConstantMode (0x200 96, 0x201 192, 0x202 192+fixed offsets) */
    uint32_t palette[4];               /* SetPalette: guest address of the 256 D3DCOLOR entries (P8 textures), 0 = none */
    /* vertex shader constants (Xbox c[-96..96): stored at [index+96]) */
    float    vsc[192][4];
    uint32_t vsc_dirty_lo, vsc_dirty_hi; /* changed rows [lo, hi); consumed as 192,0 */
#if XD3D_N14
    /* N14 (above). Here, after vsc_dirty_hi: outside gxm/merge.inc's key bytes [vs_handle, vsc) and [cull, texture_factor].
     * vsc_tok[r]: 0 the row holds values; k the row holds token copy vsc_tc[k - 1]'s sentinel - 4 quiet NaNs naming the copy's
     * serial and r (xd3d_dpl.inc n14_sentinel), so equal bits mean the same token, and every word's exponent is all ones (the
     * dedups, which compare values made finite, never match one). vsc_ntag: the rows tagged now (0: every N14 test on the
     * value paths is this one load). vsc_tok_ser: the last serial given. */
    uint8_t  vsc_tok[192];
    uint32_t vsc_ntag, vsc_tok_ser;
    xd3d_vtok_t vsc_tc[XD3D_VTOK_N];
#endif
    /* pixel shader */
    uint32_t ps_def;                   /* X_D3DPIXELSHADERDEF pointer (runtime-built combiners) */
    uint32_t ps_hash;                  /* FNV of the def minus its constant colours: identifies the combiner program */
    uint32_t ps_key;                   /* canonical program identity, excluding inactive stages */
    uint32_t ps_shadow[0x3C];          /* effective X_D3DPIXELSHADERDEF: SetPixelShaderProgram + the NV2A combiner
                                          registers Halo pokes afterwards through SetRenderState_Simple */
    int      ps_dirty;
    float    psc[18][4];               /* combiner constants: c0[stage 0..7], c1[stage 0..7], final c0, c1 (from the def) */
    /* render states of interest */
    uint32_t cull;                     /* 1 none, 2 cw, 3 ccw */
    uint32_t z_enable, z_write, z_func;
    uint32_t alpha_blend, src_blend, dst_blend, blend_op;
    uint32_t color_mask;               /* NV097_SET_COLOR_MASK: 0x01000000 A, 0x00010000 R, 0x00000100 G, 0x00000001 B */
    uint32_t alpha_test, alpha_func, alpha_ref;
    uint32_t fill_mode;
    /* polygon offset (decals on walls: windows, graffiti; R424), the NV2A methods as last sent (rs_method):
     * NV097_SET_POLY_OFFSET_POINT/LINE/FILL_ENABLE 0x330/0x334/0x338 (D3DRS 0x4F/0x50/0x51) = bits 0/1/2 of po_enable,
     * NV097_SET_POLYGON_OFFSET_SCALE_FACTOR 0x384 (D3DRS 0x4D) and _BIAS 0x388 (D3DRS 0x4E, Z24 steps) as the floats sent.
     * D3DRS_ZBIAS (complex 0x95) sets all five as D3DDevice_SetRenderState_ZBias 0x299850 does (dpl_complex_state).
     * Inside gxm/merge.inc's [cull, texture_factor] key: draws with another offset never merge. */
    uint32_t po_enable;
    float    po_factor, po_units;
    /* viewport */
    uint32_t vp_x, vp_y, vp_w, vp_h; float vp_minz, vp_maxz;
    xv_stencil stencil;
    /* DPL (XDK 5849, xd3d_dpl.inc): vertex attribute format of SelectVertexShaderDirect (guest pointer,
     * 16 x 16 bytes; 0 when a declaration/FVF is in use), user-pointer draw in progress (stream 0's Data is
     * then a virtual address), back-buffer scale and depth clip planes */
    uint32_t vaf;
    uint32_t vs_addr;                  /* the program start SelectVertexShaderDirect / SelectVertexShader chose, + 1;
                                          0 after SetVertexShader(handle). On the NV2A that address is what a draw
                                          runs, whatever was loaded there since (xd3d_vs_resident) */
    uint32_t up_draw;
    float    bb_scale_x, bb_scale_y;
    float    clip_near, clip_far; uint32_t clip_flags;
    uint32_t front_face, yuv_enable, texture_factor;   /* complex render states 0x92, 0xA0, 0x94 */
    /* frame counters */
    unsigned frame, draws_in_frame;
} xd3d_state_t;

extern xd3d_state_t xd3d_state;
uint32_t xd3d_vs_resident(uint32_t address);   /* the program loaded at address now, 0 = none / overwritten */
void xd3d_ps_sync(void);              /* recompute ps_hash/psc from ps_shadow if a poke changed it (call before a draw) */
extern uint32_t g_xd3d_device;

/* renderer hooks (weak null versions in xd3d.c; the Vita/GXM bridge overrides them) */
void xd3d_r_present(unsigned frame, unsigned draws);
void xd3d_r_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil);
void xd3d_r_draw(xctx *c, int indexed, uint32_t prim, uint32_t count, uint32_t data);   /* data: index ptr (indexed) or start vertex */
void xd3d_r_state(const char *what, uint32_t a, uint32_t b, uint32_t v);
typedef struct { float a[16][4]; } xd3d_im_vtx;                       /* one immediate-mode vertex: all 16 attribute registers */
void xd3d_r_im_end(uint32_t prim, const xd3d_im_vtx *v, unsigned n); /* Begin/SetVertexData/End draw */
int xd3d_im_passthrough(void); /* current Begin/End uses SetVertexData4f(-1) */
const float (*xd3d_current_attributes(void))[4]; /* persistent NV2A vertex register values */
int xd3d_hist_active(void);
uint32_t xd3d_texture_state(unsigned stage, unsigned state); /* XDK 3925 indices */
uint32_t xd3d_backbuffer_data(void);
/* the polygon offset census since the last reset (the renderer's 5 s line): per source - 0 POINT_ENABLE 0x330,
 * 1 LINE_ENABLE 0x334, 2 FILL_ENABLE 0x338, 3 SCALE_FACTOR 0x384, 4 BIAS 0x388, 5 ZBias (complex 0x95) - the
 * calls n[] and those with a non-zero value nz[] (-0.0f counts as zero) */
void xd3d_poly_offset_census(unsigned n[6], unsigned nz[6], int reset);

unsigned xd3d_frame(void);
unsigned xd3d_pad_frame(void);   /* pad record/replay index, anchored at gameplay start */

#if XD3D_N14
/* N14 (xd3d_dpl.inc; DPL builds). For the renderer's record build and render thread (the GPU half: GPU_HALF_SPEC.txt):
 *   xd3d_vsc_tok      the token copy whose sentinel row r holds, NULL for a row of values (log_draw, the census).
 *   xd3d_n14_span     the record entries for rows [lo, lo + n): every live copy with a tagged row there, its mask narrowed to
 *                     the span, into out[0 .. max); returns how many (out NULL: count only, for the offsets before rq_begin).
 *                     0 at once while no row is tagged. The recording thread (the one that owns xd3d_state).
 *   xd3d_n14_apply    the render thread (exec_draw, before anything reads the record's constants): evaluates each entry
 *                     (ONE evaluator for every place a token becomes values: dpl_mm44 into a stack R, the garbcheck test on
 *                     the raw R, dpl_n14_finite; noinline, under the entry's FPSCR control bits, restored right after) and
 *                     writes its masked rows that lie in [lo, lo + n) into rows (rows[0] = slot lo). Returns rows written.
 *                     Logs [garbage] lines under rtrig garbcheck=1, as the uploads do. Stack scratch only.
 *   xd3d_vsc_values   rows [lo, lo + n) of the register file as values: a copy with every tagged row evaluated (the
 *                     recording thread: vsccheck's whole window, merge VERIFY's whole copies and check, debug prints).
 *   xd3d_n14_n        counts since boot (the menu's 5 s [n14] line): token uploads, of them deferred (tagged) / evaluated in
 *                     place; copies made values because the deferral went off (a draw saw it off); oldest copies made values
 *                     for room; partial-row writes over a tag; entries evaluated by xd3d_n14_apply; the most copies live;
 *                     of the entries evaluated, those whose FPSCR bits differ from the evaluating thread's (switched); that
 *                     thread's control bits at its last call (not a count); R450 fix (review L1): live pending pairs a
 *                     handler did not take (must stay 0; the first one logs "[fail] n14: pending pair not taken").
 * The frame stamp (R450 fix, review M2; GPU_HALF_SPEC section 6): xd3d_r_present's frame - g_dev.frame, advanced by the
 *                     Present / Swap HLE (xd3d.c) on the thread that runs the draw passes, in guest order - is the frame's
 *                     stamp on the RECORDING side: the renderer writes it into the present record, and the render thread
 *                     cuts the [vcdig] windows on that copy, never on g_dev.frame / xd3d_frame() read there. */
static inline const xd3d_vtok_t *xd3d_vsc_tok(unsigned row)
{
    const unsigned k = row < 192u ? xd3d_state.vsc_tok[row] : 0u;
    return k ? &xd3d_state.vsc_tc[k - 1u] : (const xd3d_vtok_t *)0;
}
unsigned xd3d_n14_span(unsigned lo, unsigned n, xd3d_vtok_t *out, unsigned max);
unsigned xd3d_n14_apply(float *rows, unsigned lo, unsigned n, const xd3d_vtok_t *e, unsigned ne);
void xd3d_vsc_values(float *out, unsigned lo, unsigned n);
enum { XD3D_N14_TOKENS, XD3D_N14_TAGGED, XD3D_N14_INPLACE, XD3D_N14_FLIPS, XD3D_N14_ROOM, XD3D_N14_PARTIAL, XD3D_N14_EVALS,
       XD3D_N14_LIVE_MAX, XD3D_N14_SWITCHED, XD3D_N14_APPLY_FPSCR, XD3D_N14_PAIRMISS /* R450 fix L1 */, XD3D_N14_NCOUNT };
extern uint32_t xd3d_n14_n[XD3D_N14_NCOUNT];
#endif
