/* xgl_prog.c - the GPU layer's shaders, programs and uniforms (see xgl.h).
 *
 * Shaders are Cg (GL_CG_*_SHADER_EXT), compiled by vitaShaRK with vitaGL's options (O3, fast math, fast int,
 * full precision) and kept in vitaGL's cache: ux0:data/shader_cache/<title>/v2/<v|f>/<hash >> 56>/<hash>.gxp,
 * hash = XXH3-64 of the source, the file = u32 count of matrix uniforms, their indices, the GXP. A cached file the
 * vitaGL builds wrote is read as it is (and the reverse), so switching builds compiles nothing again.
 * Before the cache file comes the shader pack (xgl_shaderpack.c, when the build links it): the same programs built
 * into the eboot, so a boot opens no cache files and a fresh install compiles nothing.
 * A cache file is written as <hash>.gxp.tmp and renamed (R457): a power-off mid-write leaves no torn program.
 * COMPILE SHADERS (R457, gxm/xgl_seen.h): the render's program keys as first seen, in <title>/seen1.bin; the boot screen
 * compiles the ones whose shaders are in neither the pack nor the cache.
 *
 * A program keeps its default uniform buffers' contents (GL's per-program uniforms); a draw copies them into the
 * buffers GXM reserves when they changed (xgl_draw.c). A uniform found in both programs is written to both, as
 * vitaGL does. Locations are (program << 12) | (uniform + 1). */
#include "xgl.h"
#include <stdio.h>
#include <stdlib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include "xgl_seen.h"                         /* COMPILE SHADERS (R457): the seen list, at the end of this file */
#define XXH_INLINE_ALL
#include "xxhash_utils.h"

extern char g_xgl_cache_dir[96];
char *xgl_shark_log_take(void);

typedef struct {
    uint8_t used, vertex, failed;
    char *src; uint32_t len;
    SceGxmProgram *gxp;
    SceGxmShaderPatcherId id;
    char *log;
} xshader_t;
static xshader_t *g_sh;                      /* [XGL_SHADERS], name = index + 1 */
xgl_prog_t *g_xprog;                         /* [XGL_PROGRAMS], name = index */
GLuint g_xcur_prog;
static unsigned g_cache_hits, g_cache_writes, g_compiles, g_pack_hits, g_pack_misses;
/* vitaShaRK is one compiler: the render thread's glCompileShader and the renderer's compile thread (ASYNC SHADER
 * COMPILES, xgl_shader_compile_cache) take turns */
static SceUID g_shark_lock = -1;
/* gxm92 PIXEL SHADERS FAST (R474; GPU backend 12-21, research/gpu_psfast_1221; NOTES_R474 4 A, ADD96 BA328 / BA333; the NFSC
 * Vita port's change): a FRAGMENT source that starts with this line - the renderer's prog_texts writes it for a program
 * whose key has dbg bit 30 (dpl_ps_fastprec, menu PIXEL SHADERS FAST) - is compiled with vitaShaRK's fastprecision 1;
 * every other source as before (fastprecision 0). The line is part of the source, so its hash - the cache file's name and
 * the pack's key - is its own: the full-precision programs, their cache files and the pack are untouched, and the switch
 * back is instant. NOT EXACT (half precision may change the picture): the switch defaults OFF. The same text is in
 * dpl_render_vgl.c (k_ps_fast_tag): change both together. */
#define XGL_PS_FAST_TAG "// xv_fastprecision\n"
static int src_fast(const char *src, uint32_t len)
{
    return len >= sizeof XGL_PS_FAST_TAG - 1u && !memcmp(src, XGL_PS_FAST_TAG, sizeof XGL_PS_FAST_TAG - 1u);
}
static unsigned g_fast_compiles, g_fast_failed, g_reg_fast, g_reg_full;   /* gxm92: compiles / fails; fragment shaders registered */

/* The shader pack (xgl_shaderpack.c, made by mkshaderpack.py from a copy of the console's cache): compiled programs
 * built into the eboot, sorted by (hash, kind 0 vertex / 1 fragment). Optional: a build without it links these as 0
 * and goes to the cache file and the compiler as before. A program from the pack is read-only data that is never
 * freed (a compiled shader stays registered). */
typedef struct { uint64_t hash; uint32_t kind, off, size; } xgl_pack_ent;
extern const unsigned xgl_pack_count __attribute__((weak));
extern const xgl_pack_ent xgl_pack_index[] __attribute__((weak));
extern const uint8_t xgl_pack_data[] __attribute__((weak));
static const SceGxmProgram *pack_find(uint64_t hash, uint32_t kind)
{
    if (!&xgl_pack_count || !xgl_pack_index || !xgl_pack_data) return NULL;
    unsigned lo = 0, hi = xgl_pack_count;
    while (lo < hi) {
        const unsigned mid = (lo + hi) >> 1;
        const xgl_pack_ent *e = &xgl_pack_index[mid];
        if (e->hash < hash || (e->hash == hash && e->kind < kind)) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= xgl_pack_count || xgl_pack_index[lo].hash != hash || xgl_pack_index[lo].kind != kind) return NULL;
    const SceGxmProgram *g = (const SceGxmProgram *)(xgl_pack_data + xgl_pack_index[lo].off);
    if (sceGxmProgramCheck(g) < 0) { XFAIL("shader pack entry %llX (%c) is not a program: skipped\n", (unsigned long long)hash, kind ? 'f' : 'v'); return NULL; }
    return g;
}

