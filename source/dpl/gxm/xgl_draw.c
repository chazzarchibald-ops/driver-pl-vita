/* xgl_draw.c - the GPU layer's render state, buffers, vertex inputs, draws, clears and scissor (see xgl.h).
 *
 * GL state is kept here and sent to GXM at the next draw or clear, only what changed (g_xdirty); a new scene
 * sends all of it. The rules are vitaGL's as the port builds it:
 *  - viewport: x scale w / 2, offset x + scale; y scale -(h / 2), offset target height - y + scale (unflipped
 *    framebuffers, so the display and a framebuffer map alike); depth offset / scale from glDepthRangef. gxm53: the
 *    halves are exact (vitaGL's w >> 1 / h >> 1 squeezed an odd-sized viewport by up to a pixel; xgl_vp_exact 0 = that),
 *    latched once a frame at the swap;
 *  - culling: back faces of CW-front -> GXM CULL_CCW, of CCW-front -> CULL_CW;
 *  - depth: the test off = ALWAYS; writes only with the mask and the test both on; two-sided stencil, off =
 *    ALWAYS / KEEP with masks 0;
 *  - blending and the colour mask are part of the fragment program (patched per blend, cached here);
 *  - scissor: GXM's mask bit. Each scene starts with every pixel masked off (the surface's background mask is
 *    0); before the scene's first draw a mask pass opens the scissor rectangle (or all of the target); a new
 *    rectangle first closes all, then opens it. The region clip skips the tiles outside;
 *  - glClear: a quad over the whole target through the mask, depth ALWAYS, written as the bits say, the colour
 *    unmasked (the renderer's masked_clear handles colour masks), stencil REPLACE with the clear value.
 * One change from vitaGL: the mask passes draw with depth ALWAYS (vitaGL's draw with the current depth test). */
#include "xgl.h"
#include "xgl_direct.h"
#include "xgl_vis.h"                         /* gxm78 FLARE TEST: xgl_vis_pend / xgl_vis_apply (vis.inc) */
#include <stdlib.h>
#include <math.h>
#include <arm_neon.h>
#include <psp2/kernel/processmgr.h>

/* gxm26 B5: equal 32-bit words (both 4-aligned) without a libc call - newlib's generic memcmp and its veneer were
 * ~1.3 % of the render core on R426 (the vertex-program memo's layout, the texture slots: 8-64 bytes a draw) */
static inline int eq_w(const uint32_t *a, const uint32_t *b, unsigned n)
{
    uint32_t d = 0;
    for (unsigned i = 0; i < n; ++i) d |= a[i] ^ b[i];
    return d == 0;
}
/* n bytes the same, n a multiple of 16 (NEON, no early exit: nearly always equal); recside.inc's same_16n */
static int eq_16n(const void *a_, const void *b_, unsigned n)
{
    const uint8_t *a = (const uint8_t *)a_, *b = (const uint8_t *)b_;
    uint8x16_t acc = vdupq_n_u8(0);
    for (unsigned i = 0; i < n; i += 16u) acc = vorrq_u8(acc, veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
    const uint64x2_t q = vreinterpretq_u64_u8(acc);
    return (vgetq_lane_u64(q, 0) | vgetq_lane_u64(q, 1)) == 0;
}

/* gxm26 C1 FRAGMENT UNIFORM REUSE (xgl_freuse): the direct executor reserved and filled the fragment default uniform
 * buffer on every draw, but the record's fragment values (psc, fog colour / parameters, alpha test, rect) equal the
 * last draw's on ~613 of 633 records. GXM keeps the last reserved default buffer for the draws after it (the GL path
 * here and vitaGL both rely on that); so with the same fragment program still bound in the same scene and the same
 * values, the reservation is skipped. The kept copy is dropped at a new scene, a fragment program bind, and any other
 * fragment reservation (the GL path, glClear); programs with fragment uniforms beyond the record's (!full_f) never
 * reuse. 0 OFF (as before), 1 ON, 2 VERIFY (reserves and fills as OFF, then compares the new buffer's bytes with the
 * kept one where ON would have reused it: every mismatch is a [fail] - reads GPU memory, slower; for a check run) */
int xgl_freuse = 1;                          /* gxm39: default ON (R444 t5: render thread -0.78 ms a frame, GPU -0.70, exact) */
static struct {
    uint8_t ok;                              /* GXM has this buffer bound (same scene, no bind / reservation since) */
    uint8_t cut;                             /* the last invalidation was a scene start (for the lost-to-scene count) */
    uint8_t has;                             /* the values held: psc 1, fog 2, fogp 4, atest 8, rect 16 */
    const void *fp;
    void *ub;                                /* the buffer GXM has (VERIFY compares against it) */
    uint32_t size;
    float psc[72], fog[4], fogp[4], atest[4], rect[16];
} g_fl;
static unsigned g_fsame, g_fkept, g_fscene, g_fbad, g_fbad_logged;
static void fl_drop(void) { g_fl.ok = 0; g_fl.cut = 0; }

uint32_t g_xdirty = XD_ALL;

static struct {
    uint8_t depth_test, depth_mask;
    SceGxmDepthFunc depth_func;
    uint8_t stencil_test, sref, srmask, swmask;
    SceGxmStencilFunc sfunc;
    SceGxmStencilOp sfail, dfail, dpass;
    uint8_t two;                     /* gxm105: xgl_stencil_two */
    uint8_t cull;
    GLenum cull_face, front_face;
    uint8_t blend;
    SceGxmBlendFactor bsrc, bdst;
    SceGxmBlendFunc beq;
    uint8_t cmask;                   /* SceGxmColorMask bits */
    int vp[4];
    float z_port, z_scale;
    uint8_t scissor;
    int sc[4];
    float clear_rgba[4], clear_depth;
    int clear_stencil;
    uint8_t po_fill;                 /* GL_POLYGON_OFFSET_FILL, glPolygonOffset (gxm23) */
    float po_factor, po_units;
    float vsx, vsy;                  /* gxm106: xgl_viewport_shift */
} S = {
    0, 1, SCE_GXM_DEPTH_FUNC_LESS, 0, 0, 0xFF, 0xFF, SCE_GXM_STENCIL_FUNC_ALWAYS,
    SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0,
    0, GL_BACK, GL_CCW, 0, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FUNC_ADD,
    SCE_GXM_COLOR_MASK_ALL, { 0, 0, 960, 544 }, 0.5f, 0.5f, 0, { 0, 0, 960, 544 }, { 0, 0, 0, 0 }, 1.0f, 0
};
static int g_skip_inval;                     /* the scene's first mask pass: the mask is all closed already */
static int g_no_polys;                       /* cull of front faces: vitaGL draws nothing */

/* ---- buffers: a name is a pointer the caller owns (vglBufferData) ---- */
static const void *g_bufptr[XGL_BUFFERS];
static uint8_t g_bufused[XGL_BUFFERS];
static GLuint g_arr_buf, g_elem_buf;
void glGenBuffers(GLsizei n, GLuint *buffers)
{
    for (GLsizei k = 0; k < n; ++k) {
        GLuint name = 0;
        for (unsigned i = 1; i < XGL_BUFFERS; ++i) if (!g_bufused[i]) { g_bufused[i] = 1; g_bufptr[i] = NULL; name = i; break; }
        if (!name) XONCE("glGenBuffers: all %u names in use\n", XGL_BUFFERS);
        buffers[k] = name;
    }
}
void glBindBuffer(GLenum target, GLuint buffer)
{
    if (buffer >= XGL_BUFFERS) buffer = 0;
    if (target == GL_ARRAY_BUFFER) g_arr_buf = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) g_elem_buf = buffer;
    else XONCE("glBindBuffer 0x%X\n", target);
}
void vglBufferData(GLenum target, const GLvoid *data)
{
    GLuint b = target == GL_ARRAY_BUFFER ? g_arr_buf : target == GL_ELEMENT_ARRAY_BUFFER ? g_elem_buf : 0;
    if (b) g_bufptr[b] = data;
}

/* ---- vertex inputs (GL's attribute state) ---- */
static struct {
    uint8_t on, size, norm;
    GLenum type;
    uint16_t stride;
    GLuint buf;
    uintptr_t off;
    float v[4];
} A[XGL_ATTRIBS];
void glEnableVertexAttribArray(GLuint index) { if (index < XGL_ATTRIBS) A[index].on = 1; }
void glDisableVertexAttribArray(GLuint index) { if (index < XGL_ATTRIBS) A[index].on = 0; }
void glVertexAttrib4fv(GLuint index, const GLfloat *v) { if (index < XGL_ATTRIBS) memcpy(A[index].v, v, 16); }
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer)
{
    if (index >= XGL_ATTRIBS) return;
    A[index].size = (uint8_t)size; A[index].type = type; A[index].norm = normalized ? 1 : 0;
    A[index].stride = (uint16_t)stride; A[index].buf = g_arr_buf; A[index].off = (uintptr_t)pointer;
}
static int attr_format(GLenum type, int norm, SceGxmAttributeFormat *f, unsigned *bytes)
{
    switch (type) {
    case GL_FLOAT:          *f = SCE_GXM_ATTRIBUTE_FORMAT_F32; *bytes = 4; return 1;
    case GL_HALF_FLOAT:     *f = SCE_GXM_ATTRIBUTE_FORMAT_F16; *bytes = 2; return 1;
    case GL_SHORT:          *f = norm ? SCE_GXM_ATTRIBUTE_FORMAT_S16N : SCE_GXM_ATTRIBUTE_FORMAT_S16; *bytes = 2; return 1;
    case GL_UNSIGNED_SHORT: *f = norm ? SCE_GXM_ATTRIBUTE_FORMAT_U16N : SCE_GXM_ATTRIBUTE_FORMAT_U16; *bytes = 2; return 1;
    case GL_BYTE:           *f = norm ? SCE_GXM_ATTRIBUTE_FORMAT_S8N : SCE_GXM_ATTRIBUTE_FORMAT_S8; *bytes = 1; return 1;
    case GL_UNSIGNED_BYTE:  *f = norm ? SCE_GXM_ATTRIBUTE_FORMAT_U8N : SCE_GXM_ATTRIBUTE_FORMAT_U8; *bytes = 1; return 1;
    }
    return 0;
}

