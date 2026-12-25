/* MESH COPY NATIVE (material 2026-12-12, RULINGS_1211_ADD38): the fast part of the row DplMesh26A0A0 on 0x26A0A0 (recchain's,
 * src/dpl_recchain_hot_hle.c), which packs vertices on their way into a vertex buffer: 48 bytes (position, normal, u v, colour, all
 * floats) to 24 (position, normal 11:11:10, u v 2 x 16, colour 4 x 8). One format; nothing else comes here.
 * `int dpl_mesh_native = 1;` (menu MESH COPY NATIVE). dpl_mesh_fast packs all vertices but the LAST and moves ecx / edx and the count
 * to it; the row's own body then does the last one, so every register, the x87 slots and the dead stack are what that body leaves.
 * Exact. The nine fistp's round a float's double to the nearest integer, ties to even, and keep its low 8 to 16 bits. Adding
 * 1.5 x 2^23 to the float does the same rounding once (one unit in the last place = 1) for |f| < 2^22; the sum's low bits are the
 * integer's. A sum with another exponent (a larger value, an infinity, a NaN) is noticed at the end of the stretch, and the row's
 * body does the whole call again: source and destination never overlap here. NEON's flush of denormals cannot show: a product below
 * 2^-126, or one from a denormal input, rounds to 0 either way. Its rounding is always to nearest; another mode (the guest's fcw or the
 * host's FPSCR) is left to the row's body. Every other vector operation is on integers or copies bits. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#ifndef MC_MUT
#define MC_MUT 0
#endif
#if defined(XH_HARNESS)
int dpl_mesh_native = 0;
#else
int dpl_mesh_native = 1;   /* the Vita: = the menu row's default 1 (12-14); the PC tests keep theirs and set it themselves */
#endif
#if defined(XH_HARNESS)
uint32_t xh_mesh_n[4], xh_mesh_at[16][2];   /* (statistics, the switch on: calls, vertices, calls of 2 or more, calls left to the body by a value; callers of 0x2529F0) */
#endif
#if MC_MUT == 2
#define MC_NY 0x3FFu
#else
#define MC_NY 0x7FFu
#endif
#if MC_MUT == 3
#define MC_SR 0u
#define MC_SB 16u
#else
#define MC_SR 16u
#define MC_SB 0u
#endif
/* n vertices inside one host page each side; returns the bits in which any sum left the exponent of 2^23.
 * The host's form is the same arithmetic a value at a time; the NEON form is tested as compiled, in the ARM interpreter. */
