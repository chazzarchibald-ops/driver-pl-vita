/* SPRITES NATIVE (recchain RC-23, 2026-12-21, ADD96 BA327). The three sprite builders of a frame by hand, on core 0:
 *   0x1A1C50  the sky's 34 pieces: the piece's matrix between two keys (0x1E6AD0), its colour, 4 corners each, 48-byte vertices, the mesh drawn
 *   0x1212A0  the 50 particle quads: 6 vertices each in a buffer on the guest stack, drawn by 0x2529F0 / 0x250340
 *   0x12A000  the 6 flares x 3 layers: turned quads facing the camera, the mesh drawn
 * `int dpl_sprnat_native = 0;` (menu SPRITES NATIVE): 1 = the timed copies of 0x1A3BB0 (dpl_skysplit_hle.c) and 0x11EAB0 (dpl_fxsplit_hle.c)
 * call the functions below first.
 * Two steps each: guest objects -> one plain record a sprite (sp_*_rec), records -> vertices (sp_*_vtx). The second takes plain pointers only and
 * reads nothing but the records (and their corners), so a vertex shader can take its place later.
 * Exact: the same values in the same guest words outside the dead stack, the same guest calls in the same order with the same esp / ebp / ebx /
 * esi / edi (SSE steps in float, x87 steps in double, rounded where the original stores; no NEON float: it flushes denormals). NOT written:
 * (the game's instructions are left out here)
 * written as the original leaves it: later code reads some of it (sp_flare_frame). The words of the frame a callee is handed (the quads'
 * buffer and both descriptors at 0x1212A0, the matrix at 0x12A000) are written where the original has them.
 * Returns 0, with nothing written and nothing called, for a case left to the original (a piece with more than 4 corners, an object over a page
 * the host memory does not continue on).
 * The constants are the image's .rdata words (tools/constchk.py). */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
void f_00181D60(xctx *c); void f_00181C60(xctx *c);
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(XH_HARNESS)
int dpl_sprnat_native = 0;
#else
int dpl_sprnat_native = 1;   /* R474, BA335: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_sprnat_n[7];          /* with the switch on: calls of 1A1C50, 1212A0, 12A000; sprites of each; calls left to the original */
#if defined(XH_HARNESS)
int xh_spr_mut;                    /* (the tests' planted faults) */
#define SP_MUT(n) (xh_spr_mut == (n))
#else
#define SP_MUT(n) 0
#endif
#define SP_AI static inline __attribute__((always_inline))
#define SP_NI static __attribute__((noinline))
#define SP_UNLIKELY(x) __builtin_expect(!!(x), 0)
typedef uint32_t sp_u __attribute__((may_alias));
#define SP_HPI   0x1.921fb6p+0f
#define SP_PI    0x1.921fb6p+1f

