/* POSE MATHS NATIVE (recchain RC-22, 2026-12-20, ADD96 BA324). The pose maths of the bone passes 0x154D80 / 0x154060 by hand, on the calling
 * thread. `int dpl_pose_native` (1 on the Vita, 0 in the PC tests) (menu POSE MATHS NATIVE): 1 = the first lines of the four typed bodies below hand the call here:
 *   0x1DC640  an animation controller's update: every slot's playing clips sampled, blended, layered, into the pose scratch [0x33D254]
 *   0x153640  a shared clip's bone matrices at a time, kept in 0x332670 + idx * 580h
 *   0x1CCA50  the bone matrices times their parents'
 *   0x1DC650  one scratch entry (quaternion, place) as a matrix
 * and their leaves 0x2475C0 (one bone's keys at a time: 2474F0 247380 2471C0 247210 2481B0 248140 247280 248120 11050), 0x1CB810 (the quaternion
 * blend), 0x247020, 0x43E10 (matrix to quaternion), 0x44580, 0x1CC120, 0x1CBEC0, 0x1CC2D0, 0x1CE140, 0x1CDF90, 0x1CB320, 0x247DF0, 0x247EE0.
 * The pz_* functions take plain pointers and touch no machine state, so that a job can run them later.
 * Exact: the same values in the same guest words outside the dead stack (SSE steps in float, x87 steps in double, rounded where the original
 * (the game's instructions are left out here)
 * x87 slots (dead by the calling convention; overwritten with three patterns in the tests).
 * A case the native does not take (returns 0: a clip with no tracks, a blend over an entry no clip has set, more than 22 bones, a block over a
 * page the host memory does not continue on) goes to the typed body from its start: every word written before that is written again by it.
 * The constants are the image's .rdata words (tools/constchk.py). */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(XH_HARNESS)
int dpl_pose_native = 0;
#else
int dpl_pose_native = 1;   /* R473, BA325: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_pose_n[6];            /* with the switch on: 1DC640, 153640 (time changed), 1CCA50, 1DC650, bones sampled, calls left to the typed body */
#if defined(XH_HARNESS)
int xh_pose_mut;                   /* (the tests' planted faults) */
#define PZ_MUT(n) (xh_pose_mut == (n))
#else
#define PZ_MUT(n) 0
#endif
#define PZ_AI static inline __attribute__((always_inline))
#define PZ_NI static __attribute__((noinline))
#define PZ_UNLIKELY(x) __builtin_expect(!!(x), 0)
typedef uint32_t pz_u __attribute__((may_alias));
typedef struct { float q[4], p[4]; } pz_bone;
#define PZ_MARK  0x43451E0Du       /* 197.117...: an entry no clip has set (0x310CA0) */
#define PZ_LO    0x1.47ae14p-6f
#define PZ_HI    0x1.f5c29p-1f
#define PZ_HPI   0x1.921fb6p+0f
#define PZ_PI    0x1.921fb6p+1f

PZ_AI uint32_t pz_bits(const float *f) { return *(const pz_u *)f; }
PZ_AI float pz_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
PZ_AI void pz_cp4(float *d, const float *s)
{
    const pz_u *a = (const pz_u *)s; pz_u *b = (pz_u *)d;
    const uint32_t w0 = a[0], w1 = a[1], w2 = a[2], w3 = a[3];
    b[0] = w0; b[1] = w1; b[2] = w2; b[3] = w3;
}