#if defined(__ARM_NEON)
static uint32_t mc_run(const uint8_t *restrict s, uint8_t *restrict d, uint32_t n, const float kn, const float kz, const float kt, const float kc)
{
    const float32x4_t k0 = { kn, kn, kz, kt }, k1 = vdupq_n_f32(kc), m = vdupq_n_f32(12582912.0f); const float32x2_t k2 = vdup_n_f32(kt);
    const uint32x4_t ex = vdupq_n_u32(0x4B000000u), m0 = { 0x7FFu, MC_NY, 0xFFFFFFFFu, 0u }, m1 = vdupq_n_u32(0xFFu);
    const int32x4_t s0 = { 0, 11, 22, 0 }, s1 = { MC_SR, 8, MC_SB, 24 };
    uint32x4_t bad = vdupq_n_u32(0u);
    for (; n; --n, s += 48, d += 24) {
        const uint32x4_t a = vreinterpretq_u32_f32(vaddq_f32(vmulq_f32(vld1q_f32((const float *)(s + 12)), k0), m));            /* nx ny nz (u) */
        const uint32x2_t t = vreinterpret_u32_f32(vadd_f32(vmul_f32(vld1_f32((const float *)(s + 24)), k2), vget_low_f32(m)));     /* u v */
        const uint32x4_t b = vreinterpretq_u32_f32(vaddq_f32(vmulq_f32(vld1q_f32((const float *)(s + 32)), k1), m));           /* r g b a */
        bad = vorrq_u32(bad, vorrq_u32(vorrq_u32(veorq_u32(a, ex), veorq_u32(b, ex)), veorq_u32(vcombine_u32(t, t), ex)));
        const uint32x4_t x = vshlq_u32(vandq_u32(a, m0), s0), y = vshlq_u32(vandq_u32(b, m1), s1);
        const uint32x2_t w = vpadd_u32(vorr_u32(vget_low_u32(x), vget_high_u32(x)), vorr_u32(vget_low_u32(y), vget_high_u32(y)));   /* normal, colour */
        const uint32x2_t uv = vreinterpret_u32_u16(vmovn_u32(vcombine_u32(t, t)));
        vst1q_u32((uint32_t *)d, vld1q_u32((const uint32_t *)s));                                                               /* x y z, then over the fourth: */
        vst1_u32((uint32_t *)(d + 12), vtrn_u32(w, uv).val[0]);                                                                 /* normal, u v */
        vst1_lane_u32((uint32_t *)(d + 20), w, 1);
    }
    const uint32x2_t r = vorr_u32(vget_low_u32(bad), vget_high_u32(bad));
    return (vget_lane_u32(r, 0) | vget_lane_u32(r, 1)) & 0xFF800000u;
}
#else
static uint32_t mc_fix(const uint8_t *p, float k) { float f; memcpy(&f, p, 4); f = f * k; f = f + 12582912.0f; uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t mc_run(const uint8_t *restrict s, uint8_t *restrict d, uint32_t n, const float kn, const float kz, const float kt, const float kc)
{
    uint32_t bad = 0u;
    for (; n; --n, s += 48, d += 24) {
        const uint32_t nx = mc_fix(s + 12, kn), ny = mc_fix(s + 16, kn), nz = mc_fix(s + 20, kz), u = mc_fix(s + 24, kt), v = mc_fix(s + 28, kt),
                       r = mc_fix(s + 32, kc), g = mc_fix(s + 36, kc), b = mc_fix(s + 40, kc), a = mc_fix(s + 44, kc);
        const uint32_t w[3] = { (nx & 0x7FFu) | (ny & MC_NY) << 11 | nz << 22, (u & 0xFFFFu) | v << 16, (r & 0xFFu) << MC_SR | (g & 0xFFu) << 8 | (b & 0xFFu) << MC_SB | a << 24 };
        bad |= (nx ^ 0x4B000000u) | (ny ^ 0x4B000000u) | (nz ^ 0x4B000000u) | (u ^ 0x4B000000u) | (v ^ 0x4B000000u) | (r ^ 0x4B000000u) | (g ^ 0x4B000000u) | (b ^ 0x4B000000u) | (a ^ 0x4B000000u);
        memcpy(d, s, 12); memcpy(d + 12, w, 12);
    }
    return bad & 0xFF800000u;
}
#endif
void dpl_mesh_fast(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], n0 = DPL_SM32(e + 4u);
    uint32_t s = c->r[1], d = c->r[2], n = n0 - 1u;
#if defined(XH_HARNESS)
    { ++xh_mesh_n[0]; xh_mesh_n[1] += n0; xh_mesh_n[2] += n0 > 1u; const uint32_t at = DPL_SM32(e + 0x40u); for (int i = 0; i < 16; ++i) if (!xh_mesh_at[i][0] || xh_mesh_at[i][0] == at) { xh_mesh_at[i][0] = at; xh_mesh_at[i][1] += n0; break; } }
#endif
    if (n - 1u >= 0xFFFFu || ((s | d) & 3u) || ((c->fcw >> 10) & 3u) || (d < s + 48u * n0 && s < d + 24u * n0)) return;   /* 2 to 65,536 vertices */
#if defined(__arm__)
    { uint32_t f; __asm__("vmrs %0, fpscr" : "=r"(f)); if (f & 0x00C00000u) return; }
#endif
    const float kn = X_MF32(0x2F63A4u), kz = X_MF32(0x2F63A8u), kt = X_MF32(0x2F5320u), kc = X_MF32(0x2EA8B0u);
    uint32_t bad = 0u;
    while (n) {
        const uint32_t rs = 0x1000u - (s & 0xFFFu), rd = 0x1000u - (d & 0xFFFu);
        uint32_t k = rs / 48u; if (k > rd / 24u) k = rd / 24u;
        if (k > n) k = n;
        if (k) bad |= mc_run((const uint8_t *)X_G(s), (uint8_t *)X_GWN(d, 24u * k), k, kn, kz, kt, kc);
        else {                                                                  /* a vertex over a page's end: through a copy */
            uint32_t ts[12], td[6];
            for (uint32_t i = 0; i < 12u; ++i) ts[i] = X_M32(s + 4u * i);
            bad |= mc_run((const uint8_t *)ts, (uint8_t *)td, 1u, kn, kz, kt, kc); k = 1u;
            for (uint32_t i = 0; i < 6u; ++i) X_W32(d + 4u * i) = td[i];
        }
        s += 48u * k; d += 24u * k; n -= k;
    }
#if MC_MUT != 1
    if (bad) {                                                                  /* the row's body does the whole call again */
#if defined(XH_HARNESS)
        ++xh_mesh_n[3];
#endif
        return;
    }
#endif
#if MC_MUT == 4
    d += 24u;
#endif
    c->r[1] = s; c->r[2] = d; DPL_SW32(e + 4u) = 1u;                            /* (the argument's cell: the body stores a float there) */
}
