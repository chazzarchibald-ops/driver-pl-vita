/* dpl_motion_hle.c - PH-33 piece 3: a moving body's step (Physics, 2026-12-22; ruling ADD96 BA349 / BA350).
 *
 * WHAT IT IS. For every body that is awake the world step does three things: 0x24170 moves it (place, speed, orientation, spin), 0x1E420 makes its world matrix
 * from the orientation, 0x1A590 makes its box in the world from its first shape. The motion state S is at body + 80h: +0 place, +10h speed, +20h orientation (a
 * quaternion), +30h angular momentum, +40h force, +50h torque, +60h acceleration, +70h the orientation as a 3x3, +A0h the inverse inertia in the world, +D0h
 * the spin, +E0h the quaternion's rate, +F0h the inertia, +140h the mass.
 *
 * EXACT: the same operations on the same operands with the same rounding steps; sums of three keep their grouping; scalar only, no fused multiply-add; what the
 * original does in x87 is done in double. NOT kept: the dead stack, the scratch registers, and the 4th words the original fills from unset stack words (MO_PAD
 * writes 0: BA324 4, BA312 c3).
 * GIVEN BACK (returns 0, nothing written): a body that turns so fast that the game takes its adaptive integrator (0x24970), memory not aligned or not in one run,
 * another kind of shape, a shape's matrix whose last column is not 0 0 0 1. The caller then runs the typed body. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_motion.h"

#if defined(XH_HARNESS)
int dpl_motion_native = 0;               /* 0 the typed bodies (default), 1 this file; menu "motnat" */
#else
int dpl_motion_native = 1;   /* R478: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_motion_n[MO_N_ROOTS];       /* calls run here */
uint32_t dpl_motion_back[MO_N_ROOTS];    /* calls given back to the typed body */
#if defined(XH_HARNESS)
int (*dpl_motion_check)(xctx *c, int k);
float dpl_motion_pad; int dpl_motion_mut;                    /* (tests: another value for the unset 4th words; planted faults) */
#define MO_PAD dpl_motion_pad
#define MO_MUT(k) (dpl_motion_mut == (k))
#else
#if !defined(MO_PAD)
#define MO_PAD 0.0f
#endif
#define MO_MUT(k) 0
#endif
typedef float __attribute__((may_alias)) mf;
typedef uint32_t __attribute__((may_alias)) mu;
#define INL static inline __attribute__((always_inline))
#define ROOT(k, ok) do { if (!(ok)) { ++dpl_motion_back[k]; return 0; } ++dpl_motion_n[k]; } while (0)

/* n bytes at a for writing: 4-aligned and in one mapped run; NULL if not */
static mf *run(xctx *c, uint32_t a, uint32_t n)
{
    DPL_LOCAL_BASES(c);
    if (a < 0x1000u || (a & 3u)) return NULL;
    for (uint32_t p = a & ~0xFFFu, q = (a + n - 1u) & ~0xFFFu; p != q; p += 0x1000u) if ((uint8_t *)X_G(p + 0x1000u) != (uint8_t *)X_G(p) + 0x1000) return NULL;
    return (mf *)X_GWN(a, n);
}
/* 0x232F0: a quaternion to length 1 */
INL void unit(float *o, const float x, const float y, const float z, const float w)
{
    const float n = ((x * x + y * y) + z * z) + w * w;
    if (1e-05f > n) { o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f; return; }
    const double k = 1.0 / sqrt((double)n);
    o[0] = (float)(k * x); o[1] = (float)(k * y); o[2] = (float)(k * z); o[3] = (float)(k * w);
}
/* 0x1E620, 0x1E420: the rotation of a quaternion, rows R[0..2], R[3..5], R[6..8] */
INL void turned(float *R, const float x, const float y, const float z, const float w)
{
    const float x2 = x * 2.0f, y2 = y * 2.0f, w2 = w * 2.0f, xx = x * x2, xy = x2 * y, xz = x2 * z, yy = y2 * y, yz = y2 * z, zz = (z * 2.0f) * z, wx = x * w2, wy = w2 * y, wz = w2 * z, a = 1.0f - xx;
    R[0] = (1.0f - yy) - zz; R[1] = wz + xy; R[2] = xz - wy; R[3] = xy - wz; R[4] = a - zz; R[5] = wx + yz; R[6] = wy + xz; R[7] = yz - wx; R[8] = a - yy;
}
/* 0x233C0 and 0x23620: from the orientation q and the angular momentum L: the 3x3, the inverse inertia in the world (6 of its values twice in the original: worked out one
 * by one here too, their sums are grouped differently), the spin and the quaternion's rate */