/* ---- plain maths --------------------------------------------------------------------------------------------------------------------- */
/* 0x11050 for 0 <= x < 3.14 (its range reduction is out of reach here) */
PZ_AI float pz_sin(float x)
{
    if (PZ_UNLIKELY(x > PZ_HPI)) x = PZ_PI - x;
    const double s = (double)(x * x);
    double p = s * (double)0x1.a41a42p-8f - 1.0;
    p = p * s * (double)0x1.29e412p-7f + 1.0;
    p = p * s * (double)0x1.c71c72p-7f - 1.0;
    p = p * s * (double)0x1.861862p-6f + 1.0;
    p = p * s * (double)0x1.99999ap-5f - 1.0;
    p = p * s * (double)0x1.555556p-3f + 1.0;
    return (float)(p * (double)x);
}
/* 0x2481B0: a packed rotation key as a quaternion */
PZ_NI void pz_key(uint32_t w, float *o)
{
    const float a = (float)(int32_t)((w >> 3) & 0x7FFu) * 0x1.002004p-11f;
    const float c = 1.0f - a * a;
    const double cd = (double)c;
    const float s = (float)sqrt(1.0 - cd * cd);
    const int32_t n = (int32_t)(w >> 14), r = (int32_t)sqrt((double)n);
    const float t1 = (float)r * 0x1.92e92ap-9f;
    const float t2 = r ? ((float)(n - r * r) * PZ_HPI) / (float)(r + r) : 0.0f;
    const float s1 = pz_sin(t1), s2 = pz_sin(t2);
    const double s2d = (double)s2;
    const float x = s2 * s1, y = (float)(sqrt(1.0 - s2d * s2d) * (double)s1);
    float z = (1.0f - y * y) - x * x;
    if (0.0f > z) z = 0.0f; else if (z != 0.0f) z = (float)sqrt((double)z);
    o[0] = ((w & 1u) ? x : -x) * s;
    o[1] = ((w & 2u) ? z : -z) * s;
    o[2] = ((w & 4u) ? y : -y) * s;
    o[3] = PZ_MUT(1) ? -c : c;
}
/* 0x1CB810: a towards b by t, the short way round, unit length */
PZ_NI void pz_lerp(float *o, const float *a, const float *b, float t)
{
    const float a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
    float b0 = b[0], b1 = b[1], b2 = b[2], b3 = b[3];
    const float d = ((a0 * b0 + a2 * b2) + a1 * b1) + b3 * a3;
    if (0.0f > d && !PZ_MUT(2)) { b0 = -b0; b1 = -b1; b2 = -b2; b3 = -b3; }
    const float s = 1.0f - t;
    const double r0 = (double)(a0 * s + b0 * t), r1 = (double)(a1 * s + b1 * t), r2 = (double)(a2 * s + b2 * t), r3 = (double)(a3 * s + b3 * t);
    const double k = 1.0 / sqrt(((r3 * r3 + r2 * r2) + r1 * r1) + r0 * r0);
    o[0] = (float)(r0 * k); o[1] = (float)(r1 * k); o[2] = (float)(r2 * k); o[3] = (float)(r3 * k);
}
/* 0x247020: an entry towards another by t */
PZ_AI void pz_blend(pz_bone *d, const pz_bone *s, float t)
{
    pz_lerp(d->q, d->q, s->q, t);
    const float u = 1.0f - t;
    for (int i = 0; i < 4; ++i) d->p[i] = d->p[i] * u + s->p[i] * t;
}
/* mode 3 of 0x1CC2D0 / 0x1CBEC0: d = the product */
PZ_NI void pz_mul(float *d, const float *s)
{
    const float d0 = d[0], d1 = d[1], d2 = d[2], d3 = d[3], s0 = s[0], s1 = s[1], s2 = s[2], s3 = s[3];
    const float A = (d2 + d0) * (s0 + s1), B = (s3 - s2) * (d3 + d1), C = (s3 + s2) * (d3 - d1), D = (d2 - d0) * (s0 - s1);
    const float S = (C + B) + A, h = (D + S) * 0.5f;
    d[0] = ((s3 + s0) * (d3 + d0) + h) - S;
    d[1] = ((s1 + s2) * (d3 - d0) + h) - C;
    d[2] = ((s3 - s0) * (d2 + d1) + h) - B;
    d[3] = ((d2 - d1) * (s1 - s2) + h) - A;
}
/* 0x43E10: a matrix's rotation (rows of 4) as a quaternion */
PZ_NI void pz_m2q(float *q, const float *m)
{
    const float tr = (m[10] + m[5]) + m[0];
    if (tr >= 0.0f) {
        const double s = sqrt((double)tr + 1.0);
        const float h = 0.5f / (float)s;
        q[0] = (m[6] - m[9]) * h; q[1] = (m[8] - m[2]) * h; q[2] = (m[1] - m[4]) * h; q[3] = (float)(s * 0.5);
        return;
    }
    static const uint8_t nx[3] = { 1, 2, 0 };
    unsigned i = m[5] > m[0];
    if (m[10] > m[i * 5u]) i = 2;
    const unsigned j = nx[i], k = nx[j];
    const double s = sqrt(((double)m[i * 5u] - ((double)m[k * 5u] + (double)m[j * 5u])) + 1.0);
    const float h = 0.5f / (float)s;
    const float w = (m[j * 4u + k] - m[k * 4u + j]) * h;
    q[j] = (m[i * 4u + j] + m[j * 4u + i]) * h; q[k] = (m[i * 4u + k] + m[k * 4u + i]) * h; q[i] = (float)(s * 0.5); q[3] = w;
}
/* 0x44580 as 0x247600 calls it: an entry as a matrix */
PZ_NI void pz_q2m(float *m, const pz_bone *b)
{
    const float q0 = b->q[0], q1 = b->q[1], q2 = b->q[2], q3 = b->q[3];
    const uint32_t p0 = pz_bits(b->p), p1 = pz_bits(b->p + 1), p2 = pz_bits(b->p + 2);
    const float x2 = q0 * 2.0f, y2 = q1 * 2.0f, w2 = q3 * 2.0f;
    const float xx = q0 * x2, xz = x2 * q2, xy = x2 * q1, yz = y2 * q2, yy = y2 * q1, wy = w2 * q1, zz = (q2 * 2.0f) * q2, wx = q0 * w2, wz = w2 * q2;
    const float e = 1.0f - xx;
    pz_u *const u = (pz_u *)m;
    m[0] = (1.0f - yy) - zz; m[1] = wz + xy;  m[2] = xz - wy;  u[3] = 0u;
    m[4] = xy - wz;          m[5] = e - zz;   m[6] = wx + yz;  u[7] = 0u;
    m[8] = wy + xz;          m[9] = yz - wx;  m[10] = e - yy;  u[11] = 0u;
    u[12] = p0; u[13] = p1; u[14] = p2; u[15] = 0x3F800000u;
    if (PZ_MUT(3)) m[6] = wx - yz;
}

