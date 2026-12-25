/* xgl_tex.c - the GPU layer's textures, framebuffers and renderbuffers (see xgl.h).
 *
 * A texture name is a GXM descriptor. The renderer makes the game's textures itself: it binds a name, takes the
 * descriptor (vglGetGxmTexture) and initialises it over its own GPU copy, so only its few own textures (the game's
 * frame target, the font, the 1x1 fallback) come through glTexImage2D - RGBA bytes, linear, rows of 8-texel
 * multiples (GXM's linear rule). Name 0 is an 8x8 transparent texture, as vitaGL's default; every name starts with
 * its descriptor, so a name bound before it was set up samples that instead of garbage.
 *
 * Framebuffers: a colour texture and (always, as vitaGL) a D32F+mask depth surface, with 8-bit stencil when a
 * stencil-format renderbuffer is attached; their render target is made at the first scene. */
#include "xgl.h"
#include <stdlib.h>

xgl_tex_t *g_xtex;
GLuint g_xunit_tex[XGL_UNITS][2];
unsigned g_xunit;
xgl_fbo_t g_xfbo[XGL_FBOS];
static GLuint g_tex_cursor = 1;
static uint8_t g_rb_used[XGL_FBOS], g_rb_stencil[XGL_FBOS];
static GLuint g_rb_bound;

static SceGxmTextureAddrMode wrap_of(GLint v)
{
    switch (v) {
    case GL_CLAMP_TO_EDGE: return SCE_GXM_TEXTURE_ADDR_CLAMP;
    case GL_MIRRORED_REPEAT: return SCE_GXM_TEXTURE_ADDR_MIRROR;
    default: return SCE_GXM_TEXTURE_ADDR_REPEAT;
    }
}

void xgl_tex_init(void)
{
    g_xtex = (xgl_tex_t *)calloc(XGL_TEXTURES, sizeof *g_xtex);
    if (!g_xtex) { XFAIL("texture table: no memory\n"); return; }
    void *mem = xgl_gpu_alloc(256, 8 * 8 * 4);
    if (mem) memset(mem, 0, 8 * 8 * 4);
    int r = sceGxmTextureInitLinear(&g_xtex[0].gxm, mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 8, 0);
    if (r < 0) XFAIL("default texture 0x%08X\n", (unsigned)r);
    g_xtex[0].own = mem; g_xtex[0].w = g_xtex[0].h = g_xtex[0].stride = 8; g_xtex[0].made = g_xtex[0].used = 1;
    for (unsigned i = 1; i < XGL_TEXTURES; ++i) g_xtex[i].gxm = g_xtex[0].gxm;
}

void glGenTextures(GLsizei n, GLuint *textures)
{
    for (GLsizei k = 0; k < n; ++k) {
        GLuint name = 0;
        for (unsigned tries = 0; tries < XGL_TEXTURES; ++tries) {
            GLuint c = g_tex_cursor;
            g_tex_cursor = g_tex_cursor + 1 >= XGL_TEXTURES ? 1 : g_tex_cursor + 1;
            if (!g_xtex[c].used) { name = c; break; }
        }
        if (!name) XONCE("glGenTextures: all %u names in use\n", XGL_TEXTURES);
        else { g_xtex[name].used = 1; g_xtex[name].made = 0; g_xtex[name].gxm = g_xtex[0].gxm; }
        textures[k] = name;
    }
}
void glDeleteTextures(GLsizei n, const GLuint *textures)
{
    for (GLsizei k = 0; k < n; ++k) {
        GLuint t = textures[k];
        if (!t || t >= XGL_TEXTURES) continue;
        xgl_free_later(g_xtex[t].own);
        memset(&g_xtex[t], 0, sizeof g_xtex[t]);
        g_xtex[t].gxm = g_xtex[0].gxm;
        for (unsigned u = 0; u < XGL_UNITS; ++u)
            for (unsigned c = 0; c < 2; ++c) if (g_xunit_tex[u][c] == t) g_xunit_tex[u][c] = 0;
    }
}
void glActiveTexture(GLenum texture)
{
    unsigned u = (unsigned)(texture - GL_TEXTURE0);
    if (u >= XGL_UNITS) { XONCE("glActiveTexture 0x%X\n", texture); return; }
    g_xunit = u;
}
void glBindTexture(GLenum target, GLuint texture)
{
    if (texture >= XGL_TEXTURES) { XONCE("glBindTexture: name %u\n", texture); texture = 0; }
    g_xunit_tex[g_xunit][target == GL_TEXTURE_CUBE_MAP ? 1 : 0] = texture;
}
static xgl_tex_t *bound(GLenum target) { return &g_xtex[g_xunit_tex[g_xunit][target == GL_TEXTURE_CUBE_MAP ? 1 : 0]]; }
SceGxmTexture *vglGetGxmTexture(GLenum target) { xgl_tex_t *t = bound(target); t->made = 1; return &t->gxm; }
SceGxmTexture *vglDirectUseTexture(GLenum target) { return &bound(target)->gxm; }
void *vglGetTexDataPointer(GLenum target) { return sceGxmTextureGetData(&bound(target)->gxm); }