void xgl_prog_init(void)
{
    g_sh = (xshader_t *)calloc(XGL_SHADERS, sizeof *g_sh);
    g_xprog = (xgl_prog_t *)calloc(XGL_PROGRAMS, sizeof *g_xprog);
    if (!g_sh || !g_xprog) XFAIL("shader / program tables: no memory\n");
    g_shark_lock = sceKernelCreateMutex("xgl_shark", 0, 0, NULL);
    if (g_shark_lock < 0) XFAIL("shader compiler lock 0x%08X: background compiles share the compiler unlocked\n", (unsigned)g_shark_lock);
    if (&xgl_pack_count && xgl_pack_index && xgl_pack_data)
        XLOG("GPU layer: shader pack in the eboot, %u programs\n", xgl_pack_count);
    else XLOG("GPU layer: no shader pack in this build (shaders from the cache or the compiler)\n");
}
static xshader_t *sh_of(GLuint h) { return h && h <= XGL_SHADERS && g_sh[h - 1].used ? &g_sh[h - 1] : NULL; }
static xgl_prog_t *prog_of(GLuint p) { return p && p < XGL_PROGRAMS && g_xprog[p].used ? &g_xprog[p] : NULL; }

GLuint glCreateShader(GLenum shaderType)
{
    for (unsigned i = 0; i < XGL_SHADERS; ++i) {
        if (g_sh[i].used) continue;
        memset(&g_sh[i], 0, sizeof g_sh[i]);
        g_sh[i].used = 1;
        g_sh[i].vertex = shaderType == GL_CG_VERTEX_SHADER_EXT || shaderType == GL_VERTEX_SHADER;
        return i + 1;
    }
    XONCE("glCreateShader: all %u shader names in use\n", XGL_SHADERS);
    return 0;
}
void glShaderSource(GLuint handle, GLsizei count, const GLchar *const *string, const GLint *length)
{
    xshader_t *s = sh_of(handle);
    if (!s || count < 0) return;
    uint32_t n = 0;
    for (GLsizei i = 0; i < count; ++i) n += length && length[i] >= 0 ? (uint32_t)length[i] : (uint32_t)strlen(string[i]);
    free(s->src);
    s->src = (char *)malloc(n + 1u);
    if (!s->src) { s->len = 0; return; }
    n = 0;
    for (GLsizei i = 0; i < count; ++i) {
        uint32_t l = length && length[i] >= 0 ? (uint32_t)length[i] : (uint32_t)strlen(string[i]);
        memcpy(s->src + n, string[i], l); n += l;
    }
    s->src[n] = 0; s->len = n;
}
static SceGxmProgram *cache_read(const char *path)
{
    SceUID f = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (f < 0) return NULL;
    int sz = (int)sceIoLseek(f, 0, SCE_SEEK_END);
    sceIoLseek(f, 0, SCE_SEEK_SET);
    uint8_t *b = sz > 8 ? (uint8_t *)malloc((size_t)sz) : NULL;
    if (!b || sceIoRead(f, b, (SceSize)sz) != sz) { sceIoClose(f); free(b); return NULL; }
    sceIoClose(f);
    uint32_t nmat; memcpy(&nmat, b, 4);
    uint32_t head = 4u * (1u + nmat);
    if (head >= (uint32_t)sz) { free(b); return NULL; }
    SceGxmProgram *g = (SceGxmProgram *)malloc((size_t)sz - head);
    if (g) memcpy(g, b + head, (size_t)sz - head);
    free(b);
    if (g && sceGxmProgramCheck(g) < 0) { XFAIL("shader cache file %s is not a program: compiled again\n", path); free(g); g = NULL; }
    return g;
}
static void cache_path(char *path, size_t n, int vertex, uint64_t hash)
{
    snprintf(path, n, "%s/%c/%02X/%llX.gxp", g_xgl_cache_dir, vertex ? 'v' : 'f', (unsigned)(hash >> 56), (unsigned long long)hash);
}
/* compile and write the cache file; the program (malloc'd) or NULL; *log the compiler's log (malloc'd, may be NULL) */
static SceGxmProgram *compile_to_cache(const char *src, uint32_t len, int vertex, const char *path, char **log)
{
    SceGxmProgram *g = NULL;
    if (g_shark_lock >= 0) sceKernelLockMutex(g_shark_lock, 1, NULL);
    uint32_t size = len;                       /* in: the source's length; out: the program's size (vitaShaRK) */
    const int fast = !vertex && src_fast(src, len);   /* gxm92: fastprecision for a tagged fragment source only */
    SceGxmProgram *c = shark_compile_shader_extended(src, &size, vertex ? SHARK_VERTEX_SHADER : SHARK_FRAGMENT_SHADER,
                                                     SHARK_OPT_FAST, 1, fast, 1);
    __atomic_add_fetch(&g_compiles, 1u, __ATOMIC_RELAXED);
    if (fast) __atomic_add_fetch(!(c && size) ? &g_fast_failed : &g_fast_compiles, 1u, __ATOMIC_RELAXED);
    if (c && size) {
        g = (SceGxmProgram *)malloc(size);
        if (g) memcpy(g, c, size);
        /* R457: written as <path>.tmp, then renamed: only <path> is ever read, so a power-off / kill mid-write leaves no
         * torn program (a stray .tmp is truncated by the next compile of the same hash) */
        char tmp[208];
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        SceUID f = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (f < 0) {   /* port (12-26): its subfolder (the hash's first byte) is made when first needed; before, all 512 at a first start */
            char dir[200];
            snprintf(dir, sizeof dir, "%.*s", (int)(strrchr(path, '/') - path), path);
            sceIoMkdir(dir, 0777);
            f = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        }
        if (f >= 0 && g) {
            const uint32_t nmat = 0;
            const int ok = sceIoWrite(f, &nmat, 4) == 4 && sceIoWrite(f, g, size) == (int)size;
            sceIoClose(f);
            if (ok && sceIoRename(tmp, path) >= 0) __atomic_add_fetch(&g_cache_writes, 1u, __ATOMIC_RELAXED);
            else {
                SceIoStat st;
                sceIoRemove(tmp);
                if (!ok) XFAIL("shader cache: short write of %s: not kept\n", tmp);
                else if (sceIoGetstat(path, &st) < 0) XFAIL("shader cache: can't rename %s\n", tmp);
                /* (else the other compiler wrote the same program first: the same bytes) */
            }
        } else if (f >= 0) { sceIoClose(f); sceIoRemove(tmp); }
        else XFAIL("shader cache: can't write %s (0x%08X)\n", tmp, (unsigned)f);
    }
    shark_clear_output();
    char *l = xgl_shark_log_take();
    if (g_shark_lock >= 0) sceKernelUnlockMutex(g_shark_lock, 1);
    if (log) *log = l; else free(l);
    return g;
}
/* ASYNC SHADER COMPILES (the renderer's dpl_shader_async): 1 when the source's program is in the pack or the cache
 * (glCompileShader then compiles nothing) */
