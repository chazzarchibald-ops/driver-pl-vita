/* dpl_gxd.inc - the direct GXM draw path (included by dpl_render_vgl.c next to exec_draw).
 *
 * THUG's hybrid (github.com/iwannagooutside/thug-vita-port, Code/Gfx/Vita/p_shader_decor.cpp; ideas only, no code):
 * vitaGL keeps the GPU's set-up, the display, the framebuffers, the shader compiler and the port's own drawing (the
 * clears, the present, the menu text), and the game's draws go to GXM directly - their programs patched and bound
 * here, their uniforms written into GXM's default uniform buffers, their textures and vertex streams set, and
 * sceGxmDraw - instead of through glDraw*, which per draw re-validates vitaGL's whole state machine (its texture
 * samplers, a vertex layout cache, a scan of the indices for the highest one, the uniform copies).
 *
 * vitaGL needs no telling: it sends the depth, stencil, cull, viewport and scissor state to GXM when the GL call is
 * made (state_apply still makes them), and binds its programs, uniform buffers, textures and streams again at each
 * of its own draws. The compiled programs, the scene's start and the per-frame memory come from vitaGL through four
 * small exports (tools/vitagl_patches/0002-direct-gxm-exports.patch).
 *
 * A draw this path does not handle (a line strip, an attribute GXM cannot read where it is, a blend factor GXM has
 * no form for) goes through vitaGL as before; the 5 s stats count both. rtrig.txt gxd=0 / the menu's DRAW PATH. */

extern SceGxmContext *gxm_context;                 /* vitaGL's (gxm.c) */
extern SceGxmShaderPatcher *gxm_shader_patcher;

/* The no-vitaGL build's GPU layer (dpl/gxm/xgl_*.c) has its own direct executor: a draw goes there as a plain
 * description (gxd_xgl below), sharing the layer's program memos, texture-slot shadow and render state. Weak: a
 * vitaGL build has no such function and keeps this file's own direct path. With the layer, GXM direct is the default. */
#include "gxm/xgl_direct.h"
#pragma weak xgl_exec_draw

static int g_gxd = 0;                              /* the menu's DRAW PATH (0 vitaGL, 1 GXM direct) */
__attribute__((constructor)) static void gxd_default(void) { if (xgl_exec_draw) g_gxd = 1; }
static unsigned g_gxd_draws, g_gxd_fallback[8];    /* this stats period: direct, and why not */
enum { GXF_PROG, GXF_ATTR, GXF_PRIM, GXF_BLEND, GXF_VPATCH, GXF_FPATCH, GXF_INDEX, GXF_N };

/* what a linked GL program gives the direct path: its shaders, and where its uniforms, inputs and samplers are */
typedef struct {
    int state;                                     /* 0 not looked at, 1 usable, -1 not (always vitaGL) */
    SceGxmShaderPatcherId vid, fid;
    const SceGxmProgram *vgxp, *fgxp;
    const SceGxmProgramParameter *u_c, *u_zc, *u_psc, *u_fog, *u_fogp, *u_atest, *u_rect;
    int vbuf, fbuf;                                /* default uniform buffers to reserve */
    signed char reg[16];                           /* xinN -> its resource index, -1 not an input */
    signed char unit[4];                           /* texN -> its texture unit, -1 not sampled */
    uint8_t cube[4];
} gxd_prog_t;
#define GXD_PROGS 4096                             /* GL program names */
static gxd_prog_t *g_gxd_prog;

