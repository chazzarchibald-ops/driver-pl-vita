/* xgl.h - the DPL port's own GPU layer: the subset of vitaGL's GL that dpl_render_vgl.c uses, on raw GXM.
 *
 * A build with dpl/gxm/xgl_*.c (DPL_EXTRA_SRC) defines every gl* / vgl* call the renderer and dpl_gxd.inc make,
 * plus vitaGL's gxm_context / gxm_shader_patcher / vgl_memalign, so libvitaGL.a is never linked in (no vitaGL
 * code, no splash screen). gxm33: no vitaGL header either - xgl_gl.h declares the GL types, enums and prototypes in use.
 *
 * The behaviour follows vitaGL as this port builds it (tools/build_vitagl.sh: HAVE_UNFLIPPED_FBOS, the shader
 * cache, no MSAA), because the renderer was tuned against it: the viewport and cull mapping, the clear and the
 * scissor (GXM's mask bit, region clip by tiles), depth writes only with the depth test on, the uniform rules,
 * the compiler options, the shader cache files (ux0:data/shader_cache/<title>/v2, the same format - each build
 * reads what the other compiled). Only what the renderer uses is there; anything else is a [fail] line.
 *
 * Licence: GPL-3.0 (the port). Parts follow vitaGL by Rinnegatamante (LGPL-3.0, github.com/Rinnegatamante/vitaGL):
 * the depth-stencil surface words, the scissor mask passes, the viewport / cull / clear conventions, the cache
 * file format. xxhash_utils.h is xxHash (BSD 2-Clause, Yann Collet), as vitaGL ships it. */
#ifndef DPL_XGL_H
#define DPL_XGL_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "xgl_gl.h"                  /* gxm33: the GL declarations in use (was vitaGL.h) */
#include <vitashark.h>                /* the runtime shader compiler (vitaGL.h included it) */
#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>

void xk_os_log(const char *fmt, ...);
#define XLOG(...) xk_os_log("[xgl] " __VA_ARGS__)
#define XFAIL(...) xk_os_log("[fail] [xgl] " __VA_ARGS__)
#define XONCE(...) do { static int once_; if (!once_) { once_ = 1; XFAIL(__VA_ARGS__); } } while (0)

#define XGL_ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define XGL_DISPLAY_BUFFERS 3
#define XGL_TEXTURES 16384
#define XGL_BUFFERS 512
#define XGL_SHADERS 2048
#define XGL_PROGRAMS 1024
#define XGL_FBOS 12
#define XGL_UNITS 16
#define XGL_ATTRIBS 16

/* ---- memory (xgl_core.c) ---- */
void *xgl_alloc(uint32_t align, uint32_t size, vglMemType type);   /* GPU-mapped pool memory; NULL when short */
void xgl_free(void *p);
void xgl_free_later(void *p);                                      /* after the GPU is surely done (frames) */
void *xgl_temp(uint32_t size);                                     /* this frame's GPU-readable scratch */

/* ---- textures (xgl_tex.c) ---- */
typedef struct {
    SceGxmTexture gxm;
    void *own;                       /* storage glTexImage2D made (freed with the texture) */
    uint16_t w, h, stride;           /* glTexImage2D's size (texels), the row stride */
    uint8_t made;                    /* 1 once glTexImage2D (or the caller through vglGetGxmTexture) set it up */
    uint8_t used;                    /* the name is handed out (glGenTextures) */
} xgl_tex_t;
extern xgl_tex_t *g_xtex;            /* [XGL_TEXTURES], name 0 = the default texture */
extern GLuint g_xunit_tex[XGL_UNITS][2];   /* per unit: 0 2-D, 1 cube */
extern unsigned g_xunit;             /* glActiveTexture */

/* ---- framebuffers (xgl_tex.c) ---- */
typedef struct {
    uint8_t used, wants_ds, ds_stencil, ready;
    GLuint tex;                      /* colour attachment */
    int w, h;
    SceGxmColorSurface color;
    SceGxmDepthStencilSurface ds;
    void *depth_mem, *stencil_mem;
    SceGxmRenderTarget *rt;
} xgl_fbo_t;
extern xgl_fbo_t g_xfbo[XGL_FBOS];
int xgl_fbo_prepare(xgl_fbo_t *f);   /* render target and depth-stencil made (scene start); 0 failed */
void xgl_fbo_force_ds(unsigned fb, int on);   /* gxm31: its depth-stencil stored / loaded across scenes (xgl_core.c) */
void xgl_ds_init(SceGxmDepthStencilSurface *surface, int stencil, uint32_t w, uint32_t h, void **dmem, void **smem);
int xgl_rt_make(SceGxmRenderTarget **rt, int w, int h);
void *xgl_gpu_alloc(uint32_t align, uint32_t size);   /* CDRAM first, then RAM */