/* ---- state calls ---- */
static SceGxmDepthFunc depth_func_of(GLenum f)
{
    switch (f) {
    case GL_NEVER: return SCE_GXM_DEPTH_FUNC_NEVER; case GL_LESS: return SCE_GXM_DEPTH_FUNC_LESS;
    case GL_EQUAL: return SCE_GXM_DEPTH_FUNC_EQUAL; case GL_LEQUAL: return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    case GL_GREATER: return SCE_GXM_DEPTH_FUNC_GREATER; case GL_NOTEQUAL: return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
    case GL_GEQUAL: return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL; default: return SCE_GXM_DEPTH_FUNC_ALWAYS;
    }
}
static SceGxmStencilFunc stencil_func_of(GLenum f)
{
    switch (f) {
    case GL_NEVER: return SCE_GXM_STENCIL_FUNC_NEVER; case GL_LESS: return SCE_GXM_STENCIL_FUNC_LESS;
    case GL_EQUAL: return SCE_GXM_STENCIL_FUNC_EQUAL; case GL_LEQUAL: return SCE_GXM_STENCIL_FUNC_LESS_EQUAL;
    case GL_GREATER: return SCE_GXM_STENCIL_FUNC_GREATER; case GL_NOTEQUAL: return SCE_GXM_STENCIL_FUNC_NOT_EQUAL;
    case GL_GEQUAL: return SCE_GXM_STENCIL_FUNC_GREATER_EQUAL; default: return SCE_GXM_STENCIL_FUNC_ALWAYS;
    }
}
static SceGxmStencilOp stencil_op_of(GLenum o)
{
    switch (o) {
    case GL_ZERO: return SCE_GXM_STENCIL_OP_ZERO; case GL_REPLACE: return SCE_GXM_STENCIL_OP_REPLACE;
    case GL_INCR: return SCE_GXM_STENCIL_OP_INCR; case GL_INCR_WRAP: return SCE_GXM_STENCIL_OP_INCR_WRAP;
    case GL_DECR: return SCE_GXM_STENCIL_OP_DECR; case GL_DECR_WRAP: return SCE_GXM_STENCIL_OP_DECR_WRAP;
    case GL_INVERT: return SCE_GXM_STENCIL_OP_INVERT; default: return SCE_GXM_STENCIL_OP_KEEP;
    }
}
static int blend_factor_of(GLenum g, SceGxmBlendFactor *f)
{
    switch (g) {
    case GL_ZERO: *f = SCE_GXM_BLEND_FACTOR_ZERO; return 1;
    case GL_ONE: *f = SCE_GXM_BLEND_FACTOR_ONE; return 1;
    case GL_SRC_COLOR: *f = SCE_GXM_BLEND_FACTOR_SRC_COLOR; return 1;
    case GL_ONE_MINUS_SRC_COLOR: *f = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; return 1;
    case GL_SRC_ALPHA: *f = SCE_GXM_BLEND_FACTOR_SRC_ALPHA; return 1;
    case GL_ONE_MINUS_SRC_ALPHA: *f = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; return 1;
    case GL_DST_COLOR: *f = SCE_GXM_BLEND_FACTOR_DST_COLOR; return 1;
    case GL_ONE_MINUS_DST_COLOR: *f = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR; return 1;
    case GL_DST_ALPHA: *f = SCE_GXM_BLEND_FACTOR_DST_ALPHA; return 1;
    case GL_ONE_MINUS_DST_ALPHA: *f = SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; return 1;
    case GL_SRC_ALPHA_SATURATE: *f = SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE; return 1;
    }
    return 0;
}
void glEnable(GLenum cap) { switch (cap) {
    case GL_DEPTH_TEST: S.depth_test = 1; g_xdirty |= XD_DEPTH; break;
    case GL_STENCIL_TEST: S.stencil_test = 1; g_xdirty |= XD_STENCIL; break;
    case GL_CULL_FACE: S.cull = 1; g_xdirty |= XD_CULL; break;
    case GL_BLEND: S.blend = 1; break;
    case GL_SCISSOR_TEST: S.scissor = 1; g_xdirty |= XD_SCISSOR; break;
    case GL_POLYGON_OFFSET_FILL: S.po_fill = 1; g_xdirty |= XD_BIAS; break;
    default: XONCE("glEnable 0x%X\n", cap); } }
void glDisable(GLenum cap) { switch (cap) {
    case GL_DEPTH_TEST: S.depth_test = 0; g_xdirty |= XD_DEPTH; break;
    case GL_STENCIL_TEST: S.stencil_test = 0; g_xdirty |= XD_STENCIL; break;
    case GL_CULL_FACE: S.cull = 0; g_xdirty |= XD_CULL; break;
    case GL_BLEND: S.blend = 0; break;
    case GL_SCISSOR_TEST: S.scissor = 0; g_xdirty |= XD_SCISSOR; break;
    case GL_POLYGON_OFFSET_FILL: S.po_fill = 0; g_xdirty |= XD_BIAS; break;
    default: XONCE("glDisable 0x%X\n", cap); } }
void glDepthFunc(GLenum func) { S.depth_func = depth_func_of(func); g_xdirty |= XD_DEPTH; }
void glDepthMask(GLboolean flag) { S.depth_mask = flag ? 1 : 0; g_xdirty |= XD_DEPTH; }
void glPolygonOffset(GLfloat factor, GLfloat units) { S.po_factor = factor; S.po_units = units; if (S.po_fill) g_xdirty |= XD_BIAS; }
void glStencilFunc(GLenum func, GLint ref, GLuint mask) { S.sfunc = stencil_func_of(func); S.sref = (uint8_t)ref; S.srmask = (uint8_t)mask; g_xdirty |= XD_STENCIL; }
void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass) { S.sfail = stencil_op_of(sfail); S.dfail = stencil_op_of(dpfail); S.dpass = stencil_op_of(dppass); S.two = 0; g_xdirty |= XD_STENCIL; }
/* gxm105 SHADOW SHAPES IN ONE PASS: the two faces' stencil ops apart. 1: glStencilOp's ops on the triangles that are counter-clockwise on the screen, on the clockwise ones the same with INCR_WRAP and
 * DECR_WRAP exchanged; 2: the other way round; 0 (every glStencilOp) the same on both. For a draw without culling.
 * WHICH FACE IS GXM'S FRONT: the clockwise one on the screen, so SCE_GXM_CULL_CW drops front faces. Source: the Vita3K emulator's renderer (gl/sync_state.cpp, sync_stencil_func: "In GXM, front faces are
 * CW and back faces are CCW"; its CULL_CW culls GL_FRONT). Not measured on a Vita. Were it the other way round every count would have the other sign: "not zero" is the same. */
void xgl_stencil_two(int two) { S.two = (uint8_t)two; g_xdirty |= XD_STENCIL; }
static SceGxmStencilOp op_exchanged(SceGxmStencilOp o)
{ return o == SCE_GXM_STENCIL_OP_INCR_WRAP ? SCE_GXM_STENCIL_OP_DECR_WRAP : o == SCE_GXM_STENCIL_OP_DECR_WRAP ? SCE_GXM_STENCIL_OP_INCR_WRAP : o; }
void glStencilMask(GLuint mask) { S.swmask = (uint8_t)mask; g_xdirty |= XD_STENCIL; }
void glCullFace(GLenum mode) { S.cull_face = mode; g_xdirty |= XD_CULL; }
void glFrontFace(GLenum mode) { S.front_face = mode; g_xdirty |= XD_CULL; }
void glBlendFunc(GLenum sfactor, GLenum dfactor)
{
    if (!blend_factor_of(sfactor, &S.bsrc) || !blend_factor_of(dfactor, &S.bdst)) XONCE("glBlendFunc 0x%X 0x%X (constant colour)\n", sfactor, dfactor);
}
void glBlendEquation(GLenum mode)
{
    switch (mode) {
    case GL_FUNC_ADD: S.beq = SCE_GXM_BLEND_FUNC_ADD; break;
    case GL_FUNC_SUBTRACT: S.beq = SCE_GXM_BLEND_FUNC_SUBTRACT; break;
    case GL_FUNC_REVERSE_SUBTRACT: S.beq = SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT; break;
    case GL_MIN: S.beq = SCE_GXM_BLEND_FUNC_MIN; break;
    case GL_MAX: S.beq = SCE_GXM_BLEND_FUNC_MAX; break;
    default: XONCE("glBlendEquation 0x%X\n", mode); break;
    }
}
void glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha)
{
    S.cmask = (uint8_t)((red ? SCE_GXM_COLOR_MASK_R : 0) | (green ? SCE_GXM_COLOR_MASK_G : 0) | (blue ? SCE_GXM_COLOR_MASK_B : 0)
                      | (alpha ? SCE_GXM_COLOR_MASK_A : 0));
}
void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) { S.vp[0] = x; S.vp[1] = y; S.vp[2] = width; S.vp[3] = height; S.vsx = S.vsy = 0.0f; g_xdirty |= XD_VIEWPORT; }
void xgl_viewport_shift(float right, float down) { S.vsx = right; S.vsy = down; g_xdirty |= XD_VIEWPORT; }   /* gxm106 */
void glDepthRangef(GLfloat nearVal, GLfloat farVal) { S.z_port = (farVal + nearVal) / 2.0f; S.z_scale = (farVal - nearVal) / 2.0f; g_xdirty |= XD_VIEWPORT; }
void glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{
    S.sc[0] = x; S.sc[1] = y; S.sc[2] = width; S.sc[3] = height;
    if (S.scissor) g_xdirty |= XD_SCISSOR;
}
void glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha) { S.clear_rgba[0] = red; S.clear_rgba[1] = green; S.clear_rgba[2] = blue; S.clear_rgba[3] = alpha; }
void glClearDepthf(GLclampf depth) { S.clear_depth = depth; }
void glClearStencil(GLint s) { S.clear_stencil = s; }