/* ---- plain maths --------------------------------------------------------------------------------------------------------------------- */
SP_AI void sp_cp4(float *d, const float *s)
{
    const sp_u *a = (const sp_u *)s; sp_u *b = (sp_u *)d;
    const uint32_t w0 = a[0], w1 = a[1], w2 = a[2], w3 = a[3];
    b[0] = w0; b[1] = w1; b[2] = w2; b[3] = w3;
}
typedef struct { double m[4][3]; } sp_dm;       /* a matrix's x, y, z columns */
SP_AI void sp_dm_of(sp_dm *d, const float *m) { for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j) d->m[i][j] = (double)m[4 * i + j]; }
/* 0x2A6020 (the fourth component is not used by any of the three) */
SP_AI void sp_xf(float *o, const float *v, const sp_dm *d)
{
    const double a = v[0], b = v[1], e = v[2], f = v[3];
    double x = a * d->m[0][0], y = a * d->m[0][1], z = a * d->m[0][2];
    x += b * d->m[1][0]; y += b * d->m[1][1]; z += b * d->m[1][2];
    x += e * d->m[2][0]; y += e * d->m[2][1]; z += e * d->m[2][2];
    x += f * d->m[3][0]; y += f * d->m[3][1]; z += f * d->m[3][2];
    o[0] = (float)x; o[1] = (float)y; o[2] = (float)z;
}
/* 0x11180 / 0x11050 of one angle, as the two floats their callers store */
SP_NI void sp_cossin(float x, float *co, float *si)
{
    float s = x * x; double g = 1.0;
    if (s > 0x1.3bd3cep+3f) {
        const double t = ((double)x + (double)SP_PI) * (double)0x1.45f306p-3f;
        double r;
        if (t > -2147483648.0 && t < 2147483647.0) { const int32_t i = (int32_t)t; r = (double)i; if (r > t) r -= 1.0; } else r = floor(t);
        const double d = (double)x - r * (double)0x1.921fb6p+2f;
        x = (float)d; s = (float)(d * (double)x);
    }
    if (x > SP_HPI) { x = SP_PI - x; s = x * x; if (!SP_MUT(1)) g = -1.0; *si = 1.0f; }
    else if (-SP_HPI > x) { x = x + SP_PI; s = x * x; g = -1.0; *si = -1.0f; }
    else *si = 1.0f;
    const double q = (double)s;
    double c = q * (double)0x1.f07c2p-8f - 1.0;
    c = c * q * (double)0x1.6c16c2p-7f + 1.0; c = c * q * (double)0x1.24924ap-6f - 1.0; c = c * q * (double)0x1.111112p-5f + 1.0;
    c = c * q * (double)0x1.555556p-4f - 1.0; c = c * q * 0.5 + 1.0;
    double p = q * (double)0x1.a41a42p-8f - 1.0;
    p = p * q * (double)0x1.29e412p-7f + 1.0; p = p * q * (double)0x1.c71c72p-7f - 1.0; p = p * q * (double)0x1.861862p-6f + 1.0;
    p = p * q * (double)0x1.99999ap-5f - 1.0; p = p * q * (double)0x1.555556p-3f + 1.0;
    *co = (float)(c * g); *si = (float)(p * (double)*si * (double)x);
}
/* 0x75B70 */
SP_AI void sp_norm(float *o, const float *v)
{
    const double x = v[0], y = v[1], z = v[2], w = v[3];
    const double i = 1.0 / sqrt(((w * w + z * z) + y * y) + x * x);
    o[0] = (float)(i * x); o[1] = (float)(i * y); o[2] = (float)(i * z); o[3] = (float)(i * w);
}
/* 0x553D0 (its fourth component is 0) */
SP_AI void sp_cross(float *o, const float *a, const float *b)
{
    const float x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
    o[0] = x; o[1] = y; o[2] = z; o[3] = 0.0f;
}
/* 0x7B760, four times (0x7B7D0) */
SP_AI int sp_near(const float *a, const float *b)
{
    for (int i = 0; i < 4; ++i) { float t = fabsf(a[i] * 2.0f); if (1.0f > t) t = 1.0f; if (!(t * 0x1.4f8b58p-18f > fabsf(a[i] - b[i]))) return 0; }
    return 1;
}
/* 0x1E6AD0(M, A, B, f, 1, 2): the matrix between two keys */
SP_AI void sp_between(float *m, const float *a, const float *b, float f)
{
    if (sp_near(a, b) && sp_near(a + 4, b + 4) && sp_near(a + 8, b + 8) && sp_near(a + 12, b + 12)) { for (int i = 0; i < 16; i += 4) sp_cp4(m + i, a + i); return; }
    const float u = 1.0f - f; float t[4];
    for (int i = 4; i < 16; ++i) m[i] = u * a[i] + b[i] * f;
    sp_norm(m + 4, m + 4); sp_cross(t, m + 4, m + 8); sp_norm(m, t); sp_cross(m + 8, m, m + 4);
}