/* ---- programs (xgl_prog.c) ---- */
typedef struct {
    const SceGxmProgramParameter *p;
    uint8_t vert;                    /* in the vertex program's default buffer (else the fragment one's) */
    uint8_t sampler, cube;           /* a fragment sampler: its unit is `unit` */
    uint8_t unit;
    uint8_t res;                     /* a sampler's texture slot in the fragment program */
    uint16_t alias;                  /* the same name in the other program (written too), 0xFFFF none */
    uint16_t cap;                    /* components the parameter holds */
    uint16_t off;                    /* byte offset in its default buffer (resource index x 4) */
    uint8_t f32;                     /* F32, laid out contiguously (float4 arrays, or one value): written directly */
} xgl_unif_t;
/* a uniform the direct executor writes by name (xgl_direct.h) */
typedef struct {
    const SceGxmProgramParameter *p;
    uint16_t off, cap;               /* byte offset in the default buffer, components it holds */
    uint8_t ok, f32;                 /* the program has it; F32 laid out contiguously (memcpy) */
} xgl_dmap_t;
typedef struct {
    uint8_t used, linked;
    GLuint vs, fs;
    SceGxmShaderPatcherId vid, fid;
    const SceGxmProgram *vgxp, *fgxp;
    char *bind[XGL_ATTRIBS];         /* glBindAttribLocation: GL index -> name */
    uint8_t n_in;
    uint8_t in_gl[XGL_ATTRIBS];      /* each input: its GL attribute index */
    uint16_t in_reg[XGL_ATTRIBS];    /* and its register (resource index) */
    uint16_t n_unif;
    xgl_unif_t *unif;
    uint8_t n_samp;
    uint16_t samp[SCE_GXM_MAX_TEXTURE_UNITS];   /* indices into unif of the fragment samplers */
    void *vbuf, *fbuf;               /* the default uniform buffers' contents (GL keeps them per program) */
    uint32_t vbuf_size, fbuf_size;
    uint8_t vdirty, fdirty;
    /* the last draw's patched programs, reused while the inputs' layout / the blend stay the same */
    uint8_t memo_n;
    uint32_t memo_lay[XGL_ATTRIBS][2];
    void *memo_vp;
    uint32_t memo_bkey;
    void *memo_fp;
    /* the direct executor's uniforms by name, found at its first draw; full_v / full_f: those are all the program's
     * default uniforms (else the per-program contents are copied first, so the others keep their values) */
    uint8_t dmap_done, full_v, full_f;
    xgl_dmap_t d_c, d_zc, d_psc, d_fog, d_fogp, d_atest, d_rect;
} xgl_prog_t;
extern xgl_prog_t *g_xprog;          /* [XGL_PROGRAMS] */
extern GLuint g_xcur_prog;

/* ---- draw state (xgl_draw.c) ---- */
enum {
    XD_DEPTH = 1u << 0, XD_STENCIL = 1u << 1, XD_CULL = 1u << 2, XD_VIEWPORT = 1u << 3,
    XD_FRAGEN = 1u << 4, XD_PROGRAMS = 1u << 5, XD_SCISSOR = 1u << 6, XD_BIAS = 1u << 7, XD_ALL = 0xFFu
};
extern uint32_t g_xdirty;            /* GXM state to send before the next draw */
void xgl_draw_scene_started(void);   /* a new scene: every state again, the scissor mask made */
void xgl_draw_scene_loaded(void);    /* gxm32: after it, when the scene loaded its depth-stencil (the mask is not all closed) */
void xgl_draw_init(void);            /* the clear / mask programs (after the patcher) */
void xgl_draw_external(void);        /* GXM state set behind our back (the direct path): bind again */

/* ---- scenes (xgl_core.c) ---- */
extern SceGxmContext *gxm_context;
extern SceGxmShaderPatcher *gxm_shader_patcher;
extern GLuint g_xfb;                 /* the bound framebuffer, 0 = the display */
void xgl_scene(void);                /* a scene open on g_xfb (ends another target's first) */
void xgl_scene_end(void);
extern int xgl_gputime;              /* gxm28 GPU TIME: 1 scenes end with a fragment notification (timed on core 3) */
void xgl_gputime_take(double *gpu_ms, unsigned *scenes, double *disp_ms, unsigned *disp_scenes, double *max_ms, unsigned *skipped,
                      unsigned *waits, double *own_ms);
int xgl_gputime_on(void);
/* gxm34, read-only for the port's logging tools (read with __atomic_load_n): */
extern uint64_t xgl_gputime_cum_us;  /* GPU busy us since boot, never reset (xgl_gputime_take's gpu_ms, summed); still while GPU TIME is off */
extern int xgl_dq_thid;              /* SceGxm's display-queue thread id (display_cb), -1 until the first frame is shown */
int xgl_target_w(void), xgl_target_h(void);
int xgl_is_display(void);
extern uint32_t g_xframe;            /* swaps so far */

#endif