/* ---- the keys ------------------------------------------------------------------------------------------------------------------------- */
PZ_AI uint32_t pz_al4(uint32_t n) { return (n + 3u) & ~3u; }
/* 0x247150: a track's bytes. Head: the rotation and the place keys' counts; the rotations' times (a byte each), their keys (4 bytes), the
 * places' times, their keys (3 shorts) */
PZ_AI uint32_t pz_tsize(uint32_t h) { const uint32_t a = h & 0xFFFFu, b = pz_al4(h >> 16); return 4u + pz_al4(a) + a * 4u + b * 7u; }
typedef struct { uint32_t last, q; float T; } pz_time;       /* a last key's byte (256: none yet), the time t stands for in its clip, the last byte not after it */
/* 0x247280: the pair of keys around t, and t's place between them. x is compared with a key's time only through q: byte * K <= T is byte <= q */
PZ_AI float pz_find(const uint8_t *tm, uint32_t n, float t, pz_time *z, int32_t *hi)
{
    const double K = (double)0x1.111112p-5f;
    const uint32_t last = tm[(int32_t)n - 1];
    if (last != z->last) {
        z->last = last;
        const float T = (float)(((double)(int32_t)last * K) * (double)t);
        const double Td = (double)T;
        int32_t q = 255;
        if (Td < 0.0) q = -1;
        else if (Td < 8.6) { q = (int32_t)(Td * 30.0) + 1; while ((double)q * K > Td) --q; if (q > 255) q = 255; }
        z->T = T; z->q = (uint32_t)q;
    }
    const int32_t q = (int32_t)z->q;
    int32_t m = 1;
    if (n != 2u) {
        int32_t lo = 0, h = (int32_t)n; m = h >> 1;
        while (m != lo) {
            if ((int32_t)tm[m] <= q) lo = m;
            else if ((int32_t)tm[m - 1] <= q) break;
            else h = m;
            m = (lo + h) >> 1;
        }
    }
    *hi = m;
    const double l = (double)(int32_t)tm[m - 1] * K;
    const float num = (float)((double)z->T - l), top = (float)((double)(int32_t)tm[m] * K);
    return (float)((double)num / ((double)top - l));
}
/* 0x2475C0: one bone's rotation (bit 0) and place (bit 1) at t; what has no keys is left as it is */
PZ_NI uint32_t pz_sample(const uint8_t *tr, pz_bone *o, float t, pz_time *z)
{
    const uint32_t h = *(const pz_u *)tr, nr = h & 0xFFFFu, np = h >> 16;
    const uint8_t *at = tr + 4;
    uint32_t f = 0;
    if (nr) {
        const pz_u *k = (const pz_u *)(at + pz_al4(nr));
        if (nr == 1u) pz_key(k[0], o->q);
        else {
            int32_t i; float a[4], b[4];
            const float w = pz_find(at, nr, t, z, &i);
            pz_key(k[i - 1], a); pz_key(k[i], b);
            pz_lerp(o->q, a, b, w);
        }
        at = (const uint8_t *)(k + nr);
        f = 1;
    }
    if (np) {
        const int16_t *k = (const int16_t *)(at + pz_al4(np));
        const float S = 0x1p-10f;
        if (np == 1u) { o->p[0] = (float)k[0] * S; o->p[1] = (float)k[1] * S; o->p[2] = (float)k[2] * S; o->p[3] = 0.0f; }
        else {
            int32_t i;
            const float w = pz_find(at, np, t, z, &i), u = 1.0f - w;
            k += 3 * i;
            o->p[0] = ((float)k[-3] * S) * u + ((float)k[0] * S) * w;
            o->p[1] = ((float)k[-2] * S) * u + ((float)k[1] * S) * w;
            o->p[2] = ((float)k[-1] * S) * u + ((float)k[2] * S) * w;
            o->p[3] = 0.0f * u + 0.0f * w;
        }
        f |= 2u;
    }
    return f;
}
/* 0x2A60B9 (D3DXMatrixMultiply) with r = a: dpl_matprod_hle.c's product (Material), the same sums in the same order */
PZ_AI void pz_matprod(float *r, const float *a, const float *b)
{
#if defined(__arm__) && defined(__ARM_NEON)
    uint32_t n = 4;
    __asm__ volatile(
        "vldmia %[b], {s0-s15}\n\t"
        "vcvt.f64.f32 d16, s0\n\t"  "vcvt.f64.f32 d17, s1\n\t"  "vcvt.f64.f32 d18, s2\n\t"  "vcvt.f64.f32 d19, s3\n\t"
        "vcvt.f64.f32 d20, s4\n\t"  "vcvt.f64.f32 d21, s5\n\t"  "vcvt.f64.f32 d22, s6\n\t"  "vcvt.f64.f32 d23, s7\n\t"
        "vcvt.f64.f32 d24, s8\n\t"  "vcvt.f64.f32 d25, s9\n\t"  "vcvt.f64.f32 d26, s10\n\t" "vcvt.f64.f32 d27, s11\n\t"
        "vcvt.f64.f32 d28, s12\n\t" "vcvt.f64.f32 d29, s13\n\t" "vcvt.f64.f32 d30, s14\n\t" "vcvt.f64.f32 d31, s15\n"
        "1:\n\t"
        "vldmia %[a]!, {s0-s3}\n\t"
        "vcvt.f64.f32 d4, s0\n\t"   "vcvt.f64.f32 d5, s1\n\t"   "vcvt.f64.f32 d6, s2\n\t"   "vcvt.f64.f32 d7, s3\n\t"
        "vmul.f64 d0, d6, d24\n\t"  "vmul.f64 d1, d6, d25\n\t"  "vmul.f64 d2, d6, d26\n\t"  "vmul.f64 d3, d6, d27\n\t"
        "vmul.f64 d8, d5, d20\n\t"  "vmul.f64 d9, d5, d21\n\t"  "vmul.f64 d10, d5, d22\n\t" "vmul.f64 d11, d5, d23\n\t"
        "vmla.f64 d0, d4, d16\n\t"  "vmla.f64 d1, d4, d17\n\t"  "vmla.f64 d2, d4, d18\n\t"  "vmla.f64 d3, d4, d19\n\t"
        "vmla.f64 d8, d7, d28\n\t"  "vmla.f64 d9, d7, d29\n\t"  "vmla.f64 d10, d7, d30\n\t" "vmla.f64 d11, d7, d31\n\t"
        "vadd.f64 d0, d0, d8\n\t"   "vadd.f64 d1, d1, d9\n\t"   "vadd.f64 d2, d2, d10\n\t"  "vadd.f64 d3, d3, d11\n\t"
        "subs %[n], %[n], #1\n\t"
        "vcvt.f32.f64 s0, d0\n\t"   "vcvt.f32.f64 s1, d1\n\t"   "vcvt.f32.f64 s2, d2\n\t"   "vcvt.f32.f64 s3, d3\n\t"
        "vstmia %[r]!, {s0-s3}\n\t"
        "bne 1b\n"
        : [r] "+r"(r), [a] "+r"(a), [n] "+r"(n) : [b] "r"(b)
        : "cc", "memory", "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "d8", "d9", "d10", "d11",
          "d16", "d17", "d18", "d19", "d20", "d21", "d22", "d23", "d24", "d25", "d26", "d27", "d28", "d29", "d30", "d31");
#else
    double B[16]; for (int k = 0; k < 16; ++k) B[k] = (double)b[k];
    for (int i = 0; i < 4; ++i, a += 4, r += 4) {
        const double a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3]; float o[4];
        for (int j = 0; j < 4; ++j) o[j] = (float)((a2 * B[8 + j] + a0 * B[j]) + (a1 * B[4 + j] + a3 * B[12 + j]));
        for (int j = 0; j < 4; ++j) r[j] = o[j];
    }