int xgl_shader_cached(int vertex, const char *src, unsigned len)
{
    const uint64_t hash = XXH3_64bits(src, len);
    if (pack_find(hash, vertex ? 0u : 1u)) return 1;
    char path[200];
    cache_path(path, sizeof path, vertex, hash);
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0 && st.st_size > 8;
}
/* ... and the compile thread's half: compile the source into the cache file only (no GXM registration, which is the
 * render thread's); 1 when written. The compiler's log goes to the log when it fails. */
int xgl_shader_compile_cache(int vertex, const char *src, unsigned len)
{
    char path[200], *log = NULL;
    cache_path(path, sizeof path, vertex, XXH3_64bits(src, len));
    SceGxmProgram *g = compile_to_cache(src, len, vertex, path, &log);
    if (!g) XFAIL("background compile of a %s shader failed: %s\n", vertex ? "vertex" : "fragment", log ? log : "(no log)");
    free(log);
    free(g);
    return g != NULL;
}

void glCompileShader(GLuint handle)
{
    xshader_t *s = sh_of(handle);
    if (!s || !s->src) return;
    const uint64_t hash = XXH3_64bits(s->src, s->len);
    SceGxmProgram *g = (SceGxmProgram *)pack_find(hash, s->vertex ? 0u : 1u);
    const int from_pack = g != NULL;
    const int fast = !s->vertex && src_fast(s->src, s->len);   /* gxm92: never in the pack (made from the full-precision cache) */
    char path[200];
    cache_path(path, sizeof path, s->vertex, hash);
    if (from_pack) g_pack_hits++;
    else if (&xgl_pack_count && !fast && ++g_pack_misses <= 32u)  /* a shader the pack lacks: run mkshaderpack.py on a new cache copy */
        XLOG("GPU layer: shader pack miss %u: %c %llX (%u chars of source)\n", g_pack_misses, s->vertex ? 'v' : 'f',
             (unsigned long long)hash, (unsigned)s->len);
    if (!g && (g = cache_read(path)) != NULL) g_cache_hits++;
    else if (!g) {
        free(s->log);
        g = compile_to_cache(s->src, s->len, s->vertex, path, &s->log);
    }
    if (!g) { s->failed = 1; return; }
    int r = sceGxmShaderPatcherRegisterProgram(gxm_shader_patcher, g, &s->id);
    if (r < 0) { XFAIL("sceGxmShaderPatcherRegisterProgram 0x%08X\n", (unsigned)r); if (!from_pack) free(g); s->failed = 1; return; }
    s->gxp = g; s->failed = 0;
    if (!s->vertex) { if (fast) g_reg_fast++; else g_reg_full++; }   /* gxm92 */
    free(s->src); s->src = NULL;
}
void glGetShaderiv(GLuint handle, GLenum pname, GLint *params)
{
    xshader_t *s = sh_of(handle);
    if (!s) { *params = 0; return; }
    if (pname == GL_COMPILE_STATUS) *params = s->gxp != NULL;
    else if (pname == GL_INFO_LOG_LENGTH) *params = s->log ? (GLint)strlen(s->log) + 1 : 0;
    else { XONCE("glGetShaderiv 0x%X\n", pname); *params = 0; }
}
void glGetShaderInfoLog(GLuint handle, GLsizei maxLength, GLsizei *length, GLchar *infoLog)
{
    xshader_t *s = sh_of(handle);
    const char *l = s && s->log ? s->log : "";
    GLsizei n = (GLsizei)strlen(l);
    if (maxLength <= 0) { if (length) *length = 0; return; }
    if (n > maxLength - 1) n = maxLength - 1;
    memcpy(infoLog, l, (size_t)n); infoLog[n] = 0;
    if (length) *length = n;
}
void glDeleteShader(GLuint shad)
{
    xshader_t *s = sh_of(shad);
    if (!s || s->gxp) return;                 /* a compiled one stays registered: a program may use it */
    free(s->src); free(s->log);
    memset(s, 0, sizeof *s);
}