static const gxd_prog_t *gxd_prog(GLuint name)
{
    if (!g_gxd_prog) g_gxd_prog = (gxd_prog_t *)calloc(GXD_PROGS, sizeof *g_gxd_prog);
    if (!g_gxd_prog || !name || name >= GXD_PROGS) return NULL;
    gxd_prog_t *g = &g_gxd_prog[name];
    if (g->state) return g->state > 0 ? g : NULL;
    g->state = -1;
    if (!vglDirectGetProgram(name, &g->vid, &g->vgxp, &g->fid, &g->fgxp)) {
        RONCE("gxd: a program without its compiled shaders: it stays with vitaGL\n");
        return NULL;
    }
    g->u_c = sceGxmProgramFindParameterByName(g->vgxp, "c");
    g->u_zc = sceGxmProgramFindParameterByName(g->vgxp, "xv_zc");
    g->u_psc = sceGxmProgramFindParameterByName(g->fgxp, "psc");
    g->u_fog = sceGxmProgramFindParameterByName(g->fgxp, "xv_fogcolor");
    g->u_fogp = sceGxmProgramFindParameterByName(g->fgxp, "xv_fogp");
    g->u_atest = sceGxmProgramFindParameterByName(g->fgxp, "xv_atest");
    g->u_rect = sceGxmProgramFindParameterByName(g->fgxp, "xv_rect");
    g->vbuf = sceGxmProgramGetDefaultUniformBufferSize(g->vgxp) > 0;
    g->fbuf = sceGxmProgramGetDefaultUniformBufferSize(g->fgxp) > 0;
    for (int r = 0; r < 16; ++r) {
        char nm[8]; snprintf(nm, sizeof nm, "xin%d", r);
        const SceGxmProgramParameter *a = sceGxmProgramFindParameterByName(g->vgxp, nm);
        g->reg[r] = a ? (signed char)sceGxmProgramParameterGetResourceIndex(a) : -1;
    }
    for (int t = 0; t < 4; ++t) {
        char nm[8]; snprintf(nm, sizeof nm, "tex%d", t);
        const SceGxmProgramParameter *s = sceGxmProgramFindParameterByName(g->fgxp, nm);
        g->unit[t] = s ? (signed char)sceGxmProgramParameterGetResourceIndex(s) : -1;
        g->cube[t] = s ? (uint8_t)(sceGxmProgramParameterIsSamplerCube(s) != 0) : 0;
    }
    g->state = 1;
    return g;
}

/* patched programs, remembered: a vertex program per (shader, input layout), a fragment program per (shader,
 * vertex program's shader, blend) */
typedef struct { uint32_t key[3]; void *prog; } gxd_patch_t;
#define GXD_PATCH 4096
static gxd_patch_t g_gxd_vp[GXD_PATCH], g_gxd_fp[GXD_PATCH];
static unsigned g_gxd_vp_n, g_gxd_fp_n;
static gxd_patch_t *gxd_patch_find(gxd_patch_t *tab, uint32_t k0, uint32_t k1, uint32_t k2, int *found)
{
    uint32_t h = (k0 * 0x9E3779B1u) ^ (k1 * 0x85EBCA77u) ^ (k2 * 0xC2B2AE3Du);
    for (unsigned i = 0; i < GXD_PATCH; ++i) {
        gxd_patch_t *e = &tab[(h + i) & (GXD_PATCH - 1)];
        if (!e->prog) { *found = 0; e->key[0] = k0; e->key[1] = k1; e->key[2] = k2; return e; }
        if (e->key[0] == k0 && e->key[1] == k1 && e->key[2] == k2) { *found = 1; return e; }
    }
    *found = 0;
    return NULL;
}

static int gxd_attr_format(GLenum type, GLboolean norm, SceGxmAttributeFormat *f, unsigned *bytes)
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
static int gxd_blend_factor(GLenum g, SceGxmBlendFactor *f)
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
    return 0;                                      /* the constant colours: GXM has no factor for them */
}
static int gxd_blend_func(GLenum e, SceGxmBlendFunc *f)
{
    switch (e) {
    case GL_FUNC_ADD: *f = SCE_GXM_BLEND_FUNC_ADD; return 1;
    case GL_FUNC_SUBTRACT: *f = SCE_GXM_BLEND_FUNC_SUBTRACT; return 1;
    case GL_FUNC_REVERSE_SUBTRACT: *f = SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT; return 1;
    case GL_MIN: *f = SCE_GXM_BLEND_FUNC_MIN; return 1;
    case GL_MAX: *f = SCE_GXM_BLEND_FUNC_MAX; return 1;
    }
    return 0;
}

/* The record as the GPU layer's direct executor takes it (xgl_direct.h): the inputs by GL index, the uniforms by
 * name, the indices where they are. 0: not handled - exec_draw draws it the GL way. */