#endif
}

/* ---- guest memory -------------------------------------------------------------------------------------------------------------------- */
PZ_AI int pz_page(uint32_t a, uint32_t n) { return !(a & 3u) && (a & 0xFFFu) + n <= 0x1000u; }
/* n bytes to read at a: their host address, or NULL */
PZ_NI const uint8_t *pz_map(xctx *restrict c, uint32_t a, uint32_t n)
{
    DPL_LOCAL_BASES(c);
    const uint8_t *const h = (const uint8_t *)X_G(a);
    if (a & 3u) return NULL;
    for (uint32_t k = 0x1000u - (a & 0xFFFu); k < n; k += 0x1000u) if ((const uint8_t *)X_G(a + k) != h + k) return NULL;
    return h;
}
PZ_AI const uint8_t *pz_in(xctx *restrict c, uint32_t a, uint32_t n)
{
    if (__builtin_expect(pz_page(a, n), 1)) { DPL_LOCAL_BASES(c); return (const uint8_t *)X_G(a); }
    return pz_map(c, a, n);
}
typedef struct { uint32_t tr, nx, left; const uint8_t *h; } pz_walk;   /* a clip's tracks: this one, the next, this one's host address */
/* this track's host address (NULL: left to the typed body) */
PZ_AI const uint8_t *pz_track(xctx *restrict c, pz_walk *w)
{
    DPL_LOCAL_BASES(c);
    if (PZ_UNLIKELY(!w->tr || (w->tr & 3u))) return NULL;
    const uint32_t s = pz_tsize(*(const pz_u *)X_G(w->tr));
    w->nx = w->tr + s;
    return pz_in(c, w->tr, s);
}
typedef struct { uint32_t n, p; } pz_pool;                   /* 0x39FC1C / 0x39FC18 as the last 0x247B50 left them (n = 0: not written) */
/* 0x247B50: a clip's first track */
PZ_AI uint32_t pz_first(xctx *restrict c, uint32_t an, pz_pool *pl)
{
    DPL_LOCAL_BASES(c);
    if (!(uint16_t)X_M16(an + 6u)) return 0u;
    pl->n = 1u; pl->p = an + (uint32_t)(uint16_t)X_M16(an + 0x12u) * 8u + 0x1Cu;
    return pl->p;
}
PZ_AI void pz_pool_out(xctx *restrict c, const pz_pool *pl)
{
    DPL_LOCAL_BASES(c);
    if (pl->n) { X_W32(0x39FC1Cu) = pl->n; X_W32(0x39FC18u) = pl->p; }
}
#define PZ_F32(a) pz_f(X_M32(a))