/* ---- guest memory -------------------------------------------------------------------------------------------------------------------- */
/* n bytes to read at a: their host address, or NULL */
SP_AI const uint8_t *sp_in(xctx *restrict c, uint32_t a, uint32_t n)
{
    DPL_LOCAL_BASES(c);
    const uint8_t *const h = (const uint8_t *)X_G(a);
    if (SP_UNLIKELY(a & 3u)) return NULL;
    for (uint32_t k = 0x1000u - (a & 0xFFFu); k < n; k += 0x1000u) if ((const uint8_t *)X_G(a + k) != h + k) return NULL;
    return h;
}
/* n bytes of vertices at a: their host address, or t (sp_put writes them out then) */
SP_AI float *sp_out(xctx *restrict c, uint32_t a, uint32_t n, float *t)
{
    if (SP_UNLIKELY(!sp_in(c, a, n))) return t;
    DPL_LOCAL_BASES(c);
    return (float *)X_GWN(a, n);
}
SP_AI void sp_put(xctx *restrict c, uint32_t a, uint32_t n, const float *t, const float *v)
{
    if (SP_UNLIKELY(v == t)) { DPL_LOCAL_BASES(c); for (uint32_t k = 0; k < n; k += 4u) X_W32(a + k) = ((const sp_u *)t)[k >> 2]; }
}
 
typedef struct { uint32_t esp, ebx, ebp, esi, edi; } sp_fr;
SP_AI void sp_enter(xctx *restrict c, sp_fr *f, uint32_t n)
{
    f->esp = c->r[4]; f->ebx = c->r[3]; f->ebp = c->r[5]; f->esi = c->r[6]; f->edi = c->r[7];
    c->r[3] = f->esp - 4u; c->r[5] = (f->esp - 12u) & ~15u; c->r[4] = c->r[5] - n - 8u;
}
SP_AI void sp_leave(xctx *restrict c, const sp_fr *f, uint32_t args)
{
    c->r[4] = f->esp + 4u + 4u * args; c->r[3] = f->ebx; c->r[5] = f->ebp; c->r[6] = f->esi; c->r[7] = f->edi;
}
 
SP_AI uint32_t sp_vcall(xctx *restrict c, uint32_t ob, uint32_t slot, uint32_t ret)
{
    DPL_LOCAL_BASES(c);
    const uint32_t vt = X_M32(ob);
    c->r[1] = ob; c->r[2] = vt;
    const uint32_t f = X_M32(vt + slot);
    X_PUSH32(ret); xv_call(c, f);
    return c->r[0];
}
SP_AI void sp_ident(xctx *restrict c, uint32_t a)
{
    DPL_LOCAL_BASES(c);
    for (uint32_t i = 0; i < 16u; ++i) DPL_SW32(a + 4u * i) = i % 5u ? 0u : 0x3F800000u;
}

/* ---- the sky's pieces, 0x1A1C50(ecx = sky, f) ------------------------------------------------------------------------------------------ */
typedef struct { float m[16], col[4]; const float *p; } sp_sky;      /* p: corners of 6 floats: x y z w, u v */
#define SP_NSKY 34u
SP_NI int sp_sky_rec(xctx *restrict c, uint32_t o, float f, sp_sky *r)
{
    const float u = 1.0f - f;
    const uint8_t *h = sp_in(c, o + 0x5B0u, SP_NSKY * 0xB0u);
    if (SP_UNLIKELY(!h)) return 0;
    for (uint32_t i = 0; i < SP_NSKY; ++i, h += 0xB0, ++r) {
        const float *const k = (const float *)h;                      /* +0 key A, +40h key B, +80h colour A, +90h colour B, +A8h the corners */
        if (SP_UNLIKELY(!(r->p = (const float *)sp_in(c, ((const sp_u *)k)[42], 0x60u)))) return 0;
        sp_between(r->m, k, k + 16, f);
        for (int j = 0; j < 4; ++j) r->col[j] = k[36 + j] * f + k[32 + j] * u;
    }
    return 1;
}
SP_AI void sp_sky_vtx(float *restrict v, const sp_sky *restrict r, uint32_t n)
{
    sp_dm d; sp_dm_of(&d, r->m);
    const float *p = r->p; const float cr = r->col[0], cg = r->col[1], cb = r->col[2], ca = r->col[3];
    for (; n; --n, v += 12, p += 6) {
        sp_xf(v, p, &d);
        v[3] = 0.0f; v[4] = 1.0f; v[5] = 0.0f; ((sp_u *)v)[6] = ((const sp_u *)p)[4]; ((sp_u *)v)[7] = ((const sp_u *)p)[5];
        v[8] = cr; v[9] = cg; v[10] = cb; v[11] = SP_MUT(2) ? cb : ca;
    }
}
int dpl_sprnat_1a1c50(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t o = c->r[1], fa = X_ARG(0), n = X_M32(o + 0x243Cu); float f; memcpy(&f, &fa, 4);
    sp_sky r[SP_NSKY];
    if (SP_UNLIKELY(n > 4u || !sp_sky_rec(c, o, f, r))) { ++dpl_sprnat_n[6]; return 0; }
    sp_fr fr; sp_enter(c, &fr, 0xA8u);
    c->r[6] = o;
    const uint32_t v = sp_vcall(c, X_M32(o + 0x248Cu), 8u, 0x1A1C7Eu), b = n * 48u;
    float t[48];
    if (b) for (uint32_t i = 0, a = v; i < SP_NSKY; ++i, a += b) { float *const q = sp_out(c, a, b, t); sp_sky_vtx(q, &r[i], n); sp_put(c, a, b, t, q); }
    c->r[6] = o; c->r[7] = o + 0x644u + SP_NSKY * 0xB0u;
    X_PUSH32(X_M32(o + 0x243Cu) * SP_NSKY); X_PUSH32(0u);
    sp_vcall(c, X_M32(o + 0x248Cu), 0xCu, 0x1A1E85u);
    sp_leave(c, &fr, 1u);
    ++dpl_sprnat_n[0]; dpl_sprnat_n[3] += SP_NSKY;
    return 1;
}