/* ---- sending the state ---- */
static void send_depth(SceGxmDepthFunc f, int write)
{
    sceGxmSetFrontDepthFunc(gxm_context, f); sceGxmSetBackDepthFunc(gxm_context, f);
    SceGxmDepthWriteMode m = write ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
    sceGxmSetFrontDepthWriteEnable(gxm_context, m); sceGxmSetBackDepthWriteEnable(gxm_context, m);
}
/* gxm23: GXM's depth bias takes whole numbers: the factor (times the triangle's depth slope) and the units, rounded
 * half away from zero, so -0.5 stays a bias. Off = 0, 0. Sent only when it changes (and with every new scene). */
static int32_t g_bias_sent[2];
static int g_bias_valid;
static void send_bias(float factor, float units)
{
    const int32_t f = (int32_t)lroundf(factor), u = (int32_t)lroundf(units);
    if (g_bias_valid && f == g_bias_sent[0] && u == g_bias_sent[1]) return;
    sceGxmSetFrontDepthBias(gxm_context, f, u); sceGxmSetBackDepthBias(gxm_context, f, u);
    g_bias_sent[0] = f; g_bias_sent[1] = u; g_bias_valid = 1;
}
static void send_stencil(SceGxmStencilFunc f, SceGxmStencilOp a, SceGxmStencilOp b, SceGxmStencilOp c, uint8_t rmask, uint8_t wmask, uint8_t ref)
{
    sceGxmSetFrontStencilFunc(gxm_context, f, a, b, c, rmask, wmask);
    sceGxmSetBackStencilFunc(gxm_context, f, a, b, c, rmask, wmask);
    sceGxmSetFrontStencilRef(gxm_context, ref); sceGxmSetBackStencilRef(gxm_context, ref);
}
static __attribute__((noinline)) void send_stencil_two(void)   /* gxm105: after send_stencil, the face that takes the exchanged ops */
{
    const SceGxmStencilOp a = op_exchanged(S.sfail), b = op_exchanged(S.dfail), c = op_exchanged(S.dpass);
    sceGxmSetTwoSidedEnable(gxm_context, SCE_GXM_TWO_SIDED_ENABLED);   /* set once in xgl_core.c; said again here, the first draws that need it: without it GXM takes the front ops for both faces */
    if (S.two == 1) sceGxmSetFrontStencilFunc(gxm_context, S.sfunc, a, b, c, S.srmask, S.swmask);   /* CW = GXM's front */
    else sceGxmSetBackStencilFunc(gxm_context, S.sfunc, a, b, c, S.srmask, S.swmask);
}
/* gxm53 VIEWPORT HALF PIXELS. xgl_vp_exact (the switch): 1 the viewport's scale is exactly half its width / height, as the
 * NV2A's c-38 / c-37 and GL have it; 0 the integer halves (vitaGL's rule, before gxm53). env.txt DPL_VP_EXACT=0 at boot
 * sets 0 (the before / after shot in one eboot). gxm/bounds_test.h uses the exact halves.
 * rev 3: the halves the GPU uses are LATCHED once a frame, at the swap (xgl_draw_swapped, from vglSwapBuffers); every scene
 * after it starts with the viewport dirty (xgl_draw_scene_started), so the new halves reach the GPU at the frame's first
 * draw. xgl_vp_live = 1 while the latched halves are exact, 0 before the first swap: the render's BOUNDS DROP reads only
 * this, so its rule and the GPU agree for every draw of a frame, whenever the switch flips. */
int xgl_vp_exact = 1;
int xgl_vp_live = 0;
static int g_vp_half = -1;                    /* the halves send_viewport uses: 1 exact, 0 integer, -1 not latched yet */
static void vp_latch(int at_swap)
{
    static int vp_env;
    if (!vp_env) { const char *e = getenv("DPL_VP_EXACT"); vp_env = 1; if (e && !atoi(e)) xgl_vp_exact = 0; }
    g_vp_half = xgl_vp_exact != 0;
    if (at_swap) xgl_vp_live = g_vp_half;
}
void xgl_draw_swapped(void) { vp_latch(1); }
static uint32_t vp_area(void)                 /* gxm78: the pixels a game draw's viewport covers (send_viewport(0)'s rectangle) */
{
    const int w = S.vp[2] > 0 ? S.vp[2] : xgl_target_w(), h = S.vp[3] > 0 ? S.vp[3] : xgl_target_h();
    return (uint32_t)w * (uint32_t)h;
}
#define VIS_HOOK() do { if (__builtin_expect(xgl_vis_pend, 0)) xgl_vis_apply(vp_area()); } while (0)   /* gxm78: after scene_ready only */
static void send_viewport(int full)
{
    if (g_vp_half < 0) vp_latch(0);           /* the first frame: latched at its first viewport (BOUNDS DROP waits for a swap) */
    const int th = xgl_target_h();
    if (full && xgl_is_display()) {           /* vitaGL's full-screen viewport for the display: depth 0.5 / 0.5 */
        const float hw = (float)xgl_target_w() / 2.0f, hh = (float)th / 2.0f;
        sceGxmSetViewport(gxm_context, hw, hw, hh, -hh, 0.5f, 0.5f);
        return;
    }
    const int x = full ? 0 : S.vp[0], y = full ? 0 : S.vp[1], w = full ? xgl_target_w() : S.vp[2], h = full ? th : S.vp[3];
    const float xs = g_vp_half ? (float)w * 0.5f : (float)(w >> 1), ys = -(g_vp_half ? (float)h * 0.5f : (float)(h >> 1));
    const float sx = full ? 0.0f : S.vsx, sy = full ? 0.0f : S.vsy;   /* gxm106 */
    sceGxmSetViewport(gxm_context, (float)x + xs + sx, xs, (float)(th - y) + ys + sy, ys, S.z_port, S.z_scale);
}
static void send_state(void)
{
    const uint32_t d = g_xdirty & (XD_DEPTH | XD_STENCIL | XD_CULL | XD_VIEWPORT | XD_FRAGEN | XD_BIAS);
    if (!d) return;
    if (d & XD_DEPTH) send_depth(S.depth_test ? S.depth_func : SCE_GXM_DEPTH_FUNC_ALWAYS, S.depth_mask && S.depth_test);
    if (d & XD_BIAS) send_bias(S.po_fill ? S.po_factor : 0.0f, S.po_fill ? S.po_units : 0.0f);
    if (d & XD_STENCIL) {
        if (S.stencil_test) { send_stencil(S.sfunc, S.sfail, S.dfail, S.dpass, S.srmask, S.swmask, S.sref); if (__builtin_expect(S.two, 0)) send_stencil_two(); }
        else send_stencil(SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0, S.sref);
    }
    if (d & XD_CULL) {
        g_no_polys = 0;
        if (!S.cull) sceGxmSetCullMode(gxm_context, SCE_GXM_CULL_NONE);
        else if (S.cull_face == GL_BACK) sceGxmSetCullMode(gxm_context, S.front_face == GL_CW ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_CW);
        else g_no_polys = 1;
    }
    if (d & XD_VIEWPORT) send_viewport(0);
    if (d & XD_FRAGEN) {
        sceGxmSetFrontFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
        sceGxmSetBackFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    }
    g_xdirty &= ~d;
}