/* 0x1CC120's first loop / 0x1CBEC0's sampling: the bone i of a clip, with the skeleton's own rotation / place where it has no keys */
PZ_AI int pz_bone_at(xctx *restrict c, pz_walk *w, uint32_t rest, uint32_t i, pz_bone *o, float t, pz_time *z)
{
    const uint8_t *tr = pz_track(c, w);
    if (PZ_UNLIKELY(!tr)) return 0;
    const uint32_t f = pz_sample(tr, o, t, z);
    if (f != 3u) {
        const uint8_t *r = pz_in(c, rest + i * 0xB0u + 0x30u, 0x40u);
        if (PZ_UNLIKELY(!r)) return 0;
        if (!(f & 2u)) pz_cp4(o->p, (const float *)(r + 0x30));
        if (!(f & 1u)) pz_m2q(o->q, (const float *)r);
    }
    w->tr = w->nx;
    return 1;
}
PZ_AI void pz_ident(pz_bone *b) { pz_u *const u = (pz_u *)b; u[0] = u[1] = u[2] = 0u; u[3] = 0x3F800000u; u[4] = u[5] = u[6] = u[7] = 0u; }

/* 0x247DF0: a playing clip's weight now */
PZ_NI float pz_weight(xctx *restrict c, uint32_t o)
{
    DPL_LOCAL_BASES(c);
    if (X_M8(o + 8u) & 1u) return PZ_F32(o + 0x20u);
    const float a = PZ_F32(o + 0xCu), v = a + 0x1.4f8b58p-17f, b = PZ_F32(o + 0x10u);
    float r;
    if (v >= b) { if (a == 0.0f) return 1.0f; r = b / v; }
    else { const float x = PZ_F32(o + 0x14u); r = 1.0f - (x > 0.0f ? PZ_F32(o + 0x18u) / x : 0.0f); }
    return 0.0f > r ? 0.0f : r;
}
/* a weight between the last tick's (+28h) and now's */
PZ_AI double pz_weight_at(xctx *restrict c, uint32_t o, float f)
{
    DPL_LOCAL_BASES(c);
    const double p = (double)PZ_F32(o + 0x28u);
    return ((double)pz_weight(c, o) - p) * (double)f + p;
}
/* 0x1CB320: a playing clip's time (0..1), between the last tick's (+24h) and now's; a looped one may have gone past its end */
PZ_NI float pz_phase(xctx *restrict c, uint32_t o, float f)
{
    DPL_LOCAL_BASES(c);
    const uint32_t b = X_M8(o + 8u);
    const float pf = PZ_F32(o + 0x24u);
    const double p = (double)pf;
    double v;                                                /* 0x247EE0 / 0x248090 */
    if (b & 2u) v = (double)PZ_F32(o + 0x1Cu);
    else {
        const float a = PZ_F32(o), l = PZ_F32(o + 4u);
        v = 0.0f > a ? 0.0 : a >= l ? 1.0 : (double)a / (double)l;
    }
    if ((b & 2u) || !(b & 8u) || ((b & 0x10u) ? v >= p : p >= v)) return (float)((v - p) * (double)f + p);
    if (b & 0x10u) {
        float r = ((float)(v + 1.0) - pf) * f + pf;
        if (r >= 1.0f) r = r - 1.0f;
        return r;
    }
    const double w = (double)(float)(p + 1.0);
    float r = (float)((v - w) * (double)f + w);
    if (r >= 1.0f) r = r - 1.0f;
    return r;
}
/* 0x1CBEC0: a layer's clip over the sampled pose */
PZ_NI int pz_layer(xctx *restrict c, uint32_t an, uint32_t mode, uint32_t nb, uint32_t rest, pz_bone *out, float t, float wt, const pz_u *mask, pz_pool *pl)
{
    pz_walk w; pz_time z = { 256u, 0u, 0.0f };
    w.tr = pz_first(c, an, pl);
    for (uint32_t i = 0; i < nb; ++i) {
        if (mask && !(*mask & (1u << i))) continue;
        pz_bone s;
        if (PZ_UNLIKELY(!pz_bone_at(c, &w, rest, i, &s, t, &z))) return 0;
        if (mode == 1u || mode == 2u) pz_blend(&out[i], &s, wt);
        else if (mode == 3u) pz_mul(out[i].q, s.q);
        else if (mode == 0u) pz_ident(&out[i]);
    }
    return 1;
}
/* 0x1CE140 (with 0x1CDF90, 0x1CC120, 0x1CC2D0): a playing clip into the slot's pose d; wts: what is left for the slots' blend per bone */
PZ_NI int pz_clip(xctx *restrict c, uint32_t o, pz_bone *d, float f, float *wts, pz_pool *pl)
{
    DPL_LOCAL_BASES(c);
    const float W = (float)pz_weight_at(c, o, f);
    const uint32_t an = X_M32(o + 0x98u), ctrl = X_M32(o + 0x94u), mode = X_M32(o + 0xA4u), nl = X_M8(o + 0xA8u);
    const uint32_t masked = X_M8(an + 4u) & 9u, mw = masked ? X_M32(o + 0x9Cu) : 0xFFFFFFFFu;
    const pz_u *const mask = masked ? (const pz_u *)&mw : NULL;
    const uint32_t nb = X_M32(X_M32(ctrl + 4u) + 0x2Cu), rest = X_M32(ctrl + 8u);
    if (PZ_UNLIKELY(nb > 22u)) return 0;
    const float t = pz_phase(c, o, f);
    const int blend = mode == 1u || mode == 2u, straight = blend && W > PZ_HI && !nl;
    pz_bone arr[22], *const s = straight ? d : arr;          /* (a clip at full weight: sampled where it is wanted) */
    pz_walk w; pz_time z = { 256u, 0u, 0.0f };
    w.tr = pz_first(c, an, pl);
    for (uint32_t i = 0; i < nb; ++i) {
        if (!(mw & (1u << i))) continue;
        if (PZ_UNLIKELY(!pz_bone_at(c, &w, rest, i, &s[i], t, &z))) return 0;
        ++dpl_pose_n[4];
    }
    for (uint32_t k = 0, l = o + 0x34u; k < nl; ++k, l += 0x18u) {
        float p = PZ_F32(l + 0x10u);
        const float lw = (PZ_F32(l + 0xCu) - p) * f + p;
        if (PZ_LO > lw) continue;
        if (k != nl - 1u) { p = PZ_F32(l + 0x28u); if ((PZ_F32(l + 0x24u) - p) * f + p > PZ_HI) continue; }
        p = PZ_F32(l + 8u);
        const float pt = (PZ_F32(l + 4u) - p) * f + p;
        if (PZ_UNLIKELY(!pz_layer(c, X_M32(l), (uint32_t)(uint16_t)X_M16(l + 0x14u), nb, rest, s, 0.0f > pt ? t : pt, lw, mask, pl))) return 0;
    }
    if (!straight && mode <= 3u && !(blend && !(W > PZ_LO)))
        for (uint32_t i = 0; i < nb; ++i) {
            if (!(mw & (1u << i))) continue;
            if (mode == 0u) { pz_ident(&d[i]); continue; }
            if (blend && W > PZ_HI) { pz_cp4(d[i].q, s[i].q); pz_cp4(d[i].p, s[i].p); continue; }
            if (PZ_UNLIKELY(pz_bits(d[i].q) == PZ_MARK || pz_bits(d[i].p) == PZ_MARK)) return 0;      /* (over an entry nobody set: stale words) */
            if (blend) pz_blend(&d[i], &s[i], W); else pz_mul(d[i].q, s[i].q);
        }
    if (masked) for (uint32_t i = 0; i < 22u; ++i) wts[i] = (mw & (1u << i)) ? 1.0f : (1.0f - W) * wts[i];     /* (a bone the clip has: back to 1) */
    return 1;
}
/* 0x1CBC90: what s has set, into d */
PZ_AI void pz_take(pz_bone *d, const pz_bone *s)
{
    for (int i = 0; i < 22; ++i) {
        if (pz_bits(s[i].p) != PZ_MARK) pz_cp4(d[i].p, s[i].p);
        if (pz_bits(s[i].q) != PZ_MARK) pz_cp4(d[i].q, s[i].q);
    }
}

