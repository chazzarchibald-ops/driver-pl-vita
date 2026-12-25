/* xgl_gl.h - gxm33: the GL declarations the DPL port's renderer (dpl_render_vgl.c, dpl_gxd.inc) and its GPU layer
 * (dpl/gxm/xgl_*.c) use, so the build needs no vitaGL header (no vitaGL code has been linked since the GPU layer).
 *
 * Only what those files name: the GL scalar types, the enum values they use and the prototypes of the gl* / vgl* calls
 * the GPU layer defines. Declarations only - no inline functions, no function-like macros, no structs. Made by
 * mk_xglgl.py from the identifiers in those files; a gl* / GL_* name the port starts using is added here.
 *
 * Licence: GPL-3.0 (the port). The names and values are the OpenGL / OpenGL ES API's (Khronos); the text follows
 * vitaGL.h by Rinnegatamante (LGPL-3.0, github.com/Rinnegatamante/vitaGL) - the same scalar type macros and the
 * vgl* prototypes, with this port's direct-draw additions. */
#ifndef DPL_XGL_GL_H
#define DPL_XGL_GL_H

#include <stdint.h>
#include <stddef.h>
#include <psp2/gxm.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the GL scalar types (as vitaGL.h: macros) */
#define GLbitfield    uint32_t
#define GLboolean     uint8_t
#define GLbyte        int8_t
#define GLubyte       uint8_t
#define GLchar        char
#define GLshort       int16_t
#define GLushort      uint16_t
#define GLint         int32_t
#define GLuint        uint32_t
#define GLfixed       int32_t
#define GLint64       int64_t
#define GLuint64      uint64_t
#define GLsizei       int32_t
#define GLenum        uint32_t
#define GLintptr      int32_t
#define GLsizeiptr    uint32_t
#define GLsync        int32_t
#define GLfloat       float
#define GLclampf      float
#define GLdouble      double
#define GLclampd      double
#define GLvoid        void
#define GLclampx      int32_t

