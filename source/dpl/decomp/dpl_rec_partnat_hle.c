/* PARTICLE BUILD NATIVE (recchain 2026-12-12, RULINGS_1211_ADD55 B). 0x26C6F0 turns one particle (a record of 68h / 5Ch bytes) into its 4 or
 * 2 vertices of 38h bytes; the build 0x252B00 asks it for one particle at a time. `int dpl_part_native = 1;` (menu PARTICLE BUILD NATIVE):
 * 1 = the row DplQv26C6F0 tries this first; 0, or anything listed below: its typed body.
 * EXACT, the leftovers included. The vertex template is made on the guest stack where the original makes it, and only its written fields are
 * written: the bytes it leaves unwritten (+0..3, +6, +7, +0Eh, +0Fh, +16h, +17h, +20h..23h, +2Ah, +2Bh; format 0 also +4, +5) are whatever the stack held, and go
 * into the vertices as they do today. Below it the stack gets the words the last call to touch each cell would leave: the pushes, the
 * _CIfmod frame, the _ftol2 frame - whose first cell is the last conversion's that was not 0.
 * Left to the typed body: other than one particle, a format past 1, x87 rounding other than to nearest, a conversion out of the int
 * range or NaN, a record or stack at no multiple of 4, a start or end time that is not above 0, a CRT state in which _CIfmod takes another path, a divisor word [2FBA20] other than 32767.0, a record over a page's end.
 * Rev b (RULINGS_1211_ADD65 UU5): no fmod in here; the clocks pass 32,767 after ~18 minutes of play. And counters in every build. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(XH_HARNESS)
int xh_pn_mut; uint32_t xh_pn_n[3];      /* (the tests' planted faults: 1 a conversion's first cell lost, 2 a corner's sign, 3 a leftover word cleared, 4 a colour off by one, 5 as 1 in format 0, 6 the colour 1 / 255, 7 the remainder's quotient rounded to a float, 8 no remainder taken; calls taken in format 0 / 1, calls left to the typed body) */
#define PN_MUT(n) (xh_pn_mut == (n))
#define PN_LEFT() (++xh_pn_n[2], ++dpl_part_n[1], 0)
#else
#define PN_MUT(n) 0
#define PN_LEFT() (++dpl_part_n[1], 0)
#endif
#if defined(XH_HARNESS)
int dpl_part_native = 0;
#else
int dpl_part_native = 1;   /* the Vita: = the menu row's default 1 (12-14); the PC tests keep theirs and set it themselves */
#endif
uint32_t dpl_part_n[2];            /* calls taken, calls left to the typed body; counted only with the switch on (the Port's [natives] line; one thread enters) */
#define PN_AI static inline __attribute__((always_inline))
typedef float pn_f __attribute__((may_alias)); typedef uint32_t pn_u __attribute__((may_alias)); typedef uint16_t pn_h __attribute__((may_alias));
typedef uint32_t pn_uu __attribute__((may_alias, aligned(1))); typedef uint16_t pn_hu __attribute__((may_alias, aligned(1)));   /* (the vertices: the scratch block lies at any address) */
PN_AI uint32_t pn_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
PN_AI int pn_in(float f) { return f > -2147483648.0f && f < 2147483648.0f; }      /* (NaN: no) */
PN_AI int pn_ind(double d) { return d > -2147483648.0 && d < 2147483647.0; }
/* fmod(t, 32767) of a float 0 < t < 2147483520. Every float from 32767 up gives fmod's bits (the coordinator's check and tools/rem.c) */
PN_AI double pn_rem(double t) { if (t < 32767.0 || PN_MUT(8)) return t; const double q = t / 32767.0; return t - 32767.0 * (double)(int32_t)(PN_MUT(7) ? (double)(float)q : q); }
/* one _ftol2: x -> its frame's words; first = its first cell, written only when the rounded integer is not 0 */
typedef struct { uint32_t f, lo, hi, first; int wrote; double top, under; } pn_cv;
PN_AI void pn_ftol(pn_cv *v, double x)
{
    const int32_t t = (int32_t)x; const double fr = x - (double)t;
    const int32_t a = fr > 0.5 ? 1 : fr < -0.5 ? -1 : fr == 0.5 ? (t & 1) : fr == -0.5 ? -(t & 1) : 0;
    const int32_t r = (int32_t)((uint32_t)t + (uint32_t)a); const double rd = (double)t + (double)a, d = x - rd;
    v->f = pn_bits((float)x); v->lo = (uint32_t)r; v->hi = (uint32_t)(r >> 31); v->under = rd;
    if (r) { v->first = pn_bits((float)d); v->wrote = 1; v->top = d; } else v->top = x;
}
/* the first cell when the last conversion rounded to 0: the latest one before it that did not. x: a time before it (or 0), then the colours, backwards */
static __attribute__((noinline)) void pn_first(pn_cv *v, double x, const pn_f *col, int n, double k255)
{
    static const uint8_t ord[8] = { 0, 3, 1, 2, 4, 7, 5, 6 };       /* (the order the floats are converted in) */
    for (;;) {
        pn_cv w; w.wrote = 0; w.first = 0; pn_ftol(&w, x);
        if (w.wrote) { v->first = w.first; v->wrote = 1; return; }
        if (n-- <= 0) return;
        x = (double)col[ord[n]] * k255;
    }
}
/* 4 colour floats -> bytes 2, 1, 0, 3 of a word, each trunc(f x 255) mod 100h. 0 <= f < 2: F = trunc(f x 2^30), then trunc(F x 255 / 2^30).
 * Checked against the exact product for every float in the range (tools/colours.py): one differs, 3B808081h = 1 / 255 (F drops its last bit), put right here. */