/* ---- the four calls ------------------------------------------------------------------------------------------------------------------ */
/* 0x1DC640 = 0x1CE6D0 (ecx = the controller, f) ret 4 */
int dpl_pose_1dc640(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t ctl = c->r[1], sc = X_M32(0x33D254u);
    const float f = pz_f(DPL_SM32(c->r[4] + 4u));
    if (PZ_UNLIKELY(!pz_page(sc, 0x2C0u))) goto typed;
    {
        pz_bone *const P = (pz_bone *)X_GWN(sc, 0x2C0u);
        pz_pool pl = { 0u, 0u };
        for (int i = 0; i < 22; ++i) { *(pz_u *)P[i].q = PZ_MARK; *(pz_u *)P[i].p = PZ_MARK; }
        for (uint32_t k = 0; k < 4u; ++k) {
            const uint32_t head = X_M32(ctl + 4u + 4u * k);
            if (!head) continue;                             /* (0x1CBC90 there and back changes nothing) */
            pz_bone L[22]; float wts[22];
            for (int i = 0; i < 22; ++i) { *(pz_u *)L[i].q = PZ_MARK; *(pz_u *)L[i].p = PZ_MARK; *(pz_u *)&wts[i] = 0x3F800000u; }
            if (k) pz_take(L, P);
            const float sw = (1.0f - f) * PZ_F32(ctl + 4u * k + 0x24u) + PZ_F32(ctl + 4u * k + 0x14u) * f;
            if (sw > PZ_LO)
                for (uint32_t o = head; o; o = X_M32(o + 0xA0u)) {
                    if (!(pz_weight_at(c, o, f) >= (double)PZ_LO)) {
                        const uint32_t n = X_M32(o + 0xA0u);
                        if (!n || !((double)PZ_HI >= pz_weight_at(c, n, f))) continue;
                    }
                    if (PZ_UNLIKELY(!pz_clip(c, o, L, f, wts, &pl))) goto typed;
                }
            if (!k) pz_take(P, L);
            else {
                for (int i = 0; i < 22; ++i) if (PZ_UNLIKELY(pz_bits(L[i].q) != PZ_MARK && pz_bits(P[i].q) == PZ_MARK)) goto typed;   /* (stale words again) */
                for (int i = 0; i < 22; ++i) if (pz_bits(L[i].q) != PZ_MARK) pz_lerp(P[i].q, P[i].q, L[i].q, wts[i] * sw);
            }
        }
        pz_pool_out(c, &pl);
    }
    c->r[4] += 8u;
    ++dpl_pose_n[0];
    return 1;
typed:
    ++dpl_pose_n[5];
    return 0;
}
/* 0x153640 (ecx = the object, idx, t) ret 8 */
int dpl_pose_153640(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], idx = DPL_SM32(e + 4u), tu = DPL_SM32(e + 8u);
    const float t = pz_f(tu);
    if (t != PZ_F32(0x332640u + idx * 4u)) {
        const uint32_t nb = X_M32(X_M32(X_M32(X_M32(c->r[1] + 0xB8u) + 0x3Cu) + 4u) + 0x2Cu), an = X_M32(X_M32(0x33234Cu + idx * 4u) + 4u);
        const uint32_t nt = (uint32_t)(uint16_t)X_M16(an + 6u);
        uint32_t m = 0x332670u + idx * 0x580u;
        pz_walk w; pz_pool pl = { 0u, 0u }; pz_time z = { 256u, 0u, 0.0f }; pz_bone b;
        w.tr = pz_first(c, an, &pl);
        for (uint32_t i = 0; i < nb; ++i, m += 0x40u) {
            const uint8_t *tr = pz_track(c, &w);
            if (PZ_UNLIKELY(!tr)) goto typed;
            if (PZ_UNLIKELY(pz_sample(tr, &b, t, &z) != 3u && !i)) goto typed;      /* (no keys: the bone before's; the first has none) */
            if (__builtin_expect(pz_page(m, 0x40u), 1)) pz_q2m((float *)X_GWN(m, 0x40u), &b);
            else { uint32_t x[16]; pz_q2m((float *)(void *)x, &b); for (uint32_t j = 0; j < 16u; ++j) X_W32(m + j * 4u) = x[j]; }
            if (pl.n < nt) { w.tr = pl.p = w.nx; ++pl.n; } else w.tr = 0u;           /* 0x247710 */
        }
        X_W32(0x332640u + idx * 4u) = tu;
        pz_pool_out(c, &pl);
        dpl_pose_n[4] += nb;
        ++dpl_pose_n[1];
    }
    c->r[4] = e + 0xCu;
    return 1;