/* the enum values in use */
#define GL_FALSE                              0
#define GL_TRUE                               1
#define GL_ZERO                               0
#define GL_ONE                                1
#define GL_POINTS                                       0x0000
#define GL_LINES                                        0x0001
#define GL_LINE_STRIP                                   0x0003
#define GL_TRIANGLES                                    0x0004
#define GL_TRIANGLE_STRIP                               0x0005
#define GL_TRIANGLE_FAN                                 0x0006
#define GL_NEVER                                        0x0200
#define GL_LESS                                         0x0201
#define GL_EQUAL                                        0x0202
#define GL_LEQUAL                                       0x0203
#define GL_GREATER                                      0x0204
#define GL_NOTEQUAL                                     0x0205
#define GL_GEQUAL                                       0x0206
#define GL_ALWAYS                                       0x0207
#define GL_SRC_COLOR                                    0x0300
#define GL_ONE_MINUS_SRC_COLOR                          0x0301
#define GL_SRC_ALPHA                                    0x0302
#define GL_ONE_MINUS_SRC_ALPHA                          0x0303
#define GL_DST_ALPHA                                    0x0304
#define GL_ONE_MINUS_DST_ALPHA                          0x0305
#define GL_DST_COLOR                                    0x0306
#define GL_ONE_MINUS_DST_COLOR                          0x0307
#define GL_SRC_ALPHA_SATURATE                           0x0308
#define GL_BACK                                         0x0405
#define GL_CW                                           0x0900
#define GL_CCW                                          0x0901
#define GL_CULL_FACE                                    0x0B44
#define GL_DEPTH_TEST                                   0x0B71
#define GL_STENCIL_TEST                                 0x0B90
#define GL_BLEND                                        0x0BE2
#define GL_SCISSOR_TEST                                 0x0C11
#define GL_TEXTURE_2D                                   0x0DE1
#define GL_BYTE                                         0x1400
#define GL_UNSIGNED_BYTE                                0x1401
#define GL_SHORT                                        0x1402
#define GL_UNSIGNED_SHORT                               0x1403
#define GL_FLOAT                                        0x1406
#define GL_HALF_FLOAT                                   0x140B
#define GL_INVERT                                       0x150A
#define GL_RGBA                                         0x1908
#define GL_KEEP                                         0x1E00
#define GL_REPLACE                                      0x1E01
#define GL_INCR                                         0x1E02
#define GL_DECR                                         0x1E03
#define GL_NEAREST                                      0x2600
#define GL_LINEAR                                       0x2601
#define GL_NEAREST_MIPMAP_NEAREST                       0x2700
#define GL_NEAREST_MIPMAP_LINEAR                        0x2702
#define GL_TEXTURE_MAG_FILTER                           0x2800
#define GL_TEXTURE_MIN_FILTER                           0x2801
#define GL_TEXTURE_WRAP_S                               0x2802
#define GL_TEXTURE_WRAP_T                               0x2803
#define GL_FUNC_ADD                                     0x8006
#define GL_MIN                                          0x8007
#define GL_MAX                                          0x8008
#define GL_FUNC_SUBTRACT                                0x800A
#define GL_FUNC_REVERSE_SUBTRACT                        0x800B
#define GL_POLYGON_OFFSET_FILL                          0x8037
#define GL_CLAMP_TO_EDGE                                0x812F
#define GL_DEPTH_STENCIL_ATTACHMENT                     0x821A
#define GL_MIRRORED_REPEAT                              0x8370
#define GL_TEXTURE0                                     0x84C0
#define GL_INCR_WRAP                                    0x8507
#define GL_DECR_WRAP                                    0x8508
#define GL_TEXTURE_CUBE_MAP                             0x8513
#define GL_ARRAY_BUFFER                                 0x8892
#define GL_ELEMENT_ARRAY_BUFFER                         0x8893
#define GL_DEPTH24_STENCIL8                             0x88F0
#define GL_CG_VERTEX_SHADER_EXT                         0x890E
#define GL_CG_FRAGMENT_SHADER_EXT                       0x890F
#define GL_VERTEX_SHADER                                0x8B31
#define GL_FLOAT_VEC2                                   0x8B50
#define GL_FLOAT_VEC3                                   0x8B51
#define GL_FLOAT_VEC4                                   0x8B52
#define GL_SAMPLER_2D                                   0x8B5E
#define GL_SAMPLER_CUBE                                 0x8B60
#define GL_COMPILE_STATUS                               0x8B81
#define GL_LINK_STATUS                                  0x8B82
#define GL_INFO_LOG_LENGTH                              0x8B84
#define GL_ACTIVE_UNIFORMS                              0x8B86
#define GL_COLOR_ATTACHMENT0                            0x8CE0
#define GL_FRAMEBUFFER                                  0x8D40
#define GL_RENDERBUFFER                                 0x8D41
#define GL_STENCIL_INDEX8                               0x8D48
#define GL_DEPTH32F_STENCIL8                            0x8DAC
#define GL_DEPTH_BUFFER_BIT   0x00000100
#define GL_STENCIL_BUFFER_BIT 0x00000400
#define GL_COLOR_BUFFER_BIT   0x00004000

/* vgl* enums */
typedef enum {
	VGL_MEM_VRAM, // CDRAM
	VGL_MEM_RAM, // USER_RW RAM
	VGL_MEM_PHYCONT, // PHYCONT_USER_RW RAM
	VGL_MEM_BUDGET, // CDLG RAM
	VGL_MEM_EXTERNAL, // newlib mem
	VGL_MEM_ALL
} vglMemType;