/* ---- patched programs, remembered ---- */
typedef struct { uint32_t k0, k1, k2, k3; void *prog; } patch_t;
#define XGL_PATCH 4096
static patch_t g_vpc[XGL_PATCH], g_fpc[XGL_PATCH];
static unsigned g_vpc_n, g_fpc_n;
static patch_t *patch_find(patch_t *tab, uint32_t k0, uint32_t k1, uint32_t k2, uint32_t k3, int *found)
{
    uint32_t h = (k0 * 0x9E3779B1u) ^ (k1 * 0x85EBCA77u) ^ (k2 * 0xC2B2AE3Du) ^ (k3 * 0x27D4EB2Fu);
    for (unsigned i = 0; i < XGL_PATCH; ++i) {
        patch_t *e = &tab[(h + i) & (XGL_PATCH - 1)];
        if (!e->prog) { *found = 0; e->k0 = k0; e->k1 = k1; e->k2 = k2; e->k3 = k3; return e; }
        if (e->k0 == k0 && e->k1 == k1 && e->k2 == k2 && e->k3 == k3) { *found = 1; return e; }
    }
    *found = 0;
    return NULL;
}
static SceGxmVertexProgram *vertex_program(SceGxmShaderPatcherId id, const SceGxmVertexAttribute *at, const SceGxmVertexStream *st, unsigned n)
{
    uint32_t a = 0x811C9DC5u, b = 0x2C1B3C6Du;
    for (unsigned i = 0; i < n; ++i) {
        uint32_t w = (uint32_t)at[i].format | (uint32_t)at[i].componentCount << 8 | (uint32_t)at[i].regIndex << 12 | (uint32_t)at[i].offset << 20;
        a = (a ^ w) * 0x01000193u; a = (a ^ st[i].stride) * 0x01000193u;
        b = (b ^ (w * 31u + st[i].stride)) * 0x9E3779B1u;
    }
    int found;
    patch_t *e = patch_find(g_vpc, (uint32_t)id, a, b, n, &found);
    if (!e) { XONCE("vertex program table full (%u)\n", XGL_PATCH); return NULL; }
    if (!found) {
        SceGxmVertexProgram *vp = NULL;
        int r = sceGxmShaderPatcherCreateVertexProgram(gxm_shader_patcher, id, at, n, st, n, &vp);
        if (r < 0 || !vp) { e->k0 = e->k1 = e->k2 = e->k3 = 0; XFAIL("vertex program patch 0x%08X (%u inputs)\n", (unsigned)r, n); return NULL; }
        e->prog = vp; g_vpc_n++;
    }
    return (SceGxmVertexProgram *)e->prog;
}
/* the blend and colour mask now, as a key (bit 0 blending on) */
static uint32_t blend_key(void)
{
    return S.blend ? 1u | (uint32_t)S.bsrc << 4 | (uint32_t)S.bdst << 9 | (uint32_t)S.beq << 14 | (uint32_t)S.cmask << 20
                   : (uint32_t)S.cmask << 20;
}
static SceGxmFragmentProgram *fragment_program(SceGxmShaderPatcherId id, const SceGxmProgram *vgxp, uint32_t key)
{
    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof bi);
    const uint8_t cmask = (uint8_t)(key >> 20);
    bi.colorMask = (SceGxmColorMask)cmask;
    int use_bi = 1;
    if (key & 1u) {
        bi.colorFunc = bi.alphaFunc = (unsigned char)S.beq;
        bi.colorSrc = bi.alphaSrc = (unsigned char)S.bsrc;
        bi.colorDst = bi.alphaDst = (unsigned char)S.bdst;
    } else {
        bi.colorFunc = bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi.colorSrc = bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        bi.colorDst = bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
        use_bi = cmask != SCE_GXM_COLOR_MASK_ALL;
    }
    int found;
    patch_t *e = patch_find(g_fpc, (uint32_t)id, (uint32_t)(uintptr_t)vgxp, key, 0, &found);
    if (!e) { XONCE("fragment program table full (%u)\n", XGL_PATCH); return NULL; }
    if (!found) {
        SceGxmFragmentProgram *fp = NULL;
        int r = sceGxmShaderPatcherCreateFragmentProgram(gxm_shader_patcher, id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                         SCE_GXM_MULTISAMPLE_NONE, use_bi ? &bi : NULL, vgxp, &fp);
        if (r < 0 || !fp) { e->k0 = e->k1 = e->k2 = e->k3 = 0; XFAIL("fragment program patch 0x%08X\n", (unsigned)r); return NULL; }
        e->prog = fp; g_fpc_n++;
    }
    return (SceGxmFragmentProgram *)e->prog;
}

/* ---- the clear / mask programs ---- */
static SceGxmVertexProgram *g_clear_vp;
static SceGxmFragmentProgram *g_clear_fp, *g_mask_fp;
static const SceGxmProgramParameter *g_clear_col;
static uint16_t *g_seq;                      /* 0..65535: glDrawArrays' indices */
static const void *g_last_vp, *g_last_fp;    /* what GXM has bound (NULL: unknown) */
static int g_last_glprog = -1;
static unsigned g_draws, g_dropped;
/* the texture descriptors GXM has in each fragment slot (sent again only when they differ; unknown after a new
 * scene or the direct path) */
static uint32_t g_tslot[SCE_GXM_MAX_TEXTURE_UNITS][4];
static uint32_t g_tslot_ok;
/* the submit's own split, 1 draw in XT_EVERY timed: scene + state, inputs + programs, uniforms, textures +
 * streams, the draw call; and the uploads it made */
#define XT_EVERY 16u
enum { XT_STATE, XT_INPUTS, XT_UNIF, XT_TEX, XT_DRAW, XT_FUNIF, XT_URES, XT_N };   /* XT_FUNIF: the direct executor's fragment uniforms;
   XT_URES (gxm50, only with the RENDER THREAD PROFILER on): its vertex reservation (XT_UNIF is then the copy) */
extern int dpl_gxm_prof;                      /* gxm/gxm_prof.inc (the render, always linked with this layer): gxmprof */
static uint64_t g_xt[XT_N];
static unsigned g_xt_seq, g_xt_n, g_vup, g_fup, g_vp_memo, g_fp_memo, g_tex_sent, g_tex_kept;
static uint64_t g_up_bytes;

static GLuint compile_internal(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        XFAIL("internal %s shader did not compile: %s\n", type == GL_CG_VERTEX_SHADER_EXT ? "vertex" : "fragment", log[0] ? log : "(no log)");
    }
    return ok ? s : 0;
}
int xgl_draw_ready(void) { return g_clear_vp && g_clear_fp && g_mask_fp && g_clear_col && g_seq; }
void xgl_draw_init(void)
{
    static const char vs[] = "void main(float4 xpos : POSITION, out float4 opos : POSITION) { opos = xpos; }\n";
    static const char fs[] = "float4 main(uniform float4 u_col) : COLOR { return u_col; }\n";
    GLuint v = compile_internal(GL_CG_VERTEX_SHADER_EXT, vs), f = compile_internal(GL_CG_FRAGMENT_SHADER_EXT, fs);
    GLuint p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "xpos");
    glLinkProgram(p);
    const xgl_prog_t *cp = &g_xprog[p];
    if (cp->linked && cp->n_in == 1) {
        SceGxmVertexAttribute at = { 0, 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4, cp->in_reg[0] };
        SceGxmVertexStream st = { 16, SCE_GXM_INDEX_SOURCE_INDEX_16BIT };
        if (sceGxmShaderPatcherCreateVertexProgram(gxm_shader_patcher, cp->vid, &at, 1, &st, 1, &g_clear_vp) < 0) g_clear_vp = NULL;
        if (sceGxmShaderPatcherCreateFragmentProgram(gxm_shader_patcher, cp->fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                     SCE_GXM_MULTISAMPLE_NONE, NULL, cp->vgxp, &g_clear_fp) < 0) g_clear_fp = NULL;
        g_clear_col = sceGxmProgramFindParameterByName(cp->fgxp, "u_col");
    }
    if (sceGxmShaderPatcherCreateMaskUpdateFragmentProgram(gxm_shader_patcher, &g_mask_fp) < 0) g_mask_fp = NULL;
    if (!g_clear_vp || !g_clear_fp || !g_mask_fp || !g_clear_col) XFAIL("clear / scissor programs missing: clears and the scissor will not work\n");
    if ((g_seq = (uint16_t *)xgl_alloc(16, 65536u * 2u, VGL_MEM_RAM)))
        for (uint32_t i = 0; i < 65536u; ++i) g_seq[i] = (uint16_t)i;
    else XFAIL("index sequence: no GPU memory\n");
}

/* The polygon mode a primitive needs, as vitaGL's gl_primitive_to_gxm sets it: GXM draws line primitives only in LINE
 * mode and points only in a POINT mode - in TRIANGLE_FILL they come out as nothing (2026-10-21, the port's device
 * bisect: the car-contact sparks missing in every own-layer build, there with vitaGL). Every draw goes through
 * prim_mode, the layer's quads (clears, the scissor mask) too; -1 = not known (a new scene, the direct path's own). */
static int g_pmode = -1;
static unsigned g_lines, g_points;           /* line / point draws (the 5 s line) */
static void prim_mode(SceGxmPrimitiveType prim)
{
    const SceGxmPolygonMode m = prim == SCE_GXM_PRIMITIVE_LINES ? SCE_GXM_POLYGON_MODE_LINE
                              : prim == SCE_GXM_PRIMITIVE_POINTS ? SCE_GXM_POLYGON_MODE_POINT_01UV
                              : SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
    if (prim == SCE_GXM_PRIMITIVE_LINES) g_lines++;
    else if (prim == SCE_GXM_PRIMITIVE_POINTS) g_points++;
    if ((int)m == g_pmode) return;
    sceGxmSetFrontPolygonMode(gxm_context, m);
    sceGxmSetBackPolygonMode(gxm_context, m);
    g_pmode = (int)m;
}

void xgl_draw_scene_started(void)
{
    g_xdirty = XD_ALL;
    g_bias_valid = 0;
    g_skip_inval = 1;
    g_last_vp = g_last_fp = NULL;
    g_last_glprog = -1;
    g_tslot_ok = 0;
    g_pmode = -1;
    g_fl.ok = 0; g_fl.cut = 1;               /* C1: not kept across a scene start (counted as lost) */
}
/* gxm32: the scene loaded its depth-stencil (FORCE LOAD, xgl_fbo_force_ds): the DF32M mask bits are the stored scene's,
 * so the first scissor pass closes every pixel again before opening its rectangle (not skipped as for a fresh scene) */
void xgl_draw_scene_loaded(void) { g_skip_inval = 0; }
void xgl_draw_external(void) { g_last_vp = g_last_fp = NULL; g_last_glprog = -1; g_tslot_ok = 0; g_pmode = -1; fl_drop(); }

/* a quad over a pixel rectangle of the target (rows from the top), as clip-space float4s in this frame's scratch */
static const float *quad(int x, int y, int w, int h, float z)
{
    const float tw = (float)xgl_target_w(), th = (float)xgl_target_h();
    float *q = (float *)xgl_temp(4 * 16);
    if (!q) return NULL;
    const float x0 = (float)(2 * x) / tw - 1.0f, x1 = (float)(2 * (x + w)) / tw - 1.0f;
    const float y0 = 1.0f - (float)(2 * y) / th, y1 = 1.0f - (float)(2 * (y + h)) / th;
    const float v[16] = { x0, y0, z, 1.0f,  x1, y0, z, 1.0f,  x0, y1, z, 1.0f,  x1, y1, z, 1.0f };
    memcpy(q, v, sizeof v);
    return q;
}
static void quad_draw(const float *q)
{
    if (!q) return;
    prim_mode(SCE_GXM_PRIMITIVE_TRIANGLE_STRIP);    /* after a line / point draw: filled again */
    sceGxmSetVertexStream(gxm_context, 0, q);
    sceGxmDraw(gxm_context, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, g_seq, 4);
}