void glTexImage2D(GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLint border,
                  GLenum format, GLenum type, const GLvoid *data)
{
    (void)border;
    if (target != GL_TEXTURE_2D || level != 0 || internalFormat != GL_RGBA || format != GL_RGBA || type != GL_UNSIGNED_BYTE
        || width <= 0 || height <= 0) {
        XONCE("glTexImage2D: only level-0 RGBA bytes (target 0x%X fmt 0x%X/0x%X type 0x%X %dx%d)\n", target,
              (unsigned)internalFormat, format, type, width, height);
        return;
    }
    xgl_tex_t *t = bound(target);
    if (t == &g_xtex[0]) { XONCE("glTexImage2D on texture 0\n"); return; }
    const uint32_t stride = XGL_ALIGN((uint32_t)width, 8u), bytes = stride * (uint32_t)height * 4u;
    void *mem = xgl_gpu_alloc(256, bytes);
    if (!mem) { XFAIL("glTexImage2D %dx%d: no GPU memory\n", width, height); return; }
    if (data) {
        for (GLsizei y = 0; y < height; ++y)
            memcpy((uint8_t *)mem + (size_t)y * stride * 4u, (const uint8_t *)data + (size_t)y * (size_t)width * 4u, (size_t)width * 4u);
    } else memset(mem, 0, bytes);
    xgl_free_later(t->own);
    t->own = mem; t->w = (uint16_t)width; t->h = (uint16_t)height; t->stride = (uint16_t)stride; t->made = 1;
    int r = sceGxmTextureInitLinear(&t->gxm, mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, (unsigned)width, (unsigned)height, 0);
    if (r < 0) XFAIL("glTexImage2D %dx%d: sceGxmTextureInitLinear 0x%08X\n", width, height, (unsigned)r);
    sceGxmTextureSetMinFilter(&t->gxm, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&t->gxm, SCE_GXM_TEXTURE_FILTER_LINEAR);
}
void glTexParameteri(GLenum target, GLenum pname, GLint param)
{
    SceGxmTexture *g = &bound(target)->gxm;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER:
        sceGxmTextureSetMinFilter(g, param == GL_NEAREST || param == GL_NEAREST_MIPMAP_NEAREST || param == GL_NEAREST_MIPMAP_LINEAR
                                     ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR);
        break;
    case GL_TEXTURE_MAG_FILTER:
        sceGxmTextureSetMagFilter(g, param == GL_NEAREST ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR);
        break;
    case GL_TEXTURE_WRAP_S: sceGxmTextureSetUAddrMode(g, wrap_of(param)); break;
    case GL_TEXTURE_WRAP_T: sceGxmTextureSetVAddrMode(g, wrap_of(param)); break;
    default: XONCE("glTexParameteri 0x%X\n", pname); break;
    }
}