typedef struct { float R[9], J[9], o[3], d[4]; } state;
static void derive(state *restrict t, const float *restrict q, const float lx, const float ly, const float lz, const mf *restrict I)
{
    turned(t->R, q[0], q[1], q[2], q[3]);
    const float *const R = t->R; float *const J = t->J; const float i0 = 1.0f / I[0], i1 = 1.0f / I[1], i2 = 1.0f / I[2];
    #pragma GCC unroll 3
    for (int k = 0; k < 3; ++k) {
        const float a = R[k] * i0, b = R[3 + k] * i1, d = R[6 + k] * i2;                   /* column k of the 3x3, each row over its inertia */
        J[k] = d * R[6] + (b * R[3] + a * R[0]); J[3 + k] = d * R[7] + (b * R[4] + a * R[1]); J[6 + k] = d * R[8] + (b * R[5] + a * R[2]);
    }
    const float ax = J[6] * lz + (J[3] * ly + J[0] * lx), ay = J[7] * lz + (J[4] * ly + J[1] * lx), az = J[8] * lz + (J[5] * ly + J[2] * lx), x = q[0], y = q[1], z = q[2], w = q[3];
    t->o[0] = ax; t->o[1] = ay; t->o[2] = az;
    const float A = (z + w) * (0.0f - ay), B = (w - z) * ay, C = (y + x) * (az + ax), s = (A + B) + C, h = ((x - y) * (az - ax) + s) * 0.5f;
    t->d[0] = (((w + x) * ax + h) - s) * 0.5f; t->d[1] = (((y + z) * (0.0f - ax) + h) - A) * 0.5f; t->d[2] = (((w - x) * (az + ay) + h) - B) * 0.5f; t->d[3] = (((y - z) * (az - ay) + h) - C) * 0.5f;
}
/* 0x24170(S in eax, dt) with 0x244A0 (one step) and 0x24630 (a step from the middle) */
int mo_24170(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4]; mf *const S = run(c, c->r[0], 0x144u); int one = 0, ok = S != NULL && !(e & 3u); const float dt = DPL_SMF32(e + 4u), dt2 = dt * dt;
#define F(o) S[(o) / 4]
    if (ok) {                                                /* how far does it turn in one step? */
        const float w = ((F(0xD8) * F(0xD8) + F(0xD4) * F(0xD4)) + F(0xD0) * F(0xD0)) * 0.00039999998989515007f, r = 1.6666666851961054e-05f / w;
        one = r > dt2; if (!one) ok = (double)r / sqrt((double)w) > (double)dt2 * dt;
    }
    ROOT(MO_24170, ok);
    {
        const float im = 1.0f / F(0x140), h = dt * 0.5f;
        #pragma GCC unroll 3
        for (int k = 0; k < 3; ++k) {
            const float a = S[24 + k] + S[16 + k] * im, v = S[4 + k];
            S[k] = S[k] + (v + a * h) * dt; S[4 + k] = v + a * (MO_MUT(1) ? h : dt);
        }
        S[3] = S[7] = MO_PAD;
    }
    state t; float q[4]; const float qx = F(0x20), qy = F(0x24), qz = F(0x28), qw = F(0x2C), lx = F(0x30), ly = F(0x34), lz = F(0x38), tx = F(0x50), ty = F(0x54), tz = F(0x58); float d[4] = { F(0xE0), F(0xE4), F(0xE8), F(0xEC) }, lw;
    if (!one) {
        const float h = dt * 0.5f;
        unit(q, qx + d[0] * h, qy + d[1] * h, qz + d[2] * h, qw + d[3] * h);
        derive(&t, q, lx + tx * h, ly + ty * h, lz + tz * h, &F(0xF0)); memcpy(d, t.d, 16);
    }
    { const float w = qw + d[3] * dt; unit(q, qx + d[0] * dt, qy + d[1] * dt, qz + d[2] * dt, w); lw = one ? d[3] * dt : w; }   /* (lw: what the original has in the stack word it stores there) */
    { const float x = lx + tx * dt, y = ly + ty * dt, z = lz + tz * dt; derive(&t, q, x, y, z, &F(0xF0)); F(0x30) = x; F(0x34) = y; F(0x38) = z; F(0x3C) = lw; }
    memcpy(&F(0x20), q, 16);
    #pragma GCC unroll 3
    for (int r = 0; r < 3; ++r) {
        S[28 + 4 * r] = t.R[3 * r]; S[29 + 4 * r] = t.R[3 * r + 1]; S[30 + 4 * r] = t.R[3 * r + 2]; S[31 + 4 * r] = 0.0f;
        S[40 + 4 * r] = t.J[3 * r]; S[41 + 4 * r] = t.J[3 * r + 1]; S[42 + 4 * r] = t.J[3 * r + 2]; S[43 + 4 * r] = MO_PAD;
        S[52 + r] = MO_MUT(2) && r == 1 ? 0.0f - t.o[1] : t.o[r];
    }
    F(0xDC) = MO_PAD; memcpy(&F(0xE0), t.d, 16);