/* ---- programs ---- */
GLuint glCreateProgram(void)
{
    for (unsigned i = 1; i < XGL_PROGRAMS; ++i) {
        if (g_xprog[i].used) continue;
        memset(&g_xprog[i], 0, sizeof g_xprog[i]);
        g_xprog[i].used = 1;
        return i;
    }
    XONCE("glCreateProgram: all %u program names in use\n", XGL_PROGRAMS);
    return 0;
}
void glAttachShader(GLuint prog, GLuint shad)
{
    xgl_prog_t *p = prog_of(prog);
    xshader_t *s = sh_of(shad);
    if (!p || !s) return;
    if (s->vertex) p->vs = shad; else p->fs = shad;
}
void glBindAttribLocation(GLuint program, GLuint index, const GLchar *name)
{
    xgl_prog_t *p = prog_of(program);
    if (!p || index >= XGL_ATTRIBS || !name) return;
    free(p->bind[index]);
    size_t n = strlen(name) + 1;
    if ((p->bind[index] = (char *)malloc(n))) memcpy(p->bind[index], name, n);
}
static void unif_add(xgl_prog_t *p, const SceGxmProgramParameter *par, int vert, unsigned *cap)
{
    if (p->n_unif == *cap) {
        unsigned nc = *cap ? *cap * 2u : 16u;
        xgl_unif_t *nu = (xgl_unif_t *)realloc(p->unif, nc * sizeof *nu);
        if (!nu) return;
        p->unif = nu; *cap = nc;
    }
    xgl_unif_t *u = &p->unif[p->n_unif++];
    memset(u, 0, sizeof *u);
    u->p = par; u->vert = (uint8_t)vert; u->alias = 0xFFFF;
    if (sceGxmProgramParameterGetCategory(par) == SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
        u->sampler = 1; u->cube = sceGxmProgramParameterIsSamplerCube(par) != 0;
        u->res = (uint8_t)sceGxmProgramParameterGetResourceIndex(par);
    } else {
        unsigned a = sceGxmProgramParameterGetArraySize(par), c = sceGxmProgramParameterGetComponentCount(par);
        u->cap = (uint16_t)((a ? a : 1u) * (c ? c : 1u));
        u->off = (uint16_t)(sceGxmProgramParameterGetResourceIndex(par) * 4u);
        /* float4 arrays and single values sit contiguously at their offset (vitaGL's fast path): compared and
         * copied directly; anything else goes through sceGxmSetUniformDataF */
        u->f32 = sceGxmProgramParameterGetType(par) == SCE_GXM_PARAMETER_TYPE_F32 && (c == 4 || a <= 1);
    }
}
void glLinkProgram(GLuint progr)
{
    xgl_prog_t *p = prog_of(progr);
    if (!p) return;
    xshader_t *vs = sh_of(p->vs), *fs = sh_of(p->fs);
    if (!vs || !fs || !vs->gxp || !fs->gxp) { XFAIL("glLinkProgram %u: a shader is missing or did not compile\n", progr); return; }
    if (p->linked) { XONCE("glLinkProgram: a program linked again (kept as it was)\n"); return; }
    p->vid = vs->id; p->fid = fs->id; p->vgxp = vs->gxp; p->fgxp = fs->gxp;
    unsigned cap = 0;
    uint16_t taken = 0;
    for (unsigned i = 0; i < XGL_ATTRIBS; ++i) if (p->bind[i]) taken |= (uint16_t)(1u << i);
    /* the vertex program: its inputs (by glBindAttribLocation's names) and its default uniforms */
    unsigned n = sceGxmProgramGetParameterCount(p->vgxp);
    for (unsigned i = 0; i < n; ++i) {
        const SceGxmProgramParameter *par = sceGxmProgramGetParameter(p->vgxp, i);
        SceGxmParameterCategory cat = sceGxmProgramParameterGetCategory(par);
        if (cat == SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE) {
            const char *nm = sceGxmProgramParameterGetName(par);
            int gl = -1;
            for (unsigned k = 0; k < XGL_ATTRIBS && gl < 0; ++k) if (p->bind[k] && !strcmp(p->bind[k], nm)) gl = (int)k;
            if (gl < 0) {                     /* not bound by name: the lowest free index (vitaGL's defaults) */
                for (unsigned k = 0; k < XGL_ATTRIBS && gl < 0; ++k) if (!(taken & (1u << k))) gl = (int)k;
                if (gl >= 0) taken |= (uint16_t)(1u << gl);
                XONCE("glLinkProgram: input %s not bound by name: GL index %d\n", nm, gl);
            }
            if (gl < 0 || p->n_in >= XGL_ATTRIBS) continue;
            p->in_gl[p->n_in] = (uint8_t)gl;
            p->in_reg[p->n_in] = (uint16_t)sceGxmProgramParameterGetResourceIndex(par);
            p->n_in++;
        } else if (cat == SCE_GXM_PARAMETER_CATEGORY_UNIFORM && sceGxmProgramParameterGetContainerIndex(par) == 14) {
            unif_add(p, par, 1, &cap);
        } else if (cat == SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
            XONCE("glLinkProgram: a vertex texture (not handled)\n");
        }
    }
    /* the fragment program: samplers and default uniforms */
    n = sceGxmProgramGetParameterCount(p->fgxp);
    for (unsigned i = 0; i < n; ++i) {
        const SceGxmProgramParameter *par = sceGxmProgramGetParameter(p->fgxp, i);
        SceGxmParameterCategory cat = sceGxmProgramParameterGetCategory(par);
        if (cat == SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
            if (p->n_samp < SCE_GXM_MAX_TEXTURE_UNITS) p->samp[p->n_samp++] = p->n_unif;
            unif_add(p, par, 0, &cap);
        } else if (cat == SCE_GXM_PARAMETER_CATEGORY_UNIFORM && sceGxmProgramParameterGetContainerIndex(par) == 14) {
            unif_add(p, par, 0, &cap);
        }
    }
    for (unsigned a = 0; a < p->n_unif; ++a) {        /* a name in both programs: written to both */
        if (!p->unif[a].vert || p->unif[a].sampler) continue;
        const char *na = sceGxmProgramParameterGetName(p->unif[a].p);
        for (unsigned b = 0; b < p->n_unif; ++b)
            if (!p->unif[b].vert && !p->unif[b].sampler && !strcmp(na, sceGxmProgramParameterGetName(p->unif[b].p))) {
                p->unif[a].alias = (uint16_t)b; p->unif[b].alias = (uint16_t)a; break;
            }
    }
    p->vbuf_size = sceGxmProgramGetDefaultUniformBufferSize(p->vgxp);
    p->fbuf_size = sceGxmProgramGetDefaultUniformBufferSize(p->fgxp);
    if (p->vbuf_size) p->vbuf = calloc(1, p->vbuf_size);
    if (p->fbuf_size) p->fbuf = calloc(1, p->fbuf_size);
    p->vdirty = p->fdirty = 1;
    p->linked = 1;
}
void glGetProgramiv(GLuint program, GLenum pname, GLint *params)
{
    xgl_prog_t *p = prog_of(program);
    if (!p) { *params = 0; return; }
    if (pname == GL_LINK_STATUS) *params = p->linked;
    else if (pname == GL_ACTIVE_UNIFORMS) *params = p->n_unif;
    else { XONCE("glGetProgramiv 0x%X\n", pname); *params = 0; }
}
void glGetActiveUniform(GLuint prog, GLuint index, GLsizei bufSize, GLsizei *length, GLint *size, GLenum *type, GLchar *name)
{
    xgl_prog_t *p = prog_of(prog);
    if (!p || index >= p->n_unif) { if (length) *length = 0; if (bufSize > 0) name[0] = 0; return; }
    const xgl_unif_t *u = &p->unif[index];
    const char *nm = sceGxmProgramParameterGetName(u->p);
    GLsizei n = (GLsizei)strlen(nm);
    if (bufSize > 0) { if (n > bufSize - 1) n = bufSize - 1; memcpy(name, nm, (size_t)n); name[n] = 0; } else n = 0;
    if (length) *length = n;
    if (u->sampler) { *size = 1; *type = u->cube ? GL_SAMPLER_CUBE : GL_SAMPLER_2D; return; }
    unsigned a = sceGxmProgramParameterGetArraySize(u->p), c = sceGxmProgramParameterGetComponentCount(u->p);
    *size = (GLint)(a ? a : 1u);
    *type = c == 4 ? GL_FLOAT_VEC4 : c == 3 ? GL_FLOAT_VEC3 : c == 2 ? GL_FLOAT_VEC2 : GL_FLOAT;
}
GLint glGetUniformLocation(GLuint prog, const GLchar *name)
{
    xgl_prog_t *p = prog_of(prog);
    if (!p || !p->linked) return -1;
    for (int pass = 0; pass < 2; ++pass)      /* the vertex program's first, as vitaGL */
        for (unsigned i = 0; i < p->n_unif && i < 4095u; ++i)
            if ((int)p->unif[i].vert == !pass && !strcmp(sceGxmProgramParameterGetName(p->unif[i].p), name))
                return (GLint)((prog << 12) | (i + 1u));
    return -1;
}
void glUseProgram(GLuint program)
{
    g_xcur_prog = program;
    xgl_prog_t *p = prog_of(program);
    if (p) p->vdirty = p->fdirty = 1;        /* vitaGL uploads a newly used program's uniforms again */
    g_xdirty |= XD_PROGRAMS;
}
static xgl_unif_t *unif_of(GLint location, xgl_prog_t **pp)
{
    if (location <= 0) return NULL;
    xgl_prog_t *p = prog_of((GLuint)location >> 12);
    unsigned i = ((unsigned)location & 4095u) - 1u;
    if (!p || i >= p->n_unif) return NULL;
    *pp = p;
    return &p->unif[i];
}
static void unif_write(xgl_prog_t *p, xgl_unif_t *u, unsigned comps, const float *v)
{
    if (comps > u->cap) { XONCE("uniform %s: %u components written, it holds %u\n", sceGxmProgramParameterGetName(u->p), comps, u->cap); comps = u->cap; }
    void *buf = u->vert ? p->vbuf : p->fbuf;
    if (!buf || !comps) return;
    if (u->f32) {                             /* unchanged values leave the buffer clean: no new upload at the draw */
        uint8_t *dst = (uint8_t *)buf + u->off;
        const uint32_t bytes = comps * 4u;
        if (u->off + bytes > (u->vert ? p->vbuf_size : p->fbuf_size)) { XONCE("uniform %s past its buffer\n", sceGxmProgramParameterGetName(u->p)); return; }
        if (!memcmp(dst, v, bytes)) return;
        memcpy(dst, v, bytes);
    } else {
        int r = sceGxmSetUniformDataF(buf, u->p, 0, comps, v);
        if (r < 0) XONCE("sceGxmSetUniformDataF(%s) 0x%08X\n", sceGxmProgramParameterGetName(u->p), (unsigned)r);
    }
    if (u->vert) p->vdirty = 1; else p->fdirty = 1;
}
void glUniform4fv(GLint location, GLsizei count, const GLfloat *value)
{
    xgl_prog_t *p; xgl_unif_t *u = unif_of(location, &p);
    if (!u || u->sampler || count <= 0) return;
    unif_write(p, u, (unsigned)count * 4u, value);
    if (u->alias != 0xFFFF) unif_write(p, &p->unif[u->alias], (unsigned)count * 4u, value);
}
void glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3)
{
    const float v[4] = { v0, v1, v2, v3 };
    glUniform4fv(location, 1, v);
}
void glUniform1i(GLint location, GLint v0)
{
    xgl_prog_t *p; xgl_unif_t *u = unif_of(location, &p);
    if (!u) return;
    if (u->sampler) { u->unit = (uint8_t)(v0 >= 0 && v0 < XGL_UNITS ? v0 : 0); return; }
    const float f = (float)v0;
    unif_write(p, u, 1, &f);
}
GLboolean vglDirectGetProgram(GLuint prog, SceGxmShaderPatcherId *vid, const SceGxmProgram **vgxp, SceGxmShaderPatcherId *fid,
                              const SceGxmProgram **fgxp)
{
    xgl_prog_t *p = prog_of(prog);
    if (!p || !p->linked) return GL_FALSE;
    *vid = p->vid; *vgxp = p->vgxp; *fid = p->fid; *fgxp = p->fgxp;
    return GL_TRUE;
}
void xgl_prog_stats(unsigned *hits, unsigned *writes, unsigned *compiles) { *hits = g_cache_hits; *writes = g_cache_writes; *compiles = g_compiles; }
void xgl_pack_stats(unsigned *hits, unsigned *misses) { *hits = g_pack_hits; *misses = g_pack_misses; }
/* gxm92: fast fragment compiles and fails (any thread: the render thread, ASYNC SHADER COMPILES, COMPILE SHADERS); fragment
 * shaders registered fast / full precision since boot (the full ones include the port's own text, picture and clear programs) */