/* ---- the particle quads, 0x1212A0(ecx = list, device, dt) -------------------------------------------------------------------------------- */
typedef struct { float m[16], col[4]; const float *p; uint32_t i; } sp_quad;      /* p: 4 corners x y z w; i: the place in the buffer */
#define SP_NQUAD 50u
SP_NI uint32_t sp_quad_rec(const uint8_t *restrict h, float dt, sp_quad *restrict r)
{
    const float k = dt * 0.5f + *(const float *)h; const sp_quad *const r0 = r;
    for (uint32_t i = 0; i < SP_NQUAD; ++i) {
        const uint8_t *const s = h + 0x1A0 + i * 0x60u; const float *const e = (const float *)s;   /* +0 matrix, +40h step, +50h life, +58h colour */
        const int32_t life = *(const int32_t *)(s + 0x50);
        if (life <= 0) continue;
        for (int j = 0; j < 16; j += 4) sp_cp4(r->m + j, e + j);
        const uint16_t *const w = (const uint16_t *)(s + 0x58);
        r->col[0] = (float)(int32_t)w[0] * 0x1p-16f; r->col[1] = (float)(int32_t)w[1] * 0x1p-16f; r->col[2] = (float)(int32_t)w[2] * 0x1p-16f;
        r->col[3] = life < (SP_MUT(3) ? 99 : 100) ? (float)life * 0x1.47ae14p-7f : 1.0f;
        if (w[3] == 1u) for (int j = 0; j < 4; ++j) r->m[12 + j] = r->m[12 + j] + e[16 + j] * k;
        r->p = (const float *)(h + 0x1468 + i * 0x40u); r->i = i; ++r;
    }
    return (uint32_t)(r - r0);
}
SP_AI void sp_quad_v(float *restrict v, const float *restrict p, const float *restrict col)
{
    v[0] = p[0]; v[1] = p[1]; v[2] = p[2]; v[3] = 0.0f; v[4] = 1.0f; v[5] = v[6] = v[7] = 0.0f; v[8] = col[0]; v[9] = col[1]; v[10] = col[2]; v[11] = col[3];
}
/* n sprites of zeros (288 bytes each) */
SP_AI void sp_zero(float *v, uint32_t n)
{
#if defined(__ARM_NEON)
    const uint32x4x2_t z = { { vdupq_n_u32(0u), vdupq_n_u32(0u) } };
    for (n *= 9u; n; --n, v += 8) vst1q_u32_x2((uint32_t *)v, z);
#else
    memset(v, 0, 288u * n);
#endif
}
SP_NI void sp_quad_vtx(float *restrict v, const sp_quad *restrict r, uint32_t n)
{
    uint32_t i = 0;
    for (; n; --n, ++r, ++i) {
        if (r->i != i) { sp_zero(v + 72u * i, r->i - i); i = r->i; }
        sp_dm d; float p[4][4]; float *const q = v + 72u * i; sp_dm_of(&d, r->m);
        for (int j = 0; j < 4; ++j) sp_xf(p[j], r->p + 4 * j, &d);
        const float col[4] = { r->col[0], r->col[1], r->col[2], r->col[3] };
        sp_quad_v(q, p[0], col); sp_quad_v(q + 12, p[1], col); sp_quad_v(q + 24, p[2], col);
        sp_quad_v(q + 36, p[3], col); sp_quad_v(q + 48, p[0], col); sp_quad_v(q + 60, p[SP_MUT(4) ? 1 : 2], col);
    }
    if (i < SP_NQUAD) sp_zero(v + 72u * i, SP_NQUAD - i);
}
int dpl_sprnat_1212a0(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t o = c->r[1], dev = X_ARG(0), ta = X_ARG(1); float dt; memcpy(&dt, &ta, 4);
    if ((int32_t)X_M32(o + 0x1464u) <= 0) { c->r[4] += 12u; ++dpl_sprnat_n[1]; return 1; }
    const uint8_t *const h = sp_in(c, o, 0x20E8u);
    if (SP_UNLIKELY(!h)) { ++dpl_sprnat_n[6]; return 0; }
    sp_quad r[SP_NQUAD];
    const uint32_t n = sp_quad_rec(h, dt, r);
    sp_fr fr; sp_enter(c, &fr, 0x39E8u);
    const uint32_t B = c->r[5], buf = B - 0x39E0u;
    sp_quad_vtx((float *)X_GWN(buf, 0x3840u), r, n);                 /* (the guest stack is one block of host memory) */
    DPL_SW32(B - 0x100u) = 0x12Cu; DPL_SW32(B - 0xFCu) = buf; DPL_SW32(B - 0xF8u) = 0x4310000u;
    /* the constructor 0x1211E0's words, which end up in the second descriptor */
    DPL_SW32(B - 0xB0u) = DPL_SW32(B - 0xACu) = DPL_SW32(B - 0xA8u) = 0x3F800000u; DPL_SW32(B - 0xA4u) = 0u;
    DPL_SW32(B - 0xA0u) = 0u; DPL_SW32(B - 0x9Cu) = 0xCCCCCCCCu; DPL_SW32(B - 0x98u) = 1u; DPL_SW32(B - 0x94u) = 0u;
    c->r[6] = o; c->r[7] = 0x12Cu;
    X_PUSH32(c->r[0] = B - 0x100u);
    sp_vcall(c, X_M32(o + 4u), 0x28u, 0x121BADu);
    sp_ident(c, B - 0xF0u);
    DPL_SW32(B - 0x9Cu) = 0x4310000u; DPL_SW32(B - 0x90u) = 0x12Cu;
    X_PUSH32(c->r[0] = B - 0xF0u);
    sp_vcall(c, dev, 0x5Cu, 0x121CB7u);
    sp_leave(c, &fr, 2u);
    ++dpl_sprnat_n[1]; dpl_sprnat_n[4] += n;
    return 1;
}