/* the scissor through the mask bit (vitaGL's update_scissor_test) */
static void scissor_pass(void)
{
    g_xdirty &= ~XD_SCISSOR;
    if (!g_clear_vp || !g_mask_fp || !g_seq) return;
    const int tw = xgl_target_w(), th = xgl_target_h();
    int rx = S.sc[0] < 0 ? 0 : S.sc[0], rw = S.sc[2], rh = S.sc[3], ry = th - S.sc[1] - S.sc[3];
    if (ry < 0) ry = 0;
    if (rx + rw > tw) rw = tw - rx;
    if (ry + rh > th) rh = th - ry;
    sceGxmSetRegionClip(gxm_context, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0, (unsigned)tw - 1u, (unsigned)th - 1u);
    send_viewport(1);
    sceGxmSetCullMode(gxm_context, SCE_GXM_CULL_NONE);
    send_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, 0);
    sceGxmSetFrontFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetVertexProgram(gxm_context, g_clear_vp);
    sceGxmSetFragmentProgram(gxm_context, g_mask_fp);
    if (!g_skip_inval && S.scissor) {          /* close every pixel */
        send_stencil(SCE_GXM_STENCIL_FUNC_NEVER, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0, 0);
        quad_draw(quad(0, 0, tw, th, 1.0f));
    }
    g_skip_inval = 0;
    send_stencil(SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0, 0, 0);
    if (!S.scissor) quad_draw(quad(0, 0, tw, th, 1.0f));      /* open them all */
    else if (rw > 0 && rh > 0) {                               /* open the rectangle */
        quad_draw(quad(rx, ry, rw, rh, 1.0f));
        sceGxmSetRegionClip(gxm_context, SCE_GXM_REGION_CLIP_OUTSIDE, (unsigned)rx, (unsigned)ry, (unsigned)(rx + rw - 1), (unsigned)(ry + rh - 1));
    }
    g_last_vp = g_last_fp = NULL;
    g_xdirty |= XD_DEPTH | XD_STENCIL | XD_CULL | XD_VIEWPORT;
}
static void scene_ready(void)
{
    xgl_scene();
    if (g_xdirty & XD_SCISSOR) scissor_pass();
}

void glClear(GLbitfield mask)
{
    scene_ready();
    if (!g_clear_vp || !g_clear_fp || !g_seq) return;
    send_viewport(1);
    sceGxmSetCullMode(gxm_context, SCE_GXM_CULL_NONE);
    send_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, S.depth_mask && (mask & GL_DEPTH_BUFFER_BIT));
    send_bias(0.0f, 0.0f);                    /* gxm23: the quad writes the clear depth as it is */
    if (mask & GL_STENCIL_BUFFER_BIT)
        send_stencil(SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                     0xFF, S.swmask, (uint8_t)S.clear_stencil);
    else
        send_stencil(SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0xFF, 0);
    const SceGxmFragmentProgramMode fm = (mask & GL_COLOR_BUFFER_BIT) ? SCE_GXM_FRAGMENT_PROGRAM_ENABLED : SCE_GXM_FRAGMENT_PROGRAM_DISABLED;
    sceGxmSetFrontFragmentProgramEnable(gxm_context, fm);
    sceGxmSetBackFragmentProgramEnable(gxm_context, fm);
    sceGxmSetVertexProgram(gxm_context, g_clear_vp);
    sceGxmSetFragmentProgram(gxm_context, g_clear_fp);
    void *ub = NULL;
    g_fl.ok = 0;                             /* C1: the clear's own reservation (a scene start's cut is still counted) */
    if (sceGxmReserveFragmentDefaultUniformBuffer(gxm_context, &ub) >= 0 && ub) sceGxmSetUniformDataF(ub, g_clear_col, 0, 4, S.clear_rgba);
    quad_draw(quad(0, 0, xgl_target_w(), xgl_target_h(), S.clear_depth * 2.0f - 1.0f));
    g_last_vp = g_last_fp = NULL;
    g_last_glprog = -1;
    g_xdirty |= XD_DEPTH | XD_STENCIL | XD_CULL | XD_VIEWPORT | XD_FRAGEN | XD_BIAS;
}

/* ---- draws ---- */
/* the vertex program for this layout: the last one this program drew with while the layout is the same (the layout
 * = per input: format | components << 8 | register << 16, and the stride) */
static SceGxmVertexProgram *vp_for(xgl_prog_t *p, uint32_t lay[][2], unsigned n)
{
    if (p->memo_vp && p->memo_n == n && eq_w(&p->memo_lay[0][0], &lay[0][0], n * 2u)) { g_vp_memo++; return (SceGxmVertexProgram *)p->memo_vp; }
    SceGxmVertexAttribute at[XGL_ATTRIBS];
    SceGxmVertexStream st[XGL_ATTRIBS];
    for (unsigned i = 0; i < n; ++i) {
        at[i].streamIndex = (unsigned short)i; at[i].offset = 0; at[i].format = (unsigned char)(lay[i][0] & 0xFF);
        at[i].componentCount = (unsigned char)((lay[i][0] >> 8) & 0xFF); at[i].regIndex = (unsigned short)(lay[i][0] >> 16);
        st[i].stride = (unsigned short)lay[i][1]; st[i].indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    }
    SceGxmVertexProgram *vp = vertex_program(p->vid, at, st, n);
    if (vp) { p->memo_vp = vp; p->memo_n = (uint8_t)n; memcpy(p->memo_lay, lay, n * sizeof lay[0]); }
    return vp;
}
/* the fragment program for the blend and colour mask now (GL state): the program's last one while they are the same */
static SceGxmFragmentProgram *fp_for(xgl_prog_t *p)
{
    const uint32_t bkey = blend_key();
    if (p->memo_fp && p->memo_bkey == bkey) { g_fp_memo++; return (SceGxmFragmentProgram *)p->memo_fp; }
    SceGxmFragmentProgram *fp = fragment_program(p->fid, p->vgxp, bkey);
    if (fp) { p->memo_fp = fp; p->memo_bkey = bkey; }
    return fp;
}
/* the program's samplers from their texture units; a slot whose descriptor is what GXM has already is left */
static void bind_textures(const xgl_prog_t *p)
{
    for (unsigned s = 0; s < p->n_samp; ++s) {
        const xgl_unif_t *u = &p->unif[p->samp[s]];
        const SceGxmTexture *tx = &g_xtex[g_xunit_tex[u->unit][u->cube]].gxm;
        const uint32_t bit = 1u << (u->res & 31u);
        if ((g_tslot_ok & bit) && eq_w(g_tslot[u->res], (const uint32_t *)tx, 4u)) { g_tex_kept++; continue; }
        sceGxmSetFragmentTexture(gxm_context, u->res, tx);
        memcpy(g_tslot[u->res], tx, 16); g_tslot_ok |= bit; g_tex_sent++;
    }
}
static void draw(GLenum mode, uint32_t count, const uint16_t *idx, int first)
{
    if (!count) return;
    xgl_prog_t *p = g_xcur_prog && g_xcur_prog < XGL_PROGRAMS && g_xprog[g_xcur_prog].linked ? &g_xprog[g_xcur_prog] : NULL;
    if (!p) { XONCE("a draw without a linked program\n"); g_dropped++; return; }
    SceGxmPrimitiveType prim;
    switch (mode) {
    case GL_TRIANGLES: prim = SCE_GXM_PRIMITIVE_TRIANGLES; break;
    case GL_TRIANGLE_STRIP: prim = SCE_GXM_PRIMITIVE_TRIANGLE_STRIP; break;
    case GL_TRIANGLE_FAN: prim = SCE_GXM_PRIMITIVE_TRIANGLE_FAN; break;
    case GL_LINES: case GL_LINE_STRIP: prim = SCE_GXM_PRIMITIVE_LINES; break;
    case GL_POINTS: prim = SCE_GXM_PRIMITIVE_POINTS; break;
    default: XONCE("draw mode 0x%X\n", mode); g_dropped++; return;
    }
    uint64_t xt = dpl_gxm_prof && !(g_xt_seq++ % XT_EVERY) ? sceKernelGetProcessTimeWide() : 0;   /* gxm63 (C): profiler on only */
#define XT(k_) do { if (xt) { uint64_t n_ = sceKernelGetProcessTimeWide(); g_xt[k_] += n_ - xt; xt = n_; } } while (0)
    scene_ready();
    VIS_HOOK();
    send_state();
    if (g_no_polys && prim != SCE_GXM_PRIMITIVE_LINES && prim != SCE_GXM_PRIMITIVE_POINTS) return;
    XT(XT_STATE);

    /* the inputs: one stream each; the layout (format, components, register, stride) as two words an input */
    uint32_t lay[XGL_ATTRIBS][2];
    const void *sp[XGL_ATTRIBS];
    const unsigned n = p->n_in;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned g = p->in_gl[i];
        SceGxmAttributeFormat fmt; unsigned bytes, comps, stride;
        const uint8_t *base;
        if (A[g].on && attr_format(A[g].type, A[g].norm, &fmt, &bytes) && A[g].size >= 1 && A[g].size <= 4) {
            comps = A[g].size;
            stride = A[g].stride ? A[g].stride : comps * bytes;
            if (A[g].buf) base = (const uint8_t *)g_bufptr[A[g].buf] + A[g].off;
            else { base = (const uint8_t *)A[g].off; XONCE("a vertex input from a client pointer (not GPU memory)\n"); }
            if (!idx) base += (size_t)first * stride;
            if ((((uintptr_t)base) & 3u) || (stride & 3u)) XONCE("a vertex input off 4-byte alignment (GXM may misread it)\n");
        } else {
            float *v = (float *)xgl_temp(16);
            if (!v) { g_dropped++; return; }
            memcpy(v, A[g].v, 16);
            fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32; comps = 4; stride = 0; base = (const uint8_t *)v;
        }
        lay[i][0] = (uint32_t)fmt | comps << 8 | (uint32_t)p->in_reg[i] << 16;
        lay[i][1] = stride;
        sp[i] = base;
    }
    SceGxmVertexProgram *vp = vp_for(p, lay, n);
    SceGxmFragmentProgram *fp = fp_for(p);
    if (!vp || !fp) { g_dropped++; return; }

    /* the indices */
    const uint16_t *ib;
    if (mode == GL_LINE_STRIP) {
        if (count < 2) return;
        uint16_t *l = (uint16_t *)xgl_temp((count - 1u) * 4u);
        if (!l) { g_dropped++; return; }
        for (uint32_t i = 0; i + 1 < count; ++i) { l[2 * i] = idx ? idx[i] : (uint16_t)i; l[2 * i + 1] = idx ? idx[i + 1] : (uint16_t)(i + 1); }
        ib = l; count = (count - 1u) * 2u;
    } else if (idx) ib = idx;
    else {
        if (count > 65536u) { XONCE("glDrawArrays of %u vertices\n", count); g_dropped++; return; }
        ib = g_seq;
    }
    XT(XT_INPUTS);

    /* programs, then their default uniform buffers (a reservation is sized by the bound program) - new ones only
     * when the program or a value changed (glUniform* leaves unchanged values clean) */
    if (vp != g_last_vp) { sceGxmSetVertexProgram(gxm_context, vp); g_last_vp = vp; p->vdirty = 1; }
    if (fp != g_last_fp) { sceGxmSetFragmentProgram(gxm_context, fp); g_last_fp = fp; p->fdirty = 1; }
    if ((int)g_xcur_prog != g_last_glprog) { p->vdirty = p->fdirty = 1; g_last_glprog = (int)g_xcur_prog; }
    if (p->vdirty) {
        void *ub = NULL;
        if (p->vbuf_size && sceGxmReserveVertexDefaultUniformBuffer(gxm_context, &ub) >= 0 && ub) {
            memcpy(ub, p->vbuf, p->vbuf_size); g_vup++; g_up_bytes += p->vbuf_size;
        }
        p->vdirty = 0;
    }
    if (p->fdirty) {
        void *ub = NULL;
        if (p->fbuf_size) fl_drop();          /* C1: the executor's kept buffer is not GXM's any more */
        if (p->fbuf_size && sceGxmReserveFragmentDefaultUniformBuffer(gxm_context, &ub) >= 0 && ub) {
            memcpy(ub, p->fbuf, p->fbuf_size); g_fup++; g_up_bytes += p->fbuf_size;
        }
        p->fdirty = 0;
    }
    XT(XT_UNIF);
    bind_textures(p);
    for (unsigned i = 0; i < n; ++i) sceGxmSetVertexStream(gxm_context, i, sp[i]);
    XT(XT_TEX);
    prim_mode(prim);
    int r = sceGxmDraw(gxm_context, prim, SCE_GXM_INDEX_FORMAT_U16, ib, count);
    if (r < 0) XONCE("sceGxmDraw 0x%08X\n", (unsigned)r);
    XT(XT_DRAW);
    if (xt) g_xt_n++;