/* gxm69: more (a constant at each call): 0 a draw as always; 1 a DRAW SERIES member (gxm/series.inc): the layer's short way first; 2 that, checked */
static inline __attribute__((always_inline)) int gxd_xgl(rdraw_t *d, const float *vc, uint8_t *pl, int more)
{
    xgl_direct_t x;
    switch (d->mode) {
    case GL_TRIANGLES: x.prim = SCE_GXM_PRIMITIVE_TRIANGLES; break;
    case GL_TRIANGLE_STRIP: x.prim = SCE_GXM_PRIMITIVE_TRIANGLE_STRIP; break;
    case GL_TRIANGLE_FAN: x.prim = SCE_GXM_PRIMITIVE_TRIANGLE_FAN; break;
    case GL_LINES: x.prim = SCE_GXM_PRIMITIVE_LINES; break;
    case GL_POINTS: x.prim = SCE_GXM_PRIMITIVE_POINTS; break;
    default: g_gxd_fallback[GXF_PRIM]++; return 0;
    }
    x.prog = d->prog;
    x.n_in = 0;
    for (unsigned i = 0; i < d->nattr && x.n_in < 16; ++i) {
        const rattr_t *a = &d->attr[i];
        if (a->r >= 16) continue;
        xgl_din_t *o = &x.in[x.n_in];
        o->gl = a->r;
        if (a->kind == 1) { o->ptr = a->v; o->stride = 0; o->fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32; o->comps = 4; }
        else if (a->kind == 2) { o->ptr = a->ptr; o->stride = 16; o->fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32; o->comps = 4; }
        else if (a->kind == 3) {
            SceGxmAttributeFormat fmt; unsigned bytes;
            if (!gxd_attr_format(a->type, a->norm, &fmt, &bytes) || a->size < 1 || a->size > 4 || (a->offset & 3u)
                || ((unsigned)a->stride & 3u) || (unsigned)a->stride > 0xFFFFu || !a->ptr) { g_gxd_fallback[GXF_ATTR]++; return 0; }
            o->ptr = (const uint8_t *)a->ptr + a->offset; o->stride = (uint16_t)a->stride; o->fmt = (uint8_t)fmt; o->comps = (uint8_t)a->size;
        } else { g_gxd_fallback[GXF_ATTR]++; return 0; }
        x.n_in++;
    }
    const float zc[4] = { d->st.zc[0], d->st.zc[1], 0.0f, 0.0f };
    /* gxm68: the packed rows here too (gxm58 B2 missed this site, the one the GPU layer uses): a packed program reads c[0..M),
     * not the window. Not packed: vc and c_n as before. */
    float vr_tmp[192 * 4];                         /* (on the stack: no thread shares it; read inside xgl_exec_draw only) */
    x.c = vc; x.c_n = d->c_n; x.zc = zc;
    if (d->u_c >= 0 && d->c_n > 0) x.c_n = vc_upload(d, vc, vr_tmp, &x.c);
    x.psc = (const float *)(pl + d->psc_off); x.fog = d->fog; x.fogp = d->fogp; x.atest = d->atest; x.rect = d->rect;
    x.idx = d->dkind == 1 ? (const uint16_t *)d->idx : NULL;
    x.idx_copy = d->dkind == 2 ? (d->lidx == 1 ? (const uint16_t *)d->idx : (const uint16_t *)(pl + d->qidx_off)) : NULL;   /* gxm45: late indices */
    x.count = (unsigned)d->n;
    if (!(more && xgl_exec_more(&x, more == 2)) && !xgl_exec_draw(&x)) { g_gxd_fallback[GXF_PROG]++; return 0; }
    g_gxd_draws++;
    return 1;
}

/* One recorded draw straight to GXM (after exec_draw has bound its textures through vitaGL and applied its state).
 * 0: not this path's - exec_draw draws it through vitaGL. */