void xgl_psfast_stats(unsigned *compiled, unsigned *failed, unsigned *reg_fast, unsigned *reg_full)
{
    *compiled = __atomic_load_n(&g_fast_compiles, __ATOMIC_RELAXED); *failed = __atomic_load_n(&g_fast_failed, __ATOMIC_RELAXED);
    *reg_fast = g_reg_fast; *reg_full = g_reg_full;
}

/* ---- COMPILE SHADERS (R457, GPU backend 2026-11-22, research/gpu_seen_1122): the SEEN LIST (gxm/xgl_seen.h) ----------
 * The keys live in one array (appended only: a key below g_seen_n never changes) under g_seen_lock, with an open-addressed
 * index of SEEN_SLOTS slots (index + 1, 0 empty) for the dedupe. The writer thread (core 3, below the shader thread's
 * priority) appends the keys [g_seen_written, g_seen_n) to seen1.bin; xgl_seen_add only copies and signals. */
#define SEEN_MAGIC 0x314E5344u                 /* "DSN1" */
#define SEEN_FORMAT 1u
#define SEEN_FREC (XGL_SEEN_KEY + 4u)          /* on file: the key + its FNV-1a */
#define SEEN_CAP 4096u
#define SEEN_SLOTS 8192u                       /* 2 x SEEN_CAP: probes stay short */
typedef struct { uint32_t magic, format, key_version, reserved; } seen_head_t;
_Static_assert(sizeof(seen_head_t) == 16, "seen1.bin's header is 16 bytes");
static uint8_t *g_seen;                        /* [g_seen_cap][XGL_SEEN_KEY] */
static uint16_t *g_seen_slot;                  /* [SEEN_SLOTS] */
static unsigned g_seen_n, g_seen_cap, g_seen_written, g_seen_dropped, g_seen_wfail;
static int g_seen_loaded, g_seen_file_ok;      /* file_ok: seen1.bin has this list's header (appends go after it) */
static uint32_t g_seen_kv;
static SceUID g_seen_lock = -1, g_seen_sema = -1;
static char g_seen_path[128];