/* ---- the flares, 0x12A000(ecx = flares, camera) ------------------------------------------------------------------------------------------- */
typedef struct { float p[3], size, co, si, col[4]; } sp_flare;       /* one layer of one flare: place, size, turn, colour */
typedef struct { float right[4], up[4], n[4], at[4]; } sp_cam;
SP_AI void sp_flare_v(float *restrict v, const float *restrict p, const float *restrict n, const float *restrict col, float s, float t)
{
    v[0] = p[0]; v[1] = p[1]; v[2] = p[2]; v[3] = n[0]; v[4] = n[1]; v[5] = n[2]; v[6] = s; v[7] = t; v[8] = col[0]; v[9] = col[1]; v[10] = col[2]; v[11] = col[3];
}
static const float sp_flare_k[4][2] = { { -0x1.47ae14p-2f, 0x1.0a3d7p-3f }, { 0x1.47ae14p-2f, 0x1.0a3d7p-3f }, { 0x1.47ae14p-2f, 0x1.ccccccp-2f }, { -0x1.47ae14p-2f, 0x1.ccccccp-2f } };
SP_NI void sp_flare_vtx(float *restrict v, const sp_flare *restrict r, const sp_cam *restrict m)
{
    const float (*const k)[2] = sp_flare_k;
    const double co = r->co, si = r->si, ms = -si; float p[4][3];
    for (int j = 0; j < 4; ++j) {
        const double kx = k[j][0], ky = k[j][1];
        const float x = (float)((kx * co + ky * ms) + 0.0), y = (float)((kx * si + ky * co) + 0.0);
        for (int i = 0; i < 3; ++i) p[j][i] = (m->up[i] * y + m->right[i] * x) * r->size * 1.5f + r->p[i];
    }
    sp_flare_v(v, p[0], m->n, r->col, 1.0f, 0.0f); sp_flare_v(v + 12, p[1], m->n, r->col, 1.0f, 1.0f); sp_flare_v(v + 24, p[2], m->n, r->col, 0.0f, 1.0f);
    sp_flare_v(v + 36, p[0], m->n, r->col, 1.0f, 0.0f); sp_flare_v(v + 48, p[2], m->n, r->col, 0.0f, 1.0f); sp_flare_v(v + 60, p[3], m->n, r->col, 0.0f, SP_MUT(5) ? 1.0f : 0.0f);
}
/* The original's frame as it stands at the return (h: its ebp). The next functions' uninitialised locals land on it, and one of them copies the
 * unset halves into vertices the renderer is given (found by the overwrite runs), so the native leaves the same words: all of them, since which are
 * read depends on the reader's depth. l: the last layer built, w: the last flare's place, eye distance and unit vectors (4 components each). */