static int gxd_draw(rdraw_t *d, const float *vc, uint8_t *pl)
{
    if (xgl_exec_draw) return gxd_xgl(d, vc, pl, 0);  /* the no-vitaGL build: its GPU layer's executor */
    const gxd_prog_t *g = gxd_prog(d->prog);
    if (!g) { g_gxd_fallback[GXF_PROG]++; return 0; }
    SceGxmPrimitiveType prim;
    switch (d->mode) {
    case GL_TRIANGLES: prim = SCE_GXM_PRIMITIVE_TRIANGLES; break;
    case GL_TRIANGLE_STRIP: prim = SCE_GXM_PRIMITIVE_TRIANGLE_STRIP; break;
    case GL_TRIANGLE_FAN: prim = SCE_GXM_PRIMITIVE_TRIANGLE_FAN; break;
    case GL_LINES: prim = SCE_GXM_PRIMITIVE_LINES; break;
    case GL_POINTS: prim = SCE_GXM_PRIMITIVE_POINTS; break;
    default: g_gxd_fallback[GXF_PRIM]++; return 0;
    }

    /* the inputs: one stream each, as the attributes are given */
    SceGxmVertexAttribute attrs[16];
    SceGxmVertexStream streams[16];
    const void *sptr[16];
    unsigned na = 0;
    uint32_t lk = 0x811C9DC5u;                     /* the layout's key */
    for (unsigned i = 0; i < d->nattr; ++i) {
        const rattr_t *a = &d->attr[i];
        if (a->r >= 16 || g->reg[a->r] < 0) continue;   /* an input this program does not read */
        SceGxmAttributeFormat fmt; unsigned bytes, comps, off = 0, stride;
        const void *base;
        if (a->kind == 1) {                        /* a constant: a stream of stride 0 */
            float *v = (float *)vglDirectTempAlloc(16);
            if (!v) { g_gxd_fallback[GXF_ATTR]++; return 0; }
            memcpy(v, a->v, 16);
            fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32; comps = 4; stride = 0; base = v;
        } else if (a->kind == 2) {
            fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32; comps = 4; stride = 16; base = a->ptr;
        } else if (a->kind == 3) {
            if (!gxd_attr_format(a->type, a->norm, &fmt, &bytes) || a->size < 1 || a->size > 4) { g_gxd_fallback[GXF_ATTR]++; return 0; }
            comps = (unsigned)a->size; off = a->offset; stride = (unsigned)a->stride;
            if ((off & 3u) || (stride & 3u) || stride > 0xFFFFu) { g_gxd_fallback[GXF_ATTR]++; return 0; }   /* as vitaGL's 0xDEAD */
            base = a->ptr;
        } else { g_gxd_fallback[GXF_ATTR]++; return 0; }
        if (!base) { g_gxd_fallback[GXF_ATTR]++; return 0; }
        attrs[na].streamIndex = (unsigned short)na;
        attrs[na].offset = (unsigned short)off;
        attrs[na].format = (unsigned char)fmt;
        attrs[na].componentCount = (unsigned char)comps;
        attrs[na].regIndex = (unsigned short)g->reg[a->r];
        streams[na].stride = (unsigned short)stride;
        streams[na].indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
        sptr[na] = base;
        lk = (lk ^ ((uint32_t)fmt | comps << 8 | (uint32_t)g->reg[a->r] << 12 | off << 20)) * 0x01000193u;
        lk = (lk ^ stride) * 0x01000193u;
        ++na;
    }
    int found;
    gxd_patch_t *vpe = gxd_patch_find(g_gxd_vp, (uint32_t)g->vid, lk, na, &found);
    if (!vpe) { g_gxd_fallback[GXF_VPATCH]++; return 0; }
    if (!found) {
        SceGxmVertexProgram *vp = NULL;
        int r = sceGxmShaderPatcherCreateVertexProgram(gxm_shader_patcher, g->vid, attrs, na, streams, na, &vp);
        if (r < 0 || !vp) { vpe->key[0] = vpe->key[1] = vpe->key[2] = 0; RONCE("gxd: vertex program patch failed 0x%08X\n", r); g_gxd_fallback[GXF_VPATCH]++; return 0; }
        vpe->prog = vp; g_gxd_vp_n++;
    }

    /* the blend: part of the fragment program on GXM */
    const rstate_t *st = &d->st;
    SceGxmBlendInfo bi; memset(&bi, 0, sizeof bi);
    uint32_t m = st->cmask;
    bi.colorMask = (SceGxmColorMask)(((m >> 16) & 1 ? SCE_GXM_COLOR_MASK_R : 0) | ((m >> 8) & 1 ? SCE_GXM_COLOR_MASK_G : 0) |
                                     (m & 1 ? SCE_GXM_COLOR_MASK_B : 0) | ((m >> 24) & 1 ? SCE_GXM_COLOR_MASK_A : 0));
    int use_bi = 1;
    uint32_t bk;
    if (st->blend) {
        SceGxmBlendFactor s, dd; SceGxmBlendFunc fn;
        if (!gxd_blend_factor(st->bsrc, &s) || !gxd_blend_factor(st->bdst, &dd) || !gxd_blend_func(st->beq, &fn)) { g_gxd_fallback[GXF_BLEND]++; return 0; }
        bi.colorFunc = bi.alphaFunc = (unsigned char)fn;
        bi.colorSrc = bi.alphaSrc = (unsigned char)s;
        bi.colorDst = bi.alphaDst = (unsigned char)dd;
        bk = 1u | (uint32_t)s << 4 | (uint32_t)dd << 9 | (uint32_t)fn << 14 | (uint32_t)bi.colorMask << 20;
    } else {
        bi.colorFunc = bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi.colorSrc = bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        bi.colorDst = bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
        use_bi = bi.colorMask != SCE_GXM_COLOR_MASK_ALL;
        bk = (uint32_t)bi.colorMask << 20;
    }
    gxd_patch_t *fpe = gxd_patch_find(g_gxd_fp, (uint32_t)g->fid, (uint32_t)(uintptr_t)g->vgxp, bk, &found);
    if (!fpe) { g_gxd_fallback[GXF_FPATCH]++; return 0; }
    if (!found) {
        SceGxmFragmentProgram *fp = NULL;
        int r = sceGxmShaderPatcherCreateFragmentProgram(gxm_shader_patcher, g->fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                          SCE_GXM_MULTISAMPLE_NONE, use_bi ? &bi : NULL, g->vgxp, &fp);
        if (r < 0 || !fp) { fpe->key[0] = fpe->key[1] = fpe->key[2] = 0; RONCE("gxd: fragment program patch failed 0x%08X\n", r); g_gxd_fallback[GXF_FPATCH]++; return 0; }
        fpe->prog = fp; g_gxd_fp_n++;
    }

    /* the indices, in memory the GPU reads this frame */
    const uint16_t *ib = NULL;
    uint32_t n = (uint32_t)d->n;
    if (d->dkind == 2) {
        uint16_t *t = (uint16_t *)vglDirectTempAlloc(n * 2u);
        if (!t) { g_gxd_fallback[GXF_INDEX]++; return 0; }
        memcpy(t, pl + d->qidx_off, n * 2u);
        ib = t;
    } else if (d->dkind == 1) {
        ib = (const uint16_t *)d->idx;             /* already the GPU's (vglBufferData's pointer on the GL path) */
    } else {
        if (n > 0xFFFFu) { g_gxd_fallback[GXF_INDEX]++; return 0; }
        uint16_t *t = (uint16_t *)vglDirectTempAlloc(n * 2u);
        if (!t) { g_gxd_fallback[GXF_INDEX]++; return 0; }
        for (uint32_t i = 0; i < n; ++i) t[i] = (uint16_t)i;
        ib = t;
    }
    if (!ib || !n) { g_gxd_fallback[GXF_INDEX]++; return 0; }

    /* bind and draw */
    vglDirectBeginScene();
    sceGxmSetVertexProgram(gxm_context, (SceGxmVertexProgram *)vpe->prog);
    sceGxmSetFragmentProgram(gxm_context, (SceGxmFragmentProgram *)fpe->prog);
    if (g->vbuf) {
        void *ub = NULL;
        sceGxmReserveVertexDefaultUniformBuffer(gxm_context, &ub);
        if (g->u_c && d->c_n > 0) {                /* gxm58 B2: the packed rows, or the window (vc_upload) */
            float vr_tmp[192 * 4]; const float *up_;        /* (on the stack: no thread shares it) */
            const int rows_ = vc_upload(d, vc, vr_tmp, &up_);
            if (rows_ > 0) sceGxmSetUniformDataF(ub, g->u_c, 0, (unsigned)rows_ * 4u, up_);
        }
        if (g->u_zc) { const float zc[4] = { d->st.zc[0], d->st.zc[1], 0.0f, 0.0f }; sceGxmSetUniformDataF(ub, g->u_zc, 0, 4, zc); }
    }
    if (g->fbuf) {
        void *ub = NULL;
        sceGxmReserveFragmentDefaultUniformBuffer(gxm_context, &ub);
        if (g->u_psc) sceGxmSetUniformDataF(ub, g->u_psc, 0, 18u * 4u, (const float *)(pl + d->psc_off));
        if (g->u_fog) sceGxmSetUniformDataF(ub, g->u_fog, 0, 4, d->fog);
        if (g->u_fogp) sceGxmSetUniformDataF(ub, g->u_fogp, 0, 4, d->fogp);
        if (g->u_rect) sceGxmSetUniformDataF(ub, g->u_rect, 0, 16, d->rect);
        if (g->u_atest) sceGxmSetUniformDataF(ub, g->u_atest, 0, 4, d->atest);
    }
    for (unsigned t = 0; t < 4; ++t) {
        if (g->unit[t] < 0) continue;
        glActiveTexture(GL_TEXTURE0 + t);          /* the stage exec_tex bound (its target the sampler's kind) */
        SceGxmTexture *gx = vglDirectUseTexture(g->cube[t] ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D);
        if (gx) sceGxmSetFragmentTexture(gxm_context, (unsigned)g->unit[t], gx);
    }
    glActiveTexture(GL_TEXTURE0);
    for (unsigned i = 0; i < na; ++i) sceGxmSetVertexStream(gxm_context, i, sptr[i]);
    /* lines and points draw only in LINE / POINT polygon mode (in TRIANGLE_FILL they come out as nothing - the
     * car-contact sparks); afterwards FILL again, which vitaGL's own draws expect (its restore_polygon_mode; the
     * renderer never calls glPolygonMode) */
    const int pm_ = prim == SCE_GXM_PRIMITIVE_LINES ? (int)SCE_GXM_POLYGON_MODE_LINE
                  : prim == SCE_GXM_PRIMITIVE_POINTS ? (int)SCE_GXM_POLYGON_MODE_POINT_01UV : -1;
    if (pm_ >= 0) {
        sceGxmSetFrontPolygonMode(gxm_context, (SceGxmPolygonMode)pm_);
        sceGxmSetBackPolygonMode(gxm_context, (SceGxmPolygonMode)pm_);
    }
    sceGxmDraw(gxm_context, prim, SCE_GXM_INDEX_FORMAT_U16, ib, n);
    if (pm_ >= 0) {
        sceGxmSetFrontPolygonMode(gxm_context, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
        sceGxmSetBackPolygonMode(gxm_context, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    }
    g_gxd_draws++;
    return 1;
}

static void gxd_report(double fr)
{
    gp_report(fr);                                 /* gxm_prof.inc: the render thread's time by record and stage */
    {   extern void xgl_report(double fr) __attribute__((weak));   /* the no-vitaGL build's GPU layer (dpl/gxm/xgl_*.c) */
        if (xgl_report) xgl_report(fr); }
    unsigned fb = 0;
    for (unsigned k = 0; k < GXF_N; ++k) fb += g_gxd_fallback[k];
    if (!g_gxd && !g_gxd_draws && !fb) return;
    RLOG("  draw path %s: %.1f draws a frame direct, %.1f through vitaGL (program %u, input %u, primitive %u, blend %u, "
         "vertex patch %u, fragment patch %u, indices %u); %u vertex / %u fragment programs patched\n",
         g_gxd ? "GXM direct" : "vitaGL", fr > 0 ? g_gxd_draws / fr : 0.0, fr > 0 ? fb / fr : 0.0,
         g_gxd_fallback[GXF_PROG], g_gxd_fallback[GXF_ATTR], g_gxd_fallback[GXF_PRIM], g_gxd_fallback[GXF_BLEND],
         g_gxd_fallback[GXF_VPATCH], g_gxd_fallback[GXF_FPATCH], g_gxd_fallback[GXF_INDEX], g_gxd_vp_n, g_gxd_fp_n);
    g_gxd_draws = 0;
    memset(g_gxd_fallback, 0, sizeof g_gxd_fallback);
}