#undef XT
    g_draws++;
}
void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (count <= 0) return;
    draw(mode, (uint32_t)count, NULL, first);
}
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices)
{
    if (count <= 0) return;
    const uint16_t *ib;
    if (type == GL_UNSIGNED_SHORT) {
        if (g_elem_buf) ib = (const uint16_t *)((const uint8_t *)g_bufptr[g_elem_buf] + (uintptr_t)indices);
        else {                                /* client memory (the record): copied where the GPU reads it this frame */
            uint16_t *t = (uint16_t *)xgl_temp((uint32_t)count * 2u);
            if (!t) { g_dropped++; return; }
            memcpy(t, indices, (size_t)count * 2u);
            ib = t;
        }
    } else if (type == GL_UNSIGNED_BYTE) {
        const uint8_t *s = g_elem_buf ? (const uint8_t *)g_bufptr[g_elem_buf] + (uintptr_t)indices : (const uint8_t *)indices;
        uint16_t *t = (uint16_t *)xgl_temp((uint32_t)count * 2u);
        if (!t) { g_dropped++; return; }
        for (GLsizei i = 0; i < count; ++i) t[i] = s[i];
        ib = t;
    } else { XONCE("glDrawElements index type 0x%X\n", type); g_dropped++; return; }
    draw(mode, (uint32_t)count, ib, 0);
}