static uint32_t seen_fnv(const uint8_t *p)
{
    uint32_t h = 0x811C9DC5u;
    for (unsigned i = 0; i < XGL_SEEN_KEY; ++i) { h ^= p[i]; h *= 0x01000193u; }
    return h;
}
/* under the lock (or before the writer exists): 1 the key was added, 0 already there, -1 the list is full / no memory */
static int seen_insert(const uint8_t *k)
{
    const uint32_t h = seen_fnv(k);
    unsigned s = h & (SEEN_SLOTS - 1u);
    for (unsigned probe = 0; probe < SEEN_SLOTS; ++probe, s = (s + 1u) & (SEEN_SLOTS - 1u)) {
        const unsigned i = g_seen_slot[s];
        if (!i) break;
        if (!memcmp(g_seen + (size_t)(i - 1u) * XGL_SEEN_KEY, k, XGL_SEEN_KEY)) return 0;
    }
    if (g_seen_n >= SEEN_CAP) return -1;
    if (g_seen_n >= g_seen_cap) {              /* grows 256 -> 4096 keys (8 KB .. 128 KB) */
        const unsigned nc = g_seen_cap ? g_seen_cap * 2u : 256u;
        uint8_t *g = (uint8_t *)realloc(g_seen, (size_t)nc * XGL_SEEN_KEY);
        if (!g) return -1;
        g_seen = g; g_seen_cap = nc;
    }
    memcpy(g_seen + (size_t)g_seen_n * XGL_SEEN_KEY, k, XGL_SEEN_KEY);
    g_seen_slot[s] = (uint16_t)(++g_seen_n);
    return 1;
}
static void seen_rec(uint8_t *out, const uint8_t *k)
{
    memcpy(out, k, XGL_SEEN_KEY);
    const uint32_t h = seen_fnv(k);
    memcpy(out + XGL_SEEN_KEY, &h, 4);
}
/* the whole list to <path>.tmp, then over seen1.bin (remove + rename): a load that found a torn tail / bad records */
static int seen_rewrite(void)
{
    char tmp[136];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_seen_path);
    SceUID f = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (f < 0) { XFAIL("seen list: can't write %s (0x%08X)\n", tmp, (unsigned)f); return -1; }
    const seen_head_t hd = { SEEN_MAGIC, SEEN_FORMAT, g_seen_kv, 0u };
    int ok = sceIoWrite(f, &hd, sizeof hd) == (int)sizeof hd;
    uint8_t r[SEEN_FREC];
    for (unsigned i = 0; ok && i < g_seen_n; ++i) { seen_rec(r, g_seen + (size_t)i * XGL_SEEN_KEY); ok = sceIoWrite(f, r, SEEN_FREC) == (int)SEEN_FREC; }
    sceIoClose(f);
    if (ok) { sceIoRemove(g_seen_path); ok = sceIoRename(tmp, g_seen_path) >= 0; }
    if (!ok) { sceIoRemove(tmp); XFAIL("seen list: rewriting %s failed (the list stays in memory; appends start a new file)\n", g_seen_path); return -1; }
    return 0;
}
static int seen_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        if (sceKernelWaitSema(g_seen_sema, 1, NULL) < 0) { sceKernelDelayThread(100000); continue; }
        sceKernelLockMutex(g_seen_lock, 1, NULL);
        const unsigned a = g_seen_written, b = g_seen_n;
        const int fresh = !g_seen_file_ok;
        uint8_t *buf = b > a ? (uint8_t *)malloc((size_t)(b - a) * SEEN_FREC) : NULL;
        for (unsigned i = a; buf && i < b; ++i) seen_rec(buf + (size_t)(i - a) * SEEN_FREC, g_seen + (size_t)i * XGL_SEEN_KEY);
        sceKernelUnlockMutex(g_seen_lock, 1);
        if (b <= a) continue;
        if (!buf) { if (!g_seen_wfail++) XFAIL("seen list: no memory for %u records (kept in memory)\n", b - a); continue; }
        /* a new file starts with the header; else the records go after the ones on file (O_APPEND) */
        SceUID f = sceIoOpen(g_seen_path, fresh ? SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC : SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
        int ok = f >= 0;
        if (ok && fresh) { const seen_head_t hd = { SEEN_MAGIC, SEEN_FORMAT, g_seen_kv, 0u }; ok = sceIoWrite(f, &hd, sizeof hd) == (int)sizeof hd; }
        if (ok) ok = sceIoWrite(f, buf, (SceSize)((b - a) * SEEN_FREC)) == (int)((b - a) * SEEN_FREC);
        if (f >= 0) sceIoClose(f);
        free(buf);
        sceKernelLockMutex(g_seen_lock, 1, NULL);
        if (ok) { g_seen_written = b; g_seen_file_ok = 1; }
        sceKernelUnlockMutex(g_seen_lock, 1);
        if (!ok && !g_seen_wfail++) XFAIL("seen list: appending to %s failed (0x%08X): kept in memory, tried again at the next key\n", g_seen_path, (unsigned)f);
    }
    return 0;
}