typed:
    ++dpl_pose_n[5];
    return 0;
}
/* 0x1CCA50 (ecx = the skeleton, the matrices) ret 4 */
int dpl_pose_1cca50(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], o = c->r[1], g = DPL_SM32(e + 4u);
    uint32_t nb = X_M32(X_M32(o + 4u) + 0x2Cu);
    if (nb > 22u) nb = 22u;
    if (nb > 1u) {
        const pz_u *const par = (const pz_u *)pz_in(c, X_M32(o + 0xCu), nb * 4u);
        if (PZ_UNLIKELY(!par || !pz_map(c, g, nb * 0x40u))) goto typed;
        for (uint32_t i = 1; i < nb; ++i) if (PZ_UNLIKELY(par[i] >= i)) goto typed;
        float *m = (float *)X_GWN(g, 0x1000u - (g & 0xFFFu) < nb * 0x40u ? 0x1000u - (g & 0xFFFu) : nb * 0x40u);
        if ((g & 0xFFFu) + nb * 0x40u > 0x1000u) {
            if (PZ_UNLIKELY((uint8_t *)X_GWN((g | 0xFFFu) + 1u, (g + nb * 0x40u) & 0xFFFu) != (uint8_t *)m + (0x1000u - (g & 0xFFFu)))) goto typed;
        }
        for (uint32_t i = 1; i < nb; ++i) pz_matprod(m + i * 16u, m + i * 16u, m + (PZ_MUT(4) && i == 5u ? 0u : par[i]) * 16u);
    }
    c->r[4] = e + 8u;
    ++dpl_pose_n[2];
    return 1;
typed:
    ++dpl_pose_n[5];
    return 0;
}
 
int dpl_pose_1dc650(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], m = DPL_SM32(e + 4u), s = X_M32(0x33D254u) + (DPL_SM32(e + 8u) << 5);
    if (PZ_UNLIKELY(!pz_page(m, 0x40u) || !pz_page(s, 0x20u))) { ++dpl_pose_n[5]; return 0; }
    float *const d = (float *)X_GWN(m, 0x40u);
    pz_q2m(d, (const pz_bone *)X_G(s));
    c->r[0] = m; c->r[4] = e + 0xCu;
    ++dpl_pose_n[3];
    return 1;
}
#if defined(XH_HARNESS)
void xh_pose_key(uint32_t w, float *o) { pz_key(w, o); }     /* (RcPoseKeys) */
#endif