/* ---- the direct executor (xgl_direct.h): a recorded draw without the GL calls ---- */
static void dmap_find(const xgl_prog_t *p, xgl_dmap_t *m, int vert, const char *name, unsigned *found)
{
    memset(m, 0, sizeof *m);
    for (unsigned i = 0; i < p->n_unif; ++i) {
        const xgl_unif_t *u = &p->unif[i];
        if (u->sampler || (int)u->vert != vert || strcmp(sceGxmProgramParameterGetName(u->p), name)) continue;
        m->p = u->p; m->off = u->off; m->cap = u->cap; m->f32 = u->f32; m->ok = 1;
        ++*found;
        return;
    }
}
static void dmap_make(xgl_prog_t *p)
{
    unsigned fv = 0, ff = 0, nv = 0, nf = 0;
    dmap_find(p, &p->d_c, 1, "c", &fv);
    dmap_find(p, &p->d_zc, 1, "xv_zc", &fv);
    dmap_find(p, &p->d_psc, 0, "psc", &ff);
    dmap_find(p, &p->d_fog, 0, "xv_fogcolor", &ff);
    dmap_find(p, &p->d_fogp, 0, "xv_fogp", &ff);
    dmap_find(p, &p->d_atest, 0, "xv_atest", &ff);
    dmap_find(p, &p->d_rect, 0, "xv_rect", &ff);
    for (unsigned i = 0; i < p->n_unif; ++i) if (!p->unif[i].sampler) { if (p->unif[i].vert) nv++; else nf++; }
    p->full_v = fv == nv; p->full_f = ff == nf;
    if (!p->full_v || !p->full_f) {
        static unsigned logs;
        if (logs++ < 8) XLOG("direct executor: program %u has default uniforms beyond the record's (vertex %u of %u, fragment %u of %u): "
                             "their per-program values are copied in first\n", (unsigned)(p - g_xprog), fv, nv, ff, nf);
    }
    p->dmap_done = 1;
}
static void dput(uint8_t *buf, uint32_t size, const xgl_dmap_t *m, const float *v, unsigned comps)
{
    if (!m->ok || !v || !comps) return;
    if (comps > m->cap) comps = m->cap;
    if (m->f32 && m->off + comps * 4u <= size) memcpy(buf + m->off, v, comps * 4u);
    else sceGxmSetUniformDataF(buf, m->p, 0, comps, v);
}
static unsigned g_direct, g_direct_no;
uint8_t xgl_drew;                             /* gxm69 (xgl_direct.h) */
int xgl_exec_draw(const xgl_direct_t *d)
{
    xgl_prog_t *p = d->prog && d->prog < XGL_PROGRAMS && g_xprog[d->prog].linked ? &g_xprog[d->prog] : NULL;
    if (!p || !d->count) { g_direct_no++; return 0; }
    if (!p->dmap_done) dmap_make(p);
    uint64_t xt = dpl_gxm_prof && !(g_xt_seq++ % XT_EVERY) ? sceKernelGetProcessTimeWide() : 0;   /* gxm63 (C): the direct executor's split, profiler on only */
#define XT(k_) do { if (xt) { uint64_t n_ = sceKernelGetProcessTimeWide(); g_xt[k_] += n_ - xt; xt = n_; } } while (0)
    scene_ready();
    VIS_HOOK();
    send_state();
    if (g_no_polys && d->prim != SCE_GXM_PRIMITIVE_LINES && d->prim != SCE_GXM_PRIMITIVE_POINTS) return 1;
    XT(XT_STATE);

    /* the program's inputs from the record's (by GL index); one it does not give reads (0, 0, 0, 1) */
    uint8_t map[XGL_ATTRIBS];
    memset(map, 0xFF, sizeof map);
    for (unsigned k = 0; k < d->n_in && k < 16; ++k) if (d->in[k].gl < XGL_ATTRIBS) map[d->in[k].gl] = (uint8_t)k;
    uint32_t lay[XGL_ATTRIBS][2];
    const void *sp[XGL_ATTRIBS];
    const unsigned n = p->n_in;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned k = map[p->in_gl[i]];
        if (k != 0xFF && d->in[k].stride) {
            lay[i][0] = (uint32_t)d->in[k].fmt | (uint32_t)d->in[k].comps << 8 | (uint32_t)p->in_reg[i] << 16;
            lay[i][1] = d->in[k].stride;
            sp[i] = d->in[k].ptr;
        } else {
            static const float dflt[4] = { 0, 0, 0, 1 };
            float *v = (float *)xgl_temp(16);
            if (!v) { g_dropped++; return 1; }
            memcpy(v, k != 0xFF && d->in[k].ptr ? d->in[k].ptr : dflt, 16);
            lay[i][0] = (uint32_t)SCE_GXM_ATTRIBUTE_FORMAT_F32 | 4u << 8 | (uint32_t)p->in_reg[i] << 16;
            lay[i][1] = 0;
            sp[i] = v;
        }
    }
    SceGxmVertexProgram *vp = vp_for(p, lay, n);
    SceGxmFragmentProgram *fp = fp_for(p);
    if (!vp || !fp) { g_direct_no++; return 0; }
    const uint16_t *ib;
    if (d->idx) ib = d->idx;
    else if (d->idx_copy) {
        uint16_t *t = (uint16_t *)xgl_temp(d->count * 2u);
        if (!t) { g_dropped++; return 1; }
        memcpy(t, d->idx_copy, (size_t)d->count * 2u);
        ib = t;
    } else {
        if (d->count > 65536u) { g_direct_no++; return 0; }
        ib = g_seq;
    }
    XT(XT_INPUTS);

    const int fl_cut = g_fl.cut;              /* C1: invalidated by a scene start only (before this draw's own bind) */
    if (vp != g_last_vp) { sceGxmSetVertexProgram(gxm_context, vp); g_last_vp = vp; }
    if (fp != g_last_fp) { sceGxmSetFragmentProgram(gxm_context, fp); g_last_fp = fp; g_fl.ok = 0; }
    if (p->vbuf_size) {                       /* the record's constants straight into GXM's buffer */
        void *ub = NULL;
        const int ures = sceGxmReserveVertexDefaultUniformBuffer(gxm_context, &ub) >= 0 && ub;
        if (xt && dpl_gxm_prof) XT(XT_URES);  /* gxm50: the reservation apart from the copy (profiler on: one more clock read) */
        if (ures) {
            if (!p->full_v) memcpy(ub, p->vbuf, p->vbuf_size);
            dput((uint8_t *)ub, p->vbuf_size, &p->d_c, d->c, d->c_n > 0 ? (unsigned)d->c_n * 4u : 0u);
            dput((uint8_t *)ub, p->vbuf_size, &p->d_zc, d->zc, 4);
            g_vup++; g_up_bytes += p->d_c.ok && d->c_n > 0 ? (uint32_t)d->c_n * 16u : 0u;
        }
    }
    XT(XT_UNIF);                              /* vertex uniforms; the fragment ones apart (XT_FUNIF, C1) */
    if (p->fbuf_size) {
        /* C1: this draw's fragment values (what dput writes: a value given and a uniform found) */
        const uint8_t has = (uint8_t)((p->d_psc.ok && d->psc ? 1u : 0u) | (p->d_fog.ok && d->fog ? 2u : 0u)
                          | (p->d_fogp.ok && d->fogp ? 4u : 0u) | (p->d_atest.ok && d->atest ? 8u : 0u) | (p->d_rect.ok && d->rect ? 16u : 0u));
        int same = 0;
        if (xgl_freuse && p->full_f && g_fl.fp == fp && g_fl.size == p->fbuf_size && g_fl.has == has)
            same = (!(has & 1u) || eq_16n(g_fl.psc, d->psc, 288u)) && (!(has & 2u) || eq_16n(g_fl.fog, d->fog, 16u))
                && (!(has & 4u) || eq_16n(g_fl.fogp, d->fogp, 16u)) && (!(has & 8u) || eq_16n(g_fl.atest, d->atest, 16u))
                && (!(has & 16u) || eq_16n(g_fl.rect, d->rect, 64u));
        if (same && g_fl.ok) g_fsame++;
        else if (same && fl_cut) g_fscene++;  /* equal, but a scene started in between: not kept (by design) */
        if (same && g_fl.ok && xgl_freuse == 1) g_fkept++;
        else {
            void *ub = NULL;
            if (sceGxmReserveFragmentDefaultUniformBuffer(gxm_context, &ub) >= 0 && ub) {
                if (!p->full_f) memcpy(ub, p->fbuf, p->fbuf_size);
                dput((uint8_t *)ub, p->fbuf_size, &p->d_psc, d->psc, 18u * 4u);
                dput((uint8_t *)ub, p->fbuf_size, &p->d_fog, d->fog, 4);
                dput((uint8_t *)ub, p->fbuf_size, &p->d_fogp, d->fogp, 4);
                dput((uint8_t *)ub, p->fbuf_size, &p->d_atest, d->atest, 4);
                dput((uint8_t *)ub, p->fbuf_size, &p->d_rect, d->rect, 16);
                g_fup++; g_up_bytes += 18u * 16u;
                if (xgl_freuse == 2 && same && g_fl.ok && g_fl.ub && memcmp(ub, g_fl.ub, p->fbuf_size)) {
                    g_fbad++;                 /* VERIFY: ON would have drawn with different uniform bytes */
                    if (g_fbad_logged++ < 8) XFAIL("FRAGMENT UNIFORM REUSE verify: program %u, %u bytes differ from the kept buffer "
                                                   "with equal record values (has %X)\n", (unsigned)(p - g_xprog), (unsigned)p->fbuf_size, has);
                }
                if (xgl_freuse && p->full_f) {   /* kept: this buffer is GXM's until the next bind / reservation / scene */
                    if (has & 1u) memcpy(g_fl.psc, d->psc, 288u);
                    if (has & 2u) memcpy(g_fl.fog, d->fog, 16u);
                    if (has & 4u) memcpy(g_fl.fogp, d->fogp, 16u);
                    if (has & 8u) memcpy(g_fl.atest, d->atest, 16u);
                    if (has & 16u) memcpy(g_fl.rect, d->rect, 64u);
                    g_fl.has = has; g_fl.fp = fp; g_fl.ub = ub; g_fl.size = p->fbuf_size; g_fl.ok = 1; g_fl.cut = 0;
                } else fl_drop();
            } else fl_drop();
        }
    } else fl_drop();                         /* a program without fragment uniforms: nothing of ours stays bound */
    g_last_glprog = -1;                       /* the GL path uploads its own copy again at its next draw */
    XT(XT_FUNIF);
    bind_textures(p);
    for (unsigned i = 0; i < n; ++i) sceGxmSetVertexStream(gxm_context, i, sp[i]);
    XT(XT_TEX);
    prim_mode((SceGxmPrimitiveType)d->prim);
    int r = sceGxmDraw(gxm_context, (SceGxmPrimitiveType)d->prim, SCE_GXM_INDEX_FORMAT_U16, ib, d->count);
    if (r < 0) XONCE("sceGxmDraw (direct) 0x%08X\n", (unsigned)r);
    XT(XT_DRAW);
    if (xt) g_xt_n++;
#undef XT
    g_draws++; g_direct++; xgl_drew = 1;
    return 1;
}
/* gxm69 (DRAW SERIES VERIFY): what GXM has bound against what a full draw would bind now (the texture units: bound again by the caller) */
unsigned xgl_more_chk, xgl_more_bad;          /* members and differences so far (the 5 s line, gxm/series.inc) */
static __attribute__((noinline)) void more_check(const xgl_prog_t *p, const xgl_direct_t *d)
{
    static unsigned told;
    const char *why = NULL;
    for (unsigned s = 0; s < p->n_samp; ++s) {
        const xgl_unif_t *u = &p->unif[p->samp[s]];
        if (!(g_tslot_ok & (1u << (u->res & 31u))) || !eq_w(g_tslot[u->res], (const uint32_t *)&g_xtex[g_xunit_tex[u->unit][u->cube]].gxm, 4u)) why = "a texture";
    }
    if (((g_fl.has & 1u) && !eq_16n(g_fl.psc, d->psc, 288u)) || ((g_fl.has & 2u) && !eq_16n(g_fl.fog, d->fog, 16u)) || ((g_fl.has & 4u) && !eq_16n(g_fl.fogp, d->fogp, 16u))
        || ((g_fl.has & 8u) && !eq_16n(g_fl.atest, d->atest, 16u)) || ((g_fl.has & 16u) && !eq_16n(g_fl.rect, d->rect, 64u))) why = "fragment values";
    xgl_more_chk++;
    if (!why) return;
    xgl_more_bad++;
    if (told++ < 16) XFAIL("draw series verify, GPU layer: a member would be drawn with other %s than its own (program %u)\n", why, (unsigned)(p - g_xprog));
}
/* gxm69 DRAW SERIES (gxm/series.inc): a later member of a run, right after a draw of the same run reached sceGxmDraw (xgl_drew): the same program, render state, textures and
 * fragment values, nothing set since. Only its inputs, vertex uniforms and indices are new. 1: as xgl_exec_draw's 1. 0: not like that (a scene started, state to send, the
 * kept fragment buffer gone, REUSE not 1 ...): nothing was changed, the caller uses xgl_exec_draw. A function of its own, so a draw outside a series costs what it did. */
int xgl_more_tex;                             /* gxm80 SERIES TEXTURE (gxm/series.inc): 1 = the caller bound a texture since the draw before; the texture slots are sent again
                                               * (bind_textures sends only what changed). The render thread's own word: set and cleared around the call */