#undef F
    c->r[4] = e + 8u;
    return 1;
}
/* 0x1E420(the body in eax): its world matrix */
int mo_1E420(xctx *restrict c)
{
    const uint32_t e = c->r[4]; mf *const b = run(c, c->r[0], 0xB0u); float R[9];
    ROOT(MO_1E420, b != NULL);
    turned(R, b[40], b[41], b[42], b[43]);
    #pragma GCC unroll 3
    for (int r = 0; r < 3; ++r) { b[4 + 4 * r] = R[3 * r]; b[5 + 4 * r] = R[3 * r + 1]; b[6 + 4 * r] = R[3 * r + 2]; b[7 + 4 * r] = 0.0f; ((mu *)b)[16 + r] = ((const mu *)b)[32 + r]; }
    b[19] = 1.0f;
    c->r[4] = e + 4u;
    return 1;
}
/* 0x1A590(shape, low corner, high corner, matrix) with 0x19FF0: the shape's box in the world. The matrix product is D3DXMatrixMultiply's: element = (a2 b2 + a0 b0) +
 * (a1 b1 + a3 b3) in double, rounded once; only the absolute values of the first three rows are needed */
int mo_1A590(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4]; const mf *const s = run(c, DPL_SM32(e + 4u), 0x60u), *const B = run(c, DPL_SM32(e + 16u), 0x40u); mf *const lo = run(c, DPL_SM32(e + 8u), 16u), *const hi = run(c, DPL_SM32(e + 12u), 16u); uint32_t kind = 0;
    int ok = s && B && lo && hi && !(e & 3u);
    if (ok) { const mu *const u = (const mu *)s; kind = u[20] & 255u; ok = kind <= 2u && !(u[7] | u[11] | u[15]) && u[19] == 0x3F800000u; }
    ROOT(MO_1A590, ok);
    const mf *const A = s + 4, *const far = (const mf *)X_G(0x3F13E0u); const float e0 = s[0], e1 = s[1], e2 = kind ? s[0] : s[2];
    const double a0 = A[12], a1 = A[13], a2 = A[14];
    #pragma GCC unroll 3
    for (int j = 0; j < 3; ++j) {
        const double b0 = B[j], b1 = B[4 + j], b2 = B[8 + j], b3 = B[12 + j]; const float p = (float)((a2 * b2 + a0 * b0) + (a1 * b1 + b3)); float g = e0;
        if (kind != 2u) {
            const float r0 = (float)(((double)A[2] * b2 + (double)A[0] * b0) + ((double)A[1] * b1 + (double)A[3] * b3)), r1 = (float)(((double)A[6] * b2 + (double)A[4] * b0) + ((double)A[5] * b1 + (double)A[7] * b3)), r2 = (float)(((double)A[10] * b2 + (double)A[8] * b0) + ((double)A[9] * b1 + (double)A[11] * b3));
            g = (MO_MUT(3) ? r2 : fabsf(r2)) * e2 + (fabsf(r0) * e0 + fabsf(r1) * e1);
        }
        const float l = far[j], t = l * -1.0f, u = p + g, v = p - g;
        hi[j] = u > t ? u : t; lo[j] = l > v ? v : l;
    }
    ((mu *)lo)[3] = ((const mu *)far)[3]; hi[3] = MO_PAD;
    c->r[4] = e + 0x14u;
    return 1;
}