/* gl* / vgl* calls (the GPU layer defines them) */
void glActiveTexture(GLenum texture);
void glAttachShader(GLuint prog, GLuint shad);
void glBindAttribLocation(GLuint program, GLuint index, const GLchar *name);
void glBindBuffer(GLenum target, GLuint buffer);
void glBindFramebuffer(GLenum target, GLuint framebuffer);
void glBindRenderbuffer(GLenum target, GLuint renderbuffer);
void glBindTexture(GLenum target, GLuint texture);
void glBlendEquation(GLenum mode);
void glBlendFunc(GLenum sfactor, GLenum dfactor);
void glClear(GLbitfield mask);
void glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
void glClearDepthf(GLclampf depth);
void glClearStencil(GLint s);
void glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha);
void glCompileShader(GLuint shader);
GLuint glCreateProgram(void);
GLuint glCreateShader(GLenum shaderType);
void glCullFace(GLenum mode);
void glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers);
void glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers);
void glDeleteShader(GLuint shad);
void glDeleteTextures(GLsizei n, const GLuint *textures);
void glDepthFunc(GLenum func);
void glDepthMask(GLboolean flag);
void glDepthRangef(GLfloat nearVal, GLfloat farVal);
void glDisable(GLenum cap);
void glDisableVertexAttribArray(GLuint index);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices);
void glEnable(GLenum cap);
void glEnableVertexAttribArray(GLuint index);
void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer);
void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
void glFrontFace(GLenum mode);
void glGenBuffers(GLsizei n, GLuint *buffers);
void glGenFramebuffers(GLsizei n, GLuint *framebuffers);
void glGenRenderbuffers(GLsizei n, GLuint *renderbuffers);
void glGenTextures(GLsizei n, GLuint *textures);
void glGetActiveUniform(GLuint prog, GLuint index, GLsizei bufSize, GLsizei *length, GLint *size, GLenum *type, GLchar *name);
void glGetProgramiv(GLuint program, GLenum pname, GLint *params);
void glGetShaderInfoLog(GLuint handle, GLsizei maxLength, GLsizei *length, GLchar *infoLog);
void glGetShaderiv(GLuint handle, GLenum pname, GLint *params);
GLint glGetUniformLocation(GLuint prog, const GLchar *name);
void glLinkProgram(GLuint progr);
void glPolygonMode(GLenum face, GLenum mode);
void glPolygonOffset(GLfloat factor, GLfloat units);
void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *data);
void glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height);
void glScissor(GLint x, GLint y, GLsizei width, GLsizei height);
void glShaderSource(GLuint handle, GLsizei count, const GLchar *const *string, const GLint *length);
void glStencilFunc(GLenum func, GLint ref, GLuint mask);
void glStencilMask(GLuint mask);
void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass);
void xgl_stencil_two(int two);   /* gxm105 (gxm/xgl_draw.c): after glStencilOp */
void glTexImage2D(GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *data);
void glTexParameteri(GLenum target, GLenum pname, GLint param);
void glUniform1i(GLint location, GLint v0);
void glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
void glUniform4fv(GLint location, GLsizei count, const GLfloat *value);
void glUseProgram(GLuint program);
void glVertexAttrib4fv(GLuint index, const GLfloat *v);
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer);
void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void xgl_shown_to(GLuint texture);          /* gxm108 (gxm/xgl_core.c): the last shown display picture into a texture of the display's size */
void xgl_viewport_shift(float right, float down);   /* gxm106 (gxm/xgl_draw.c): after glViewport; pixels */
void vglBufferData(GLenum target, const GLvoid *data);
void vglFree(void *addr);
SceGxmTexture *vglGetGxmTexture(GLenum target);
GLboolean vglDirectGetProgram(GLuint prog, SceGxmShaderPatcherId *vid, const SceGxmProgram **vgxp, SceGxmShaderPatcherId *fid, const SceGxmProgram **fgxp);
void vglDirectBeginScene(void);
void *vglDirectTempAlloc(uint32_t size);
SceGxmTexture *vglDirectUseTexture(GLenum target);
void *vglGetTexDataPointer(GLenum target);
GLboolean vglInitExtended(int legacy_pool_size, int width, int height, int ram_threshold, SceGxmMultisampleMode msaa);
size_t vglMemFree(vglMemType type);
void vglSetFragmentBufferSize(uint32_t size);
void vglSetParamBufferSize(uint32_t size);
void vglSetVDMBufferSize(uint32_t size);
void vglSetVertexBufferSize(uint32_t size);
void vglSwapBuffers(GLboolean has_commondialog);
void vglWaitVblankStart(GLboolean enable);

#ifdef __cplusplus
}
#endif

#endif