int xgl_seen_load(uint32_t key_version)
{
    if (g_seen_loaded) return (int)g_seen_n;
    {   /* g_xgl_cache_dir = ux0:data/shader_cache/<title>/v2 (vglInitExtended): the list sits beside v2/ */
        const char *e = strrchr(g_xgl_cache_dir, '/');
        if (!g_xgl_cache_dir[0] || !e) { XFAIL("seen list: no shader cache directory yet (xgl_seen_load before the renderer's init)\n"); return -1; }
        snprintf(g_seen_path, sizeof g_seen_path, "%.*s/seen1.bin", (int)(e - g_xgl_cache_dir), g_xgl_cache_dir);
    }
    g_seen_slot = (uint16_t *)calloc(SEEN_SLOTS, sizeof *g_seen_slot);
    g_seen_lock = sceKernelCreateMutex("xgl_seen", 0, 0, NULL);
    g_seen_sema = sceKernelCreateSema("xgl_seen", 0, 0, 1 << 20, NULL);
    if (!g_seen_slot || g_seen_lock < 0 || g_seen_sema < 0) { XFAIL("seen list: no memory / kernel objects (0x%08X 0x%08X): COMPILE SHADERS off\n", (unsigned)g_seen_lock, (unsigned)g_seen_sema); return -1; }
    g_seen_kv = key_version;
    unsigned recs = 0, bad = 0, dup = 0, torn = 0, full = 0;
    const char *what = "new";
    SceUID f = sceIoOpen(g_seen_path, SCE_O_RDONLY, 0);
    if (f >= 0) {
        const int sz = (int)sceIoLseek(f, 0, SCE_SEEK_END);
        sceIoLseek(f, 0, SCE_SEEK_SET);
        seen_head_t hd;
        if (sz < (int)sizeof hd || sceIoRead(f, &hd, sizeof hd) != (int)sizeof hd || hd.magic != SEEN_MAGIC || hd.format != SEEN_FORMAT) {
            sceIoClose(f);
            char old[140]; snprintf(old, sizeof old, "%.*sbad.bin", (int)(strlen(g_seen_path) - 3), g_seen_path);   /* seen1.bad.bin */
            sceIoRemove(old); sceIoRename(g_seen_path, old);
            XFAIL("seen list: %s is not a seen list (size %d): moved to %s, the list starts empty\n", g_seen_path, sz, old);
            what = "replaced (not a seen list)";
        } else if (hd.key_version != key_version) {
            sceIoClose(f);
            char old[140]; snprintf(old, sizeof old, "%.*sv%u.bin", (int)(strlen(g_seen_path) - 3), g_seen_path, (unsigned)hd.key_version);   /* seen1.v<old>.bin */
            sceIoRemove(old); sceIoRename(g_seen_path, old);
            XLOG("GPU layer: seen list: key version %u on file, %u in this build: moved to %s, the list starts empty\n",
                 (unsigned)hd.key_version, (unsigned)key_version, old);
            what = "restarted (a new key version)";
        } else {
            const unsigned body = (unsigned)sz - (unsigned)sizeof hd;
            recs = body / SEEN_FREC; torn = body % SEEN_FREC;
            uint8_t *b = recs ? (uint8_t *)malloc((size_t)recs * SEEN_FREC) : NULL;
            if (recs && (!b || sceIoRead(f, b, (SceSize)(recs * SEEN_FREC)) != (int)(recs * SEEN_FREC))) {
                XFAIL("seen list: can't read %s's %u records: the list starts empty\n", g_seen_path, recs);
                recs = 0; bad = 1;
            }
            sceIoClose(f);
            for (unsigned i = 0; i < recs; ++i) {
                const uint8_t *r = b + (size_t)i * SEEN_FREC;
                uint32_t h; memcpy(&h, r + XGL_SEEN_KEY, 4);
                if (h != seen_fnv(r)) { bad++; continue; }
                const int k = seen_insert(r);
                if (k == 0) dup++; else if (k < 0) full++;
            }
            free(b);
            g_seen_file_ok = 1;
            what = "loaded";
            if (bad || torn || dup || full) {   /* the file as the list has it, so appends land on record boundaries */
                if (seen_rewrite() < 0) g_seen_file_ok = 0;
                what = "loaded and rewritten";
            }
        }
    }
    g_seen_written = g_seen_file_ok ? g_seen_n : 0u;
    /* gxm57: a relative priority may go to +31 at most (160 + 31 = 191, the lowest user priority): +40 was refused with
     * 0x80028023 ILLEGAL_PRIORITY on R458, so the writer never ran. +30 = 190, one above the lowest (dpl_log's 191). */
    SceUID t = sceKernelCreateThread("xgl_seen", seen_thread, 0x10000100 + 30, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) XFAIL("seen list: writer thread 0x%08X: new keys stay in memory only\n", (unsigned)t);
    g_seen_loaded = 1;
    XLOG("GPU layer: seen list %s (%s): %u programs, key version %u (%u records on file, %u bad, %u duplicate, %u full, %u torn bytes)\n",
         g_seen_path, what, g_seen_n, (unsigned)key_version, recs, bad, dup, full, torn);
    return (int)g_seen_n;
}