typedef float pn_v4 __attribute__((vector_size(16), aligned(4), may_alias)); typedef int32_t pn_i4 __attribute__((vector_size(16))); typedef uint32_t pn_u4 __attribute__((vector_size(16)));
PN_AI int pn_col(const pn_f *f, uint32_t *out, double k255)
{
#if defined(__ARM_NEON)
    const float32x4_t v = vld1q_f32((const float *)f);
    const uint32x4_t in = vcltq_u32(vreinterpretq_u32_f32(v), vdupq_n_u32(0x40000000u));   /* +0 .. below 2, by the bits */
    const uint32x2_t ia = vand_u32(vget_low_u32(in), vget_high_u32(in));
    if (__builtin_expect((vget_lane_u32(ia, 0) & vget_lane_u32(ia, 1)) != 0u, 1)) {
        const int32x4_t F = vcvtq_n_s32_f32(v, 30), lo = vsubq_s32(vshlq_n_s32(vandq_s32(F, vdupq_n_s32(0x3FFFFF)), 8), F), c = vsubq_s32(vaddq_s32(vshrq_n_s32(F, 22), vshrq_n_s32(lo, 30)), vreinterpretq_s32_u32(vceqq_u32(vreinterpretq_u32_f32(v), vdupq_n_u32(0x3B808081u))));
        static const int32_t sh[4] = { 16, 8, 0, 24 };
        const uint32x4_t w = vshlq_u32(vandq_u32(vreinterpretq_u32_s32(c), vdupq_n_u32(0xFFu)), vld1q_s32(sh));
        const uint32x2_t o = vorr_u32(vget_low_u32(w), vget_high_u32(w));
        *out = vget_lane_u32(o, 0) | vget_lane_u32(o, 1); return 1;
    }
#else
    if (f[0] >= 0.0f && f[0] < 2.0f && f[1] >= 0.0f && f[1] < 2.0f && f[2] >= 0.0f && f[2] < 2.0f && f[3] >= 0.0f && f[3] < 2.0f) {   /* (the same arithmetic, a lane at a time) */
        static const uint8_t sh[4] = { 16, 8, 0, 24 }; uint32_t w = 0;
        for (int i = 0; i < 4; ++i) { const int32_t F = (int32_t)(f[i] * 1073741824.0f), lo = (int32_t)(((uint32_t)F & 0x3FFFFFu) << 8) - F; w |= ((uint32_t)((F >> 22) + (lo >> 30) + (pn_bits(f[i]) == 0x3B808081u && !PN_MUT(6))) & 0xFFu) << sh[i]; }
        *out = w; return 1;
    }
#endif
    const double a = (double)f[0] * k255, b = (double)f[1] * k255, c = (double)f[2] * k255, d = (double)f[3] * k255;
    if (!(pn_ind(a) & pn_ind(b) & pn_ind(c) & pn_ind(d))) return 0;
    *out = (uint32_t)(int32_t)d << 24 | ((uint32_t)(int32_t)a & 0xFFu) << 16 | ((uint32_t)(int32_t)b & 0xFFu) << 8 | ((uint32_t)(int32_t)c & 0xFFu); return 1;
}
PN_AI pn_v4 pn_mul(pn_v4 a, pn_v4 b)
{
#if defined(__ARM_NEON)
    return (pn_v4)vmulq_f32((float32x4_t)a, (float32x4_t)b);   /* (denormals flushed: the products only go through pn_half, 0 either way) */
#else
    return a * b;
#endif
}
/* the template's 38h bytes to the corners at o */
PN_AI void pn_copy(uint8_t *restrict o, const uint8_t *restrict T, int n)
{
#if defined(__ARM_NEON)
    const uint8x16_t a = vld1q_u8(T), b = vld1q_u8(T + 16), c = vld1q_u8(T + 32); const uint8x8_t d = vld1_u8(T + 48);
    for (int i = 0; i < n; ++i, o += 56) { vst1q_u8(o, a); vst1q_u8(o + 16, b); vst1q_u8(o + 32, c); vst1_u8(o + 48, d); }
#else
    for (int i = 0; i < n; ++i, o += 56) memcpy(o, T, 56);
#endif
}
/* 4 floats -> their truncated low halves, two to a word (0 | 1 << 16, 2 | 3 << 16); 0 when one is out of the int range or NaN */
PN_AI int pn_half(const pn_v4 v, uint32_t out[2])
{
#if defined(__ARM_NEON)
    const float32x4_t f = (float32x4_t)v; const uint32x4_t in = vcltq_u32(vbicq_u32(vreinterpretq_u32_f32(f), vdupq_n_u32(0x80000000u)), vdupq_n_u32(0x4F000000u));   /* below 2^31, by the bits */
    const uint32x2_t ia = vand_u32(vget_low_u32(in), vget_high_u32(in));
    vst1_u16((uint16_t *)out, vreinterpret_u16_s16(vmovn_s32(vcvtq_s32_f32(f))));
    return (vget_lane_u32(ia, 0) & vget_lane_u32(ia, 1)) != 0u;
#else
    uint32_t t[4]; for (int i = 0; i < 4; ++i) { if (!pn_in(v[i])) return 0; t[i] = (uint32_t)(int32_t)v[i] & 0xFFFFu; }
    out[0] = t[0] | t[1] << 16; out[1] = t[2] | t[3] << 16; return 1;
#endif
}
/* the stack below the entry esp by distance, in one piece on the device (its stack lies flat in the host's memory) */
#if defined(__vita__) && !defined(XV_CHECK_GUEST_ADDRESS) && !defined(XV_COW_CHECK) && !defined(XV_STAMP_WRITES)
#define SK_BASE uint8_t *const sk_ = (uint8_t *)DPL_SGW(e - 0x360u)
#define SK(o) (*(pn_u *)(sk_ + (0x360 - (int)(o))))
#define SKB(o) (*(sk_ + (0x360 - (int)(o))))
#else
#define SK_BASE ((void)0)
#define SK(o) DPL_SW32(e - (uint32_t)(o))
#define SKB(o) DPL_SW8(e - (uint32_t)(o))
#endif
#define IMF(a) (*(const pn_f *)(imgb_ + (a)))                       /* (the image's constants) */
#define IMU(a) (*(const pn_u *)(imgb_ + (a)))
#define IMB(a) (*(const uint8_t *)(imgb_ + (a)))
#define R(o) (*(const pn_f *)(r + (o)))
#define RU(o) (*(const pn_u *)(r + (o)))
#define H(p, o) (*(pn_h *)((p) + (o)))
#define U(p, o) (*(pn_u *)((p) + (o)))
#define VU(o_) (*(pn_uu *)(o + (o_)))
#define VH(o_) (*(pn_hu *)(o + (o_)))
int dpl_part_quad(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], V = c->r[1], D = DPL_SM32(e + 4u), dst = DPL_SM32(e + 8u);
    const uint32_t fmt = X_M32(V + 0x10u), rec = X_M32(D + 12u), fcw = c->fcw;
    if (X_M32(D + 4u) != 1u || fmt > 1u || (fcw & 0xC20u) != 0x20u || (rec & 0xFFFu) > 0x1000u - 0x68u || ((rec | e) & 3u)) return PN_LEFT();
    const uint8_t *const r = (const uint8_t *)X_G(rec);
    const float k0 = IMF(0x2FBA94u); const double k255 = (double)IMF(0x2EA8B0u); const pn_f *const col = (const pn_f *)(r + (fmt ? 0x40u : 0x30u));
    uint32_t h[4], c1 = 0u, c2 = 0u; const float n5 = R(0x28) * k0;
    { const pn_v4 kk = { k0, k0, k0, k0 }; const pn_v4 a = pn_mul(*(const pn_v4 *)(r + 0x10), kk), b = pn_mul(*(const pn_v4 *)(r + 0x20), kk); if (!(pn_half(a, h) & pn_half(b, h + 2))) return PN_LEFT(); }   /* (+1Ch and +2Ch, which no one converts, are asked too: out of range they only send the call to the typed body) */
    if (!(pn_col(col, &c1, k255) & pn_col(col + 4, &c2, k255))) return PN_LEFT();
    const uint32_t p = c->fsp & 7u;
    uint8_t *const T = (uint8_t *)DPL_SGW(e - 0x54u);                /* the template, 38h bytes of the stack */
    uint32_t buf[4 * 14]; const uint32_t room = 0x1000u - (dst & 0xFFFu), size = fmt ? 0xE0u : 0x70u;
    pn_cv v; v.wrote = 0; v.first = 0;
    if (fmt) {
        const float t0 = R(0x60), t1 = R(0x64), y0 = R(0x30), y1 = R(0x34), kn = IMF(0x2FBAA0u), kp = IMF(0x2FBA98u), km = IMF(0x2FBA9Cu), half = IMF(0x2FCB54u);
        const float s = IMF(0x2FCB3Cu) / (t1 - t0), a = (R(0x38) - y0) * s * half, b = (R(0x3C) - y1) * s * half;
        uint32_t g[4];
        { const pn_v4 v0 = { y0, y1, a, b }, v1 = { kn, kn, km, km }, v2 = { kp, kp, k0, k0 }; if (!(pn_half(pn_mul(v0, v1), g) & pn_half(pn_mul(v0, v2), g + 2))) return PN_LEFT(); }
        if (!(t0 > 0.0f && t0 < 2147483520.0f && t1 > 0.0f && t1 < 2147483520.0f) ||
            IMU(0x31C180u) == 0u || IMB(0x31B922u) == 5u || IMB(0x31BD90u) != 0u || IMU(0x31B924u) != 0x26D284u || IMU(0x3F0EFCu) != 0u) return PN_LEFT();
        if (IMU(0x2FBA24u) != 0x40DFFFC0u || IMU(0x2FBA20u) != 0u) return PN_LEFT();      /* (32767.0) */
        const double r1 = pn_rem((double)t1), r0 = pn_rem((double)t0);
        const float f1 = (float)r1;
        const uint32_t w0 = (uint32_t)(int32_t)r0; pn_ftol(&v, (double)f1); const uint32_t w1 = (uint32_t)(int32_t)f1;
        if (!v.wrote && !PN_MUT(1)) pn_first(&v, r0, col, 8, k255);
        H(T, 4) = 0u; H(T, 0x24) = (uint16_t)w0; H(T, 0x26) = (uint16_t)w1; U(T, 0x1C) = PN_MUT(4) ? c2 ^ 0x01000000u : c2;
        U(T, 8) = h[0]; H(T, 12) = (uint16_t)h[1]; U(T, 0x10) = h[2]; H(T, 0x14) = (uint16_t)h[3];
        U(T, 0x18) = c1; U(T, 0x2C) = RU(0); U(T, 0x30) = RU(4); U(T, 0x34) = RU(8);
        uint8_t *const o = room >= size ? (uint8_t *)X_GWN(dst, size) : (uint8_t *)buf;
        const uint32_t im = g[0] & 0xFFFFu, jm = g[0] & 0xFFFF0000u, am = g[1] & 0xFFFFu, bm = g[1] & 0xFFFF0000u, ip = g[2] & 0xFFFFu, jp = g[2] & 0xFFFF0000u, ap = g[3] & 0xFFFFu, bp = g[3] & 0xFFFF0000u;
        if (PN_MUT(3)) H(T, 6) = 0u;
        pn_copy(o, T, 4);
        VU(0) = im | jm; VU(0x20) = am | bm; VH(0x28) = 0xFF00u;
        VU(0x38) = im | jp; VU(0x58) = am | (PN_MUT(2) ? bm : bp); VH(0x60) = 0u;
        VU(0x70) = ip | jp; VU(0x90) = ap | bp; VH(0x98) = 0x00FFu;
        VU(0xA8) = ip | jm; VU(0xC8) = ap | bm; VH(0xD0) = 0xFFFFu;
        if (room < size) x_guest_write(dst, buf, size);
        /* the stack below the template */
        SK_BASE; const uint32_t Eo = 0x7Cu, Ao = e - ((e - Eo - 0x24u) & ~15u), f0 = (uint32_t)c->fsw & ~0x4700u, nx = dst + X_M32(V + 0xCu) * 0x38u;
        SK(4) = c->r[3]; SK(8) = c->r[5]; SK(0xC) = c->r[6]; SK(0x10) = c->r[7];
        SK(0x14) = e + 8u; SK(0x18) = rec; SK(0x1C) = 0x26C72Du;
        SK(0x58) = V; SK(0x5C) = D; SK(0x60) = 0u; SK(0x64) = rec; SK(0x68) = pn_bits(f1); SK(0x6C) = 0x26C377u;
        SK(0x70) = rec; SK(0x74) = 0u; SK(0x78) = rec; SK(Eo) = 0x26C217u;
        SK(Eo + 4u) = V;
        SK(Eo + 0xA8u) = fcw | 0x133Fu << 16; SKB(Eo + 0xA4u) = (uint8_t)f0; SKB(Eo + 0xA3u) = (uint8_t)((f0 | 0x400u) >> 8);
        SK(Eo + 0x98u) = 0x31B914u; SKB(Eo + 0x94u) = 0u; SK(Eo + 0x2D8u) = c2; SKB(Eo + 0x2CCu) = (uint8_t)(DPL_SM8(e - Eo - 0x2CCu) | 3u);
        { uint64_t u; memcpy(&u, &r0, 8); SK(Eo + 0x2D4u) = (uint32_t)u; SK(Eo + 0x2D0u) = (uint32_t)(u >> 32); } SK(Eo + 0x2DCu) = 0x271688u;
        SK(Ao - 0x18u) = v.f; SK(Ao - 0x10u) = v.lo; SK(Ao - 0x14u) = v.hi; if (v.wrote) SK(Ao) = v.first;
        c->fsw = (uint16_t)f0;
        DPL_SW32(e + 8u) = nx + 0x38u; c->r[0] = 4u; c->r[1] = nx + 0x38u; c->r[2] = nx;
        memset(c->xmm, 0, 80); c->xmm[0][0] = y1 * kp; c->xmm[1][0] = y1 * kn; c->xmm[2][0] = kn; c->xmm[3][0] = kp; c->xmm[4][0] = k0;
    } else {
        const float u0 = R(0x50), u1 = R(0x54), w = R(0x58) * IMF(0x2F5320u);
        if (!(pn_in(u0) & pn_in(u1) & pn_in(w))) return PN_LEFT();
        pn_cv x; x.wrote = 0; x.first = 0; pn_ftol(&x, (double)col[2] * k255); if (!x.wrote && !PN_MUT(5)) pn_first(&x, (double)col[1] * k255, col, 2, k255);
        pn_ftol(&v, (double)col[6] * k255); if (!v.wrote) pn_first(&v, (double)col[5] * k255, col + 4, 2, k255);
        U(T, 8) = h[0]; H(T, 12) = (uint16_t)h[1]; U(T, 0x10) = h[2]; H(T, 0x14) = (uint16_t)h[3];
        U(T, 0x18) = c1; U(T, 0x2C) = RU(0); U(T, 0x30) = RU(4); U(T, 0x34) = RU(8); H(T, 0x24) = (uint16_t)(int32_t)u0; H(T, 0x26) = (uint16_t)(int32_t)u1; U(T, 0x20) = 0u; H(T, 0x28) = 0u;
        SK_BASE;
        uint8_t *const o = room >= size ? (uint8_t *)X_GWN(dst, size) : (uint8_t *)buf;
        pn_copy(o, T, 2);
        VH(0x58) = (uint16_t)(int32_t)w; VU(0x50) = c2; VH(0x60) = 0xFFFFu;
        if (room < size) x_guest_write(dst, buf, size);
        SK(4) = c->r[3]; SK(8) = c->r[5]; SK(0xC) = c->r[6]; SK(0x10) = c->r[7];
        SK(0x14) = e + 8u; SK(0x18) = rec; SK(0x1C) = 0x26C76Fu;
        SK(0x58) = V; SK(0x5C) = D; SK(0x60) = 0u; SK(0x64) = rec;
        SK(0x70) = rec; SK(0x74) = 0u; SK(0x78) = rec;
        uint32_t Eo = 0x7Cu, Ao = e - ((e - Eo - 0x24u) & ~15u);              /* the first four conversions, under 0x26C240 */
        SK(Eo) = 0x26C309u; SK(Eo + 4u) = D;
        SK(Ao - 0x18u) = x.f; SK(Ao - 0x10u) = x.lo; SK(Ao - 0x14u) = x.hi; if (x.wrote) SK(Ao) = x.first;
        Eo = 0x68u; Ao = e - ((e - Eo - 0x24u) & ~15u);                       /* the last four, under 0x26C570 itself */
        SK(Eo) = 0x26C612u; SK(Eo + 4u) = e + 8u;
        SK(Ao - 0x18u) = v.f; SK(Ao - 0x10u) = v.lo; SK(Ao - 0x14u) = v.hi; if (v.wrote) SK(Ao) = v.first;
        DPL_SW32(e + 8u) = dst + 0xA8u; c->r[0] = 2u; c->r[1] = dst + 0xA8u; c->r[2] = dst;
        memset(c->xmm, 0, 32); c->xmm[0][0] = w; c->xmm[1][0] = n5;
    }
    c->st[(p - 1u) & 7u] = v.top; c->st[(p - 2u) & 7u] = v.under;
    c->r[4] = e + 0xCu;
#if defined(XH_HARNESS)
    ++xh_pn_n[fmt];
#endif
    ++dpl_part_n[0];
    return 1;
}