/* ---- framebuffers ---- */
void glGenFramebuffers(GLsizei n, GLuint *framebuffers)
{
    for (GLsizei k = 0; k < n; ++k) {
        GLuint name = 0;
        for (unsigned i = 0; i < XGL_FBOS; ++i) if (!g_xfbo[i].used) { memset(&g_xfbo[i], 0, sizeof g_xfbo[i]); g_xfbo[i].used = 1; name = i + 1; break; }
        if (!name) XONCE("glGenFramebuffers: all %u in use\n", XGL_FBOS);
        framebuffers[k] = name;
    }
}
void glBindFramebuffer(GLenum target, GLuint framebuffer)
{
    (void)target;
    if (framebuffer > XGL_FBOS || (framebuffer && !g_xfbo[framebuffer - 1].used)) { XONCE("glBindFramebuffer %u\n", framebuffer); framebuffer = 0; }
    g_xfb = framebuffer;                      /* the scene changes at the next draw or clear (xgl_scene) */
}
void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
{
    (void)target; (void)textarget; (void)level;
    if (!g_xfb || attachment != GL_COLOR_ATTACHMENT0 || texture >= XGL_TEXTURES) { XONCE("glFramebufferTexture2D\n"); return; }
    xgl_fbo_t *f = &g_xfbo[g_xfb - 1];
    xgl_tex_t *t = &g_xtex[texture];
    f->tex = texture; f->w = t->w; f->h = t->h;
    int r = sceGxmColorSurfaceInit(&f->color, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, t->w, t->h, t->stride, sceGxmTextureGetData(&t->gxm));
    if (r < 0) XFAIL("framebuffer colour surface %ux%u: 0x%08X\n", t->w, t->h, (unsigned)r);
}
void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer)
{
    (void)target; (void)attachment; (void)renderbuffertarget;
    if (!g_xfb) return;
    xgl_fbo_t *f = &g_xfbo[g_xfb - 1];
    f->wants_ds = 1;
    f->ds_stencil = renderbuffer && renderbuffer <= XGL_FBOS && g_rb_stencil[renderbuffer - 1];
}
static void fbo_release(xgl_fbo_t *f)
{
    if (f->rt || f->depth_mem) sceGxmFinish(gxm_context);
    if (f->rt) sceGxmDestroyRenderTarget(f->rt);
    xgl_free(f->depth_mem); xgl_free(f->stencil_mem);
    memset(f, 0, sizeof *f);
}
void glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers)
{
    for (GLsizei k = 0; k < n; ++k) {
        GLuint fb = framebuffers[k];
        if (!fb || fb > XGL_FBOS) continue;
        if (g_xfb == fb) g_xfb = 0;
        xgl_scene_end();
        fbo_release(&g_xfbo[fb - 1]);
    }
}
int xgl_fbo_prepare(xgl_fbo_t *f)
{
    if (f->ready) return 1;
    if (!f->tex || !f->w || !f->h) return 0;
    if (!f->rt && xgl_rt_make(&f->rt, f->w, f->h) < 0) return 0;
    if (!f->depth_mem) xgl_ds_init(&f->ds, f->ds_stencil, (uint32_t)f->w, (uint32_t)f->h, &f->depth_mem, &f->stencil_mem);
    f->wants_ds = 1;                          /* vitaGL gives every framebuffer a depth buffer */
    f->ready = 1;
    return 1;
}

/* ---- renderbuffers: only what kind of depth surface a framebuffer gets ---- */
void glGenRenderbuffers(GLsizei n, GLuint *renderbuffers)
{
    for (GLsizei k = 0; k < n; ++k) {
        GLuint name = 0;
        for (unsigned i = 0; i < XGL_FBOS; ++i) if (!g_rb_used[i]) { g_rb_used[i] = 1; g_rb_stencil[i] = 0; name = i + 1; break; }
        renderbuffers[k] = name;
    }
}
void glBindRenderbuffer(GLenum target, GLuint renderbuffer) { (void)target; g_rb_bound = renderbuffer <= XGL_FBOS ? renderbuffer : 0; }
void glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height)
{
    (void)target; (void)width; (void)height;
    if (!g_rb_bound) return;
    g_rb_stencil[g_rb_bound - 1] = internalformat == GL_DEPTH24_STENCIL8 || internalformat == GL_STENCIL_INDEX8
                                || internalformat == GL_DEPTH32F_STENCIL8;
}
void glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers)
{
    for (GLsizei k = 0; k < n; ++k) if (renderbuffers[k] && renderbuffers[k] <= XGL_FBOS) g_rb_used[renderbuffers[k] - 1] = 0;
}