typedef struct { float pos[4], d[4], u[4], uk[4], rad, size, al, ang; } sp_last;
SP_AI void sp_f4(uint8_t *restrict h, int a, float x, float y, float z, float w) { float *const q = (float *)(h - a); q[0] = x; q[1] = y; q[2] = z; q[3] = w; }
SP_AI void sp_f42(uint8_t *restrict h, int a, int b, const float *v) { const float x = v[0], y = v[1], z = v[2], w = v[3]; sp_f4(h, a, x, y, z, w); sp_f4(h, b, x, y, z, w); }
SP_NI void sp_flare_frame(uint8_t *restrict h, const sp_cam *restrict m, const float *restrict view, const sp_last *restrict w, const sp_flare *restrict l)
{
    static const uint16_t at[4][12] = {          /* a corner: up * y, right * x, their sum, * size, * 1.5, + place; each stored twice */
        { 0x3CC, 0x368, 0x1C8, 0x1E8, 0x3DC, 0x208, 0x388, 0x228, 0x3FC, 0x248, 0x3A8, 0x4A0 }, { 0x268, 0x288, 0x0C8, 0x3BC, 0x2A8, 0x430, 0x2C8, 0x450, 0x2E8, 0x0D8, 0x0F8, 0x490 },
        { 0x118, 0x158, 0x138, 0x178, 0x198, 0x1B8, 0x1D8, 0x1F8, 0x218, 0x238, 0x258, 0x480 }, { 0x278, 0x2B8, 0x298, 0x2D8, 0x2F8, 0x318, 0x338, 0x358, 0x378, 0x398, 0x010, 0x470 } };
    static const uint16_t kc[4] = { 0x40C, 0x188, 0x348, 0x1A8 };
    for (int j = 0; j < 4; ++j) sp_f4(h, kc[j], sp_flare_k[j][0], sp_flare_k[j][1], 0.0f, 1.0f);
    sp_cp4((float *)(h - 0x38), m->right); sp_cp4((float *)(h - 0x4C), m->up); sp_cp4((float *)(h - 0x460), m->n); sp_cp4((float *)(h - 0xE8), view + 12);
    if (!l) {                                    /* (no flare drawn) */
        for (int j = 0; j < 4; ++j) sp_cp4((float *)(h - 0xA0 + 16 * j), view + 4 * j);
        sp_cp4((float *)(h - 0x4B0), m->at); *(float *)(h - 0x4D0) = m->right[1]; *(float *)(h - 0x4C0) = m->right[2]; return;
    }
    sp_f4(h, 0x440, 0.0f, 0.0f, 0.0f, 1.0f); sp_f42(h, 0x20, 0x128, w->pos); sp_f42(h, 0x3EC, 0xB0, w->d); sp_cp4((float *)(h - 0x530), w->u); sp_f42(h, 0x108, 0x308, w->uk);
    sp_f4(h, 0x420, 1.0f, 0.0f, 0.0f, 0.0f); sp_f4(h, 0x148, 0.0f, 1.0f, 0.0f, 0.0f); sp_f4(h, 0x328, 0.0f, 0.0f, 1.0f, 0.0f); sp_f4(h, 0x168, 0.0f, 0.0f, 0.0f, 1.0f);
    const float co = l->co, si = l->si; const double dc = co, ds = si, dm = -si;
    sp_f4(h, 0x4E0, co, si, 0.0f, 0.0f); sp_f4(h, 0x4D0, -si, co, 0.0f, 0.0f); sp_f4(h, 0x4C0, 0.0f, 0.0f, 1.0f, 0.0f); sp_f4(h, 0x4B0, 0.0f, 0.0f, 0.0f, 1.0f);
    for (int j = 0; j < 4; ++j) {
        const double kx = sp_flare_k[j][0], ky = sp_flare_k[j][1]; float a[4], b[4];
        const float x = (float)((kx * dc + ky * dm) + 0.0), y = (float)((kx * ds + ky * dc) + 0.0); const uint16_t *const o = at[j];
        sp_f4(h, 0x520 - 16 * j, x, y, 0.0f, 1.0f);
        for (int i = 0; i < 4; ++i) a[i] = m->up[i] * y;
        sp_f42(h, o[0], o[1], a);
        for (int i = 0; i < 4; ++i) b[i] = m->right[i] * x;
        sp_f42(h, o[2], o[3], b);
        for (int i = 0; i < 4; ++i) a[i] = a[i] + b[i];
        sp_f42(h, o[4], o[5], a);
        for (int i = 0; i < 4; ++i) a[i] = a[i] * w->size;
        sp_f42(h, o[6], o[7], a);
        for (int i = 0; i < 4; ++i) a[i] = a[i] * 1.5f;
        sp_f42(h, o[8], o[9], a);
        for (int i = 0; i < 4; ++i) a[i] = a[i] + w->pos[i];
        sp_f42(h, o[10], o[11], a);
    }
    *(float *)(h - 0x28) = w->rad; *(float *)(h - 0x410) = w->size; *(float *)(h - 0x3AC) = w->al; *(float *)(h - 0x58) = w->ang; *(sp_u *)(h - 0x24) = 3u;
}
SP_AI float sp_gf(xctx *restrict c, uint32_t a) { DPL_LOCAL_BASES(c); float f; const uint32_t u = X_M32(a); memcpy(&f, &u, 4); return f; }
int dpl_sprnat_12a000(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t o = c->r[1], cam = X_ARG(0);
    sp_fr fr; sp_enter(c, &fr, 0x548u);
    const uint32_t B = c->r[5], S = c->r[4];
    DPL_SW32(fr.esp - 4u) = fr.ebx; DPL_SW32(B + 4u) = DPL_SM32(fr.esp); DPL_SW32(B) = fr.ebp; DPL_SW32(B - 0x54Cu) = fr.esi; DPL_SW32(B - 0x550u) = fr.edi; DPL_SW32(B - 0x3Cu) = o;
    if (!X_M8(o + 0x11Cu)) { sp_leave(c, &fr, 1u); ++dpl_sprnat_n[2]; return 1; }
    uint32_t v = sp_vcall(c, X_M32(o), 8u, 0x12A036u);
    const uint32_t mp = sp_vcall(c, cam, 0xA4u, 0x12A047u);
    sp_cam m; float view[16]; const float *const eye = view + 12; x_guest_read(&m, mp, 64u); x_guest_read(view, X_M32(0x339804u) + 0x40u, 64u);
    sp_flare r[18]; sp_last w; uint32_t n = 0;
    c->r[7] = B - 0x60u;
    for (uint32_t i = 0, e = o + 0x28u; i < 6u; ++i, e += 0x2Cu) {
        const uint32_t ty = X_M32(e + 4u);
        float p[4] = { 0.0f, 0.0f, 0.0f, 1.0f }, rad = 1.0f;
        if (ty == 3u) continue;
        if (ty == 2u) { x_guest_read(p, e - 0x24u, 16u); rad = sp_gf(c, e - 0x14u); }
        else {
            const uint32_t g = X_M32(e);
            if (X_M32(g + 0x14u) != 0xFFFFFFFFu) {                  /* 0x181160 */
                c->r[6] = e; c->r[1] = g; X_PUSH32(B - 0x540u); X_PUSH32(0x12A2A4u); f_00181D60(c); x_guest_read(p, c->r[0], 16u);
                c->r[1] = X_M32(e); X_PUSH32(0x12A2C2u); f_00181C60(c); rad = (float)X_ST(0); x87_pop(c);
            }
        }
        const float size = sp_gf(c, e - 0x10u), al = sp_gf(c, e - 8u); float ang = sp_gf(c, e - 0xCu);
        const float d0 = eye[0] - p[0], d1 = eye[1] - p[1], d2 = eye[2] - p[2], d3 = eye[3] - p[3];
        const double x = d0, y = d1, z = d2, q = d3, l = sqrt(((q * q + z * z) + y * y) + x * x), iv = 1.0 / l;
        const float len = (float)l, k = (double)4.5f > (double)len - (double)rad ? len - 4.5f : rad;
        w.u[0] = (float)(iv * x); w.u[1] = (float)(iv * y); w.u[2] = (float)(iv * z); w.u[3] = (float)(iv * q);
        for (int j = 0; j < 4; ++j) { w.uk[j] = w.u[j] * k; w.pos[j] = p[j] = w.uk[j] + p[j]; }
        w.d[0] = d0; w.d[1] = d1; w.d[2] = d2; w.d[3] = d3; w.rad = rad; w.size = size; w.al = al;
        const float g = 1.0f - sp_gf(c, o + 0x114u), fa = sp_gf(c, o + 0x118u);
        const int hot = ty == 4u || ty == 5u;
        for (uint32_t t = 0; t < 3u; ++t, ++n) {
            sp_flare *const f = &r[n];
            f->p[0] = p[0]; f->p[1] = p[1]; f->p[2] = p[2]; f->size = size; sp_cossin(ang, &f->co, &f->si); ang = ang + 0x1.0c1e0ap+1f;
            if (hot && t) { f->col[0] = f->col[1] = f->col[2] = 0.5f; f->col[3] = al; }
            else { f->col[0] = 1.0f; f->col[1] = g; f->col[2] = 0.0f; f->col[3] = !hot && 1.0f > fa ? fa * al : al; }
        }
        w.ang = ang; c->r[7] = 0u;
    }
    float t[72];
    for (uint32_t i = 0; i < n; ++i, v += 288u) { float *const q = sp_out(c, v, 288u, t); sp_flare_vtx(q, &r[i], &m); sp_put(c, v, 288u, t, q); }
    uint8_t *const h = (uint8_t *)X_GWN(B - 0x548u, 0x548u) + 0x548;
    sp_flare_frame(h, &m, view, &w, n ? &r[n - 1u] : NULL);
    *(sp_u *)(h - 0x50) = n * 6u; *(sp_u *)(h - 0x54) = o + 0x28u + 6u * 0x2Cu; *(sp_u *)(h - 0xB4) = v; *(sp_u *)(h - 0xB8) = 0u;

    if (n) {
        c->r[6] = o; c->r[4] = S;
        X_PUSH32(n * 6u); X_PUSH32(0u);
        sp_vcall(c, X_M32(o), 0xCu, 0x12B658u);
        sp_ident(c, B - 0xA0u); DPL_SW32(B - 0x10u) = DPL_SW32(B - 0xCu) = DPL_SW32(B - 8u) = 0u; DPL_SW32(B - 4u) = 0x3F800000u;
        X_PUSH32(0u); X_PUSH32(cam); X_PUSH32(B - 0xA0u); X_PUSH32(0u);
        sp_vcall(c, X_M32(o), 0x10u, 0x12B741u);
    }
    sp_leave(c, &fr, 1u);
    ++dpl_sprnat_n[2]; dpl_sprnat_n[5] += n;
    return 1;
}
