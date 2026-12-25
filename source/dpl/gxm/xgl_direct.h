/* xgl_direct.h - one recorded draw as the GPU layer's direct executor takes it (dpl/gxm/xgl_draw.c).
 *
 * dpl_gxd.inc (the renderer's GXM DIRECT path) fills it from its draw record and calls xgl_exec_draw when the build
 * has the layer (a weak reference: vitaGL builds keep their own direct path). The executor shares the layer's
 * state: the render state the renderer set through GL (depth, stencil, cull, viewport, scissor, blend, colour mask),
 * the textures it bound to units 0-3, the patched programs, the memos and the texture-slot shadow. Uniforms go
 * straight into the buffers GXM reserves (no per-program copy), by name: c, xv_zc (vertex); psc, xv_fogcolor,
 * xv_fogp, xv_atest, xv_rect (fragment). */
#ifndef DPL_XGL_DIRECT_H
#define DPL_XGL_DIRECT_H
#include <stdint.h>

typedef struct {
    const void *ptr;          /* GPU-readable data (stride > 0), or a constant's 4 floats anywhere (stride 0: copied) */
    uint16_t stride;
    uint8_t gl;               /* the input's GL attribute index (xinN: N) */
    uint8_t fmt, comps;       /* SceGxmAttributeFormat, 1..4 components */
} xgl_din_t;

typedef struct {
    unsigned prog;            /* the linked GL program */
    unsigned n_in;
    xgl_din_t in[16];
    const float *c; int c_n;  /* "c": c_n rows */
    const float *zc;          /* "xv_zc": 4 floats, or NULL */
    const float *psc;         /* "psc": 18 rows */
    const float *fog, *fogp, *atest, *rect;   /* 1, 1, 1, 4 rows */
    int prim;                 /* SceGxmPrimitiveType */
    const uint16_t *idx;      /* indices the GPU can read where they are, or */
    const uint16_t *idx_copy; /* indices to copy into this frame's memory, or neither: vertices 0..count-1 */
    unsigned count;
} xgl_direct_t;

int xgl_exec_draw(const xgl_direct_t *d);   /* 1 drawn; 0 not handled (the caller draws it its own way) */
/* gxm69 DRAW SERIES: a later member of a run, only while xgl_drew says a draw of this run went out and nothing was set since. 1 as above; 0: use
 * xgl_exec_draw. check: VERIFY */
int xgl_exec_more(const xgl_direct_t *d, int check);
extern uint8_t xgl_drew;                    /* set where xgl_exec_draw's sceGxmDraw ran (its 1 also means "dropped"); the render thread's, cleared by exec_series */
extern unsigned xgl_more_chk, xgl_more_bad; /* VERIFY: members checked by the layer, differences, so far */

#endif