int xgl_exec_more(const xgl_direct_t *d, int check)
{
    xgl_prog_t *p = d->prog && d->prog < XGL_PROGRAMS && g_xprog[d->prog].linked ? &g_xprog[d->prog] : NULL;
    if (!p || !d->count || !p->dmap_done || !p->vbuf_size || xgl_freuse != 1 || (!d->idx && !d->idx_copy)) return 0;
    scene_ready();
    VIS_HOOK();
    if ((g_xdirty & (XD_DEPTH | XD_STENCIL | XD_CULL | XD_VIEWPORT | XD_FRAGEN | XD_BIAS)) || g_no_polys) return 0;   /* send_state's six */
    uint8_t map[XGL_ATTRIBS];
    memset(map, 0xFF, sizeof map);
    for (unsigned k = 0; k < d->n_in && k < 16; ++k) if (d->in[k].gl < XGL_ATTRIBS) map[d->in[k].gl] = (uint8_t)k;
    uint32_t lay[XGL_ATTRIBS][2];
    const void *sp[XGL_ATTRIBS];
    const unsigned n = p->n_in;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned k = map[p->in_gl[i]];
        if (k != 0xFF && d->in[k].stride) {
            lay[i][0] = (uint32_t)d->in[k].fmt | (uint32_t)d->in[k].comps << 8 | (uint32_t)p->in_reg[i] << 16;
            lay[i][1] = d->in[k].stride;
            sp[i] = d->in[k].ptr;
        } else {
            static const float dflt[4] = { 0, 0, 0, 1 };
            float *v = (float *)xgl_temp(16);
            if (!v) { g_dropped++; return 1; }
            memcpy(v, k != 0xFF && d->in[k].ptr ? d->in[k].ptr : dflt, 16);
            lay[i][0] = (uint32_t)SCE_GXM_ATTRIBUTE_FORMAT_F32 | 4u << 8 | (uint32_t)p->in_reg[i] << 16;
            lay[i][1] = 0;
            sp[i] = v;
        }
    }
    const SceGxmVertexProgram *vp = vp_for(p, lay, n);
    const SceGxmFragmentProgram *fp = fp_for(p);
    if (!vp || !fp || vp != g_last_vp || fp != g_last_fp || !g_fl.ok || g_fl.fp != fp) return 0;
    if (xgl_more_tex) bind_textures(p);          /* gxm80: before VERIFY's look at the slots */
    if (check) more_check(p, d);
    const uint16_t *ib = d->idx;
    if (!ib) {
        uint16_t *t = (uint16_t *)xgl_temp(d->count * 2u);
        if (!t) { g_dropped++; return 1; }
        memcpy(t, d->idx_copy, (size_t)d->count * 2u);
        ib = t;
    }
    void *ub = NULL;
    if (sceGxmReserveVertexDefaultUniformBuffer(gxm_context, &ub) >= 0 && ub) {
        if (!p->full_v) memcpy(ub, p->vbuf, p->vbuf_size);
        dput((uint8_t *)ub, p->vbuf_size, &p->d_c, d->c, d->c_n > 0 ? (unsigned)d->c_n * 4u : 0u);
        dput((uint8_t *)ub, p->vbuf_size, &p->d_zc, d->zc, 4);
        g_vup++; g_up_bytes += p->d_c.ok && d->c_n > 0 ? (uint32_t)d->c_n * 16u : 0u;
    }
    g_fsame++; g_fkept++; if (!xgl_more_tex) g_tex_kept += p->n_samp;   /* the fragment buffer and the textures stay as they are bound (gxm80: bind_textures counted them) */
    for (unsigned i = 0; i < n; ++i) sceGxmSetVertexStream(gxm_context, i, sp[i]);
    prim_mode((SceGxmPrimitiveType)d->prim);
    int r = sceGxmDraw(gxm_context, (SceGxmPrimitiveType)d->prim, SCE_GXM_INDEX_FORMAT_U16, ib, d->count);
    if (r < 0) XONCE("sceGxmDraw (series) 0x%08X\n", (unsigned)r);
    g_draws++; g_direct++;
    return 1;
}

/* ---- the direct path's entry (dpl_gxd.inc): the scene, the scissor and the state as a draw would have them,
 * then whatever it binds is not ours any more ---- */
void vglDirectBeginScene(void)
{
    scene_ready();
    VIS_HOOK();
    send_state();
    xgl_draw_external();
}

/* the 5 s line (called from dpl_gxd.inc's gxd_report through a weak reference) */
void xgl_prog_stats(unsigned *hits, unsigned *writes, unsigned *compiles);
void xgl_pack_stats(unsigned *hits, unsigned *misses);
void xgl_psfast_stats(unsigned *compiled, unsigned *failed, unsigned *reg_fast, unsigned *reg_full);   /* gxm92 (xgl_prog.c) */
void xgl_report(double fr)
{
    unsigned hits, writes, compiles, pack, missed;
    xgl_prog_stats(&hits, &writes, &compiles);
    xgl_pack_stats(&pack, &missed);
    XLOG("  GPU layer (no vitaGL): %.1f draws a frame, %.1f dropped; %u vertex / %u fragment programs patched; shaders from "
         "the pack %u (%u not in it), the cache %u, compiled %u (%u saved); free CDRAM %u KB, RAM %u KB\n", fr > 0 ? g_draws / fr : 0.0,
         fr > 0 ? g_dropped / fr : 0.0, g_vpc_n, g_fpc_n, pack, missed, hits, compiles, writes, (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10),
         (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10));
    {   /* gxm92 PIXEL SHADERS FAST: printed when a count changes (the renderer's line has the draws by set) */
        static unsigned last[4];
        unsigned m[4];
        xgl_psfast_stats(&m[0], &m[1], &m[2], &m[3]);
        if ((m[0] | m[1] | m[2]) && memcmp(m, last, sizeof m)) {
            memcpy(last, m, sizeof last);
            XLOG("  GPU layer: PIXEL SHADERS FAST (gxm92): fast pixel programs compiled %u, failed %u; fragment shaders registered "
                 "fast %u, full precision %u (since boot)\n", m[0], m[1], m[2], m[3]);
        }
    }
    {   /* gxm58 (B2's 4th item): the shader patcher's own memory - fixed at boot, 1 MB each of buffer, vertex USSE and fragment
         * USSE (xgl_core.c, from the RAM pool before play), plus its host side (malloc). Programs patched live there, never in
         * the RAM pool's free part; a packed set next to its OFF twins grows only these. Printed when it changes. When one is
         * full, sceGxmShaderPatcherCreate*Program fails: "[fail] ... program patch 0x...", and that draw is dropped. */
        static unsigned last[4];
        const unsigned m[4] = { sceGxmShaderPatcherGetBufferMemAllocated(gxm_shader_patcher) >> 10,
                                sceGxmShaderPatcherGetVertexUsseMemAllocated(gxm_shader_patcher) >> 10,
                                sceGxmShaderPatcherGetFragmentUsseMemAllocated(gxm_shader_patcher) >> 10,
                                sceGxmShaderPatcherGetHostMemAllocated(gxm_shader_patcher) >> 10 };
        if (memcmp(m, last, sizeof m)) {
            memcpy(last, m, sizeof last);
            XLOG("  GPU layer: shader patcher memory (gxm58): buffer %u KB, vertex USSE %u KB, fragment USSE %u KB (of 1024 each); "
                 "host %u KB; %u vertex / %u fragment programs patched\n", m[0], m[1], m[2], m[3], g_vpc_n, g_fpc_n);
        }
    }
    if (fr > 0 && (g_xt_n || g_vup || g_fup || g_tex_sent || g_tex_kept)) {   /* gxm63: the counts print with the profiler off too */
        const double k = g_xt_n ? (double)g_xt_n : 1.0;   /* us a draw, from the timed ones (gxm63: none timed = the us fields 0.00) */
        XLOG("  GPU layer submit (1 in %u timed, us a draw): scene+state %.2f, inputs+programs %.2f, uniforms %.2f (direct: vertex; fragment %.2f), textures+streams %.2f, "
             "draw call %.2f; a frame: %.1f vertex / %.1f fragment uniform uploads (%.0f KB), programs reused %.1f / %.1f, "
             "textures sent %.1f kept %.1f\n", XT_EVERY, g_xt[XT_STATE] / k, g_xt[XT_INPUTS] / k, (g_xt[XT_UNIF] + g_xt[XT_URES]) / k,
             g_xt[XT_FUNIF] / k, g_xt[XT_TEX] / k,
             g_xt[XT_DRAW] / k, g_vup / fr, g_fup / fr, (double)g_up_bytes / 1024.0 / fr, g_vp_memo / fr, g_fp_memo / fr,
             g_tex_sent / fr, g_tex_kept / fr);   /* gxm50: "uniforms" = reserve + copy (XT_URES stays 0 with the profiler off) */
        if (g_xt[XT_URES])                    /* gxm50: blocks the profiler timed */
            XLOG("  GPU layer vertex uniforms (gxm50, RENDER THREAD PROFILER on; 1 in %u timed, us a draw, one clock read each): "
                 "reserve %.2f, copy %.2f\n", XT_EVERY, g_xt[XT_URES] / k, g_xt[XT_UNIF] / k);
    }
    if (g_direct || g_direct_no)
        XLOG("  GPU layer direct executor: %.1f draws a frame, %.1f left to the caller; FRAGMENT UNIFORM REUSE %d: equal to the "
             "bound buffer %.1f a frame, kept %.1f, equal after a scene start %.1f; verify mismatches %u\n",
             fr > 0 ? g_direct / fr : 0.0, fr > 0 ? g_direct_no / fr : 0.0, xgl_freuse, fr > 0 ? g_fsame / fr : 0.0,
             fr > 0 ? g_fkept / fr : 0.0, fr > 0 ? g_fscene / fr : 0.0, g_fbad);
    g_fsame = g_fkept = g_fscene = g_fbad = 0;
    if (g_lines || g_points)                  /* drawn in LINE / POINT polygon mode (the car-contact sparks) */
        XLOG("  GPU layer: line draws %u, point draws %u in 5 s\n", g_lines, g_points);
    g_lines = g_points = 0;
    g_direct = g_direct_no = 0;
    memset(g_xt, 0, sizeof g_xt);
    g_xt_n = g_vup = g_fup = g_vp_memo = g_fp_memo = g_tex_sent = g_tex_kept = 0; g_up_bytes = 0;
    g_draws = g_dropped = 0;
}