void xgl_seen_add(const void *key32)
{
    if (!g_seen_loaded) { XONCE("seen list: xgl_seen_add before xgl_seen_load: keys not recorded\n"); return; }
    sceKernelLockMutex(g_seen_lock, 1, NULL);
    const int k = seen_insert((const uint8_t *)key32);
    if (k < 0) g_seen_dropped++;
    sceKernelUnlockMutex(g_seen_lock, 1);
    if (k > 0) sceKernelSignalSema(g_seen_sema, 1);
    else if (k < 0 && g_seen_dropped == 1) XFAIL("seen list full (%u programs) or no memory: new programs not recorded\n", SEEN_CAP);
}

static unsigned g_seen_last[4];               /* the last xgl_seen_compile: have, compiled, failed, unresolvable */
void xgl_seen_last(unsigned *have, unsigned *compiled, unsigned *failed, unsigned *unresolvable)
{
    if (have) *have = g_seen_last[0];
    if (compiled) *compiled = g_seen_last[1];
    if (failed) *failed = g_seen_last[2];
    if (unresolvable) *unresolvable = g_seen_last[3];
}
void xgl_seen_stats(unsigned *keys, unsigned *on_file, unsigned *dropped)
{
    if (keys) *keys = g_seen_n;
    if (on_file) *on_file = g_seen_written;
    if (dropped) *dropped = g_seen_dropped;
}

int xgl_seen_compile(int (*texts)(const void *key32, char **vtext, char **ftext),
                     void (*progress)(int done, int total, int compiled, void *u), int (*cancel)(void *u), void *u)
{
    if (!g_seen_loaded) { XFAIL("COMPILE SHADERS: the seen list was not loaded\n"); return -1; }
    sceKernelLockMutex(g_seen_lock, 1, NULL);
    const unsigned n = g_seen_n;
    sceKernelUnlockMutex(g_seen_lock, 1);
    unsigned have = 0, compiled = 0, failed = 0, unres = 0, done = 0, nfail = 0;
    uint64_t fail_h[64];                       /* this run's failed sources (by hash and kind): tried once, not per key */
    int stopped = -1;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    for (unsigned i = 0; i < n && stopped < 0; ++i) {
        uint8_t key[XGL_SEEN_KEY];
        sceKernelLockMutex(g_seen_lock, 1, NULL);   /* (the array may move when a key is added) */
        memcpy(key, g_seen + (size_t)i * XGL_SEEN_KEY, XGL_SEEN_KEY);
        sceKernelUnlockMutex(g_seen_lock, 1);
        char *src[2] = { NULL, NULL };
        if (!texts || texts(key, &src[0], &src[1]) < 0 || !src[0] || !src[1]) {
            unres++;
            if (unres <= 8) XFAIL("COMPILE SHADERS: key %u of %u no longer resolves (vs %08X, ps %08X): skipped\n", i + 1u, n,
                                  (unsigned)(key[0] | key[1] << 8 | key[2] << 16 | (uint32_t)key[3] << 24),
                                  (unsigned)(key[8] | key[9] << 8 | key[10] << 16 | (uint32_t)key[11] << 24));
        } else
            for (int s = 0; s < 2; ++s) {           /* s 0 the vertex shader, 1 the fragment one */
                if (cancel && cancel(u)) { stopped = (int)i; break; }
                const uint32_t len = (uint32_t)strlen(src[s]);
                const uint64_t hash = XXH3_64bits(src[s], len);
                char path[200];
                cache_path(path, sizeof path, s == 0, hash);
                SceIoStat st;
                if (pack_find(hash, (uint32_t)s) || (sceIoGetstat(path, &st) >= 0 && st.st_size > 8)) { have++; continue; }
                const uint64_t hk = hash ^ (uint64_t)s;
                unsigned fi = 0;
                while (fi < nfail && fail_h[fi] != hk) fi++;
                if (fi < nfail) continue;               /* failed earlier in this run */
                char *log = NULL;
                SceGxmProgram *g = compile_to_cache(src[s], len, s == 0, path, &log);
                if (g) compiled++;
                else {
                    if (nfail < 64u) fail_h[nfail++] = hk;
                    if (++failed <= 8) XFAIL("COMPILE SHADERS: a %s shader of key %u failed: %s\n", s ? "fragment" : "vertex", i + 1u, log ? log : "(no log)");
                }
                free(log);
                free(g);
            }
        free(src[0]); free(src[1]);
        if (stopped < 0) { done = i + 1u; if (progress) progress((int)done, (int)n, (int)compiled, u); }
    }
    g_seen_last[0] = have; g_seen_last[1] = compiled; g_seen_last[2] = failed; g_seen_last[3] = unres;
    char at[40] = "";
    if (stopped >= 0) snprintf(at, sizeof at, ", CANCELLED at key %d", stopped + 1);
    XLOG("GPU layer: COMPILE SHADERS: %u of %u programs, shaders already there %u, compiled %u, failed %u, keys not resolvable %u%s, %u ms\n",
         done, n, have, compiled, failed, unres, at, (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000));
    return (int)compiled;
}
/* ---- end of COMPILE SHADERS ---- */
