/* SOUND PASS NATIVE (recchain RC-21, 2026-12-20, ADD96 BA320 A). The 3D sound pass 0x1D2DC0 (row DplSnd1D2DC0) runs the voice update 0x1D2060 for
 * each of its 150 voices. `int dpl_sndnat_native` (1 on the Vita, 0 in the PC tests) (menu SOUND PASS NATIVE): 1 = the row's loop hands its voices to dpl_sndnat_run, which does
 * the usual voice by hand: an idle one, one out of range, one that plays (position, the pan maths, volume, frequency, status).
 * Everything else (a voice that starts, stops, enters or leaves its range, plays a one-off request) goes to the typed 0x1D2060 as before, decided
 * BEFORE anything is written. So does the last voice: its call leaves the six frame words every call writes, and nothing below differs.
 * Exact: the same guest stores, the same DirectSound calls with the same arguments in the same order, the same stack words below the pass (each
 * (the game's instructions are left out here)
 * xmm1 are dead: the pass reloads them after the loop.
 * The constants are the image's .rdata words (tools/constchk.py compares them). */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_crt_x87.h"
#if defined(XH_HARNESS)
int dpl_sndnat_native = 0;
#else
int dpl_sndnat_native = 1;   /* R473, BA325: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_sndnat_n[4];          /* with the switch on: voices that played, voices out of range, voices handed to the typed body, log2 calls */
void xv_hle_DplSnd1CFEA0(xctx *c);
#if defined(XH_HARNESS)
int xh_sndnat_mut;                 /* (the tests' planted faults: 1 the kept volume taken without its key, 2 the pan's sign, 3 a stack word, 4 the playing mark, 5 the range's edge) */
#define SN_MUT(n) (xh_sndnat_mut == (n))
#define SN_OWN(addr, fn) do { uint32_t xvfn_ = xv_cur_fn; xv_cur_fn = 0x80000000u | (uint32_t)(addr); fn(c); xv_cur_fn = xvfn_; } while (0)
#else
#define SN_MUT(n) 0
#define SN_OWN(addr, fn) XV_HLE_CALL(addr, fn)
#endif
static inline uint32_t sn_u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float sn_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t sn_cvtt(float f) { return (f >= -2147483648.0f && f < 2147483648.0f) ? (uint32_t)(int32_t)f : 0x80000000u; }
#define PI_F   0x1.921fb6p+1f
#define PI2_F  0x1.921fb6p+2f
#define PIH_F  0x1.921fb6p+0f

/* 0x112A0: the arc tangent's approximation; *den = xmm3 */
static inline double sn_atan(float x, float *den)
{
    float s = 1.0f;
    if (0.0f > x) { x = 0.0f - x; s = -1.0f; }
    const int big = x > 1.0f;
    const float m = big ? 1.0f / x : x;
    const float d = m * m * 0x1.1eb852p-2f + 1.0f;
    float r = m / d;
    if (big) r = PIH_F - r;
    *den = d;
    return (double)r * (double)s;
}
/* 0x11320(a, b); x3 / x4 = what it leaves in xmm3 / xmm4 (untouched for a = 0) */
static inline double sn_atan2(float a, float b, float *x3, float *x4)
{
    if (a == 0.0f) return b < 0.0f ? (double)PI_F : 0.0;
    *x4 = b;
    const float q = b / a, aq = q > 0.0f ? q : 0.0f - q;
    *x3 = aq;
    if (0x1.4f8b58p-17f > aq) return a > 0.0f ? (double)PIH_F : (double)-PIH_F;
    const float p = a / b;
    if (0.0f > b) return (a < 0.0f ? (double)-PI_F : (double)PI_F) - sn_atan(0.0f - p, x3);
    return sn_atan(p, x3);
}
/* _ftol2's frame (called with esp = E, ebp = bp; the return address at E) */
static inline __attribute__((always_inline)) uint32_t sn_ftol(xctx *restrict c, DPL_BASES_PARAMS, uint32_t E, uint32_t bp, double x, uint32_t *edx)
{
    DPL_BASES_USED();
    if (__builtin_expect(!(x >= -2147483648.0 && x < 2147483648.0), 0)) {
        c->r[4] = E; c->r[5] = bp; c->fsp = (c->fsp - 1u) & 7u; c->st[c->fsp & 7u] = x;
        dpl_crt_ftol2(c);
        *edx = c->r[2];
        return c->r[0];
    }
    const uint32_t A = (E - 0x24u) & ~0xFu;
    const int32_t i = (int32_t)x;
    const double f = x - (double)i;
    const int32_t adj = f > 0.5 ? 1 : f < -0.5 ? -1 : f == 0.5 ? (i & 1) : f == -0.5 ? -(i & 1) : 0;
    const int64_t R = (int64_t)i + adj;
    DPL_SW32(E - 4u) = bp;
    DPL_SW32(A + 0x18u) = sn_u((float)x);
    DPL_SW32(A + 0x10u) = (uint32_t)R;
    DPL_SW32(A + 0x14u) = (uint32_t)((uint64_t)R >> 32);
    if (R) DPL_SW32(A) = sn_u((float)(f - (double)adj));
    *edx = i < 0 ? 0xFFFFFFFFu : 0u;
    return (uint32_t)i;
}
static struct { uint32_t nkey; double x; } sn_vol[150];   /* a voice's last volume: ~its bits, the log's result (a function of the bits alone) */

/* one voice; E = esp at the typed call (its return address' slot), fa = the flag word's address. 0 = the typed body's (nothing written) */
static inline __attribute__((always_inline)) int sn_voice(xctx *restrict c, DPL_BASES_PARAMS, uint32_t fa, uint32_t f, uint32_t E, uint32_t slot, uint32_t edi)
{
    DPL_BASES_USED();
    const uint32_t v = fa - 0x28u, a = (E - 12u) & ~15u, S = a - 0x50u;
    const dpl_view w = dpl_view_map_t(xpt_, v, 0x68u);
    uint8_t *const h = w.h;
    if (!h) return 0;
#define VR(o)     (*(const xu32_u *)(h + (o)))
#define VF(o)     (*(const xf32_u *)(h + (o)))
#define VW(o, x)  do { *(xu32_u *)(h + (o)) = (x); DPL_STAMP(h + (o), v + (o)); DPL_WR_NOTE(v + (o)); } while (0)
#define SW(o, x)  (DPL_SW32(S - (o)) = (x))
#define AW(o, x)  (DPL_SW32(a - (o)) = (x))
    const uint32_t buf = VR(8), o = VR(4);
    uint32_t edx = c->r[2];
    const int on = h[0x64] != 0;
    const int play = on && !(0x1.4f8b58p-17f > VF(0x30));
    if (play ? !buf || (f & 0x40A0u) : buf || !(f & 0x2000u)) return 0;
    if (o & 3u) return 0;                                                    /* (a float across a page edge: the typed loads go by each page; the game's pointer is aligned) */
#if defined(XH_HARNESS)
    { int xh_guest_mapped(uint32_t a, uint32_t n);   /* (random cases: a stray pointer is read once, by the typed body, as the harness counts) */
      if ((f & 0x10u) && (!xh_guest_mapped(o + 0x70u, 16u) || (VR(0x34) && (!xh_guest_mapped(VR(0x34), 16u) || (VR(0x38) && !xh_guest_mapped(VR(0x38), 16u)))))) return 0; }
#endif
    if (f & 0x10u) {
        const uint32_t src = VR(0x34), vel = src ? VR(0x38) : 0u;   /* (no source: both are the fixed one) */
        uint32_t p[4] = { 0u, 0u, 0u, 0x3F800000u }, u[4] = { 0u, 0u, 0u, 0x3F800000u };
        if (src) {
            if (src - (v - 0xFu) < 0x77u) return 0;                          /* (a source inside the voice: its copy's order matters) */
            for (uint32_t i = 0; i < 4u; ++i) p[i] = X_M32(src + 4u * i);
        }
        if (vel) {
            if (vel - (v - 0xFu) < 0x77u) return 0;
            for (uint32_t i = 0; i < 4u; ++i) u[i] = X_M32(vel + 4u * i);
        }
        uint32_t L[4]; float q[4];
        for (uint32_t i = 0; i < 4u; ++i) { L[i] = X_M32(o + 0x70u + 4u * i); q[i] = sn_f(p[i]) - sn_f(L[i]); }
        const double D = sqrt(((double)q[3] * (double)q[3] + (double)q[2] * (double)q[2]) + (double)q[0] * (double)q[0]);
        const float d = (float)D;
        if (on ? d > (SN_MUT(5) ? 101.0f : 100.0f) : 100.0f >= d) return 0;                         /* it leaves or enters its range: the callback */
        for (uint32_t i = 0; i < 4u; ++i) { VW(0x3Cu + 4u * i, p[i]); AW(0x30u - 4u * i, sn_u(q[i])); }
        for (uint32_t i = 0; i < 4u; ++i) VW(0x4Cu + 4u * i, u[i]);
        AW(0xCu, sn_u(d));
        if (7.0 > D) {
            if (d > 2.5f) {                                                  /* the pan: the voice turned about the listener */
                float ang = 0.0f;
                if (!(0x1.a36e2ep-14f > fabsf(q[0]) && 0x1.a36e2ep-14f > fabsf(q[2]))) {
                    float x3 = c->xmm[3][0], x4 = 0.0f;
                    const double t = sn_atan2(q[0], q[2], &x3, &x4);
                    if (q[0] != 0.0f) {
                        c->xmm[3][0] = x3; c->xmm[3][1] = c->xmm[3][2] = c->xmm[3][3] = 0.0f;
                        c->xmm[4][0] = x4; c->xmm[4][1] = c->xmm[4][2] = c->xmm[4][3] = 0.0f;
                    }
                    ang = (float)(t + (double)X_MF32(o + 0x20328u));
                    if (ang > PI2_F) ang = ang - PI2_F;
                    if (0.0f > ang) ang = ang + PI2_F;
                }
                const uint32_t deg = sn_cvtt(ang * 0x1.ca5dc0p+5f);
                const float k = (d - 2.5f) * 0x1.c71c72p-3f;
                const int32_t sd = (int32_t)deg;
                uint32_t n;
                if (sd >= 0 && sd < 0x5A) n = sn_cvtt(k * (float)sd);
                else if (sd >= 0x5A && sd < 0xB4) n = 0xB4u - sn_cvtt(k * (float)(int32_t)(0xB4u - deg));
                else if (sd >= 0xB4 && sd < 0x10E) n = sn_cvtt(k * (float)(int32_t)(deg - 0xB4u)) + 0xB4u;
                else n = 0x168u - sn_cvtt(k * (float)(int32_t)(0x168u - deg));
                const float rad = (float)((double)(int32_t)n * (double)0x1.6c16c2p-8f * (double)PI_F);
                /* 0x11180 / 0x11050: the cosine and the sine, one reduction for both */
                float r = rad, sq = rad * rad; double sc = 1.0;
                if (sq > 0x1.3bd3cep+3f) {
                    const double X = ((double)rad + (double)PI_F) * (double)0x1.45f306p-3f;
                    const uint32_t g16 = X_IMG32(0x31B904u) & 0xFFFFu, hx = dpl_crt_dhi(X) & 0xFFFF0000u;
                    int32_t t, adj; double F;
                    if (dpl_crt_round_fast(g16, X, &t, &adj)) { F = (double)t + (double)adj; if (F == 0.0) F = __builtin_copysign(0.0, X); }
                    else F = dpl_crt_round(g16, X);
                    const double e_ = (double)rad - F * (double)PI2_F;
                    r = (float)e_; sq = (float)(e_ * (double)r);
                    SW(0x28u, 0x11097u); SW(0x2Cu, a); SW(0x30u, dpl_crt_dhi(F)); SW(0x34u, dpl_crt_dlo(F)); SW(0x38u, E - 4u); SW(0x3Cu, v);
                    SW(0x40u, hx | c->fcw); SW(0x44u, (uint32_t)(int32_t)(int16_t)c->fcw); SW(0x48u, 0x26CACDu); SW(0x4Cu, S - 0x2Cu); SW(0x50u, hx | g16);
                }
                if (r > PIH_F) { r = PI_F - r; sq = r * r; sc = -1.0; }
                else if (-PIH_F > r) { r = r + PI_F; sq = r * r; sc = -2.0; }
                const double z = (double)sq;
                const double cs = ((((((z * (double)0x1.f07c20p-8f - 1.0) * z * (double)0x1.6c16c2p-7f + 1.0) * z * (double)0x1.24924ap-6f - 1.0)
                                  * z * (double)0x1.111112p-5f + 1.0) * z * (double)0x1.555556p-4f - 1.0) * z * 0.5 + 1.0) * (sc < 0.0 ? -1.0 : 1.0);
                const double sn = ((((((z * (double)0x1.a41a42p-8f - 1.0) * z * (double)0x1.29e412p-7f + 1.0) * z * (double)0x1.c71c72p-7f - 1.0)
                                  * z * (double)0x1.861862p-6f + 1.0) * z * (double)0x1.99999ap-5f - 1.0) * z * (double)0x1.555556p-3f + 1.0)
                                  * (sc == -2.0 && !SN_MUT(2) ? -1.0 : 1.0) * (double)r;
                const float vz = (float)-(cs * (double)d), vx = (float)-(sn * (double)d);
                SW(0x24u, sn_u(vx));
                const uint32_t y = VR(0x40);
                for (uint32_t j = 0; j < 4u; ++j) {                          /* 0x2A6020 by the listener's matrix +30h, then 0x3F470 */
                    const uint32_t m = o + 0x30u + 4u * j;
                    double s = (double)vx * (double)X_MF32(m);
                    s = s + 0.0 * (double)X_MF32(m + 0x10u);
                    s = s + (double)vz * (double)X_MF32(m + 0x20u);
                    s = s + 0.0 * (double)X_MF32(m + 0x30u);
                    const float t = (float)s; const uint32_t g = sn_u(t + sn_f(L[j]));
                    AW(0x30u - 4u * j, sn_u(t)); AW(0x20u - 4u * j, sn_u(t)); AW(0x40u - 4u * j, g);
                    SW(0x20u - 4u * j, g);
                    if (j != 1u) VW(0x3Cu + 4u * j, g); else VW(0x40u, y);
                    if (j == 2u) edx = g;
                }
                AW(0x10u, y); AW(8u, sn_u(rad)); AW(4u, sn_u(d));
                SW(4u, a - 0x20u); SW(8u, a - 0x40u); SW(0xCu, SN_MUT(3) ? 0x1D2404u : 0x1D2408u); SW(0x10u, a);
                c->xmm[2][0] = 1.0f; c->xmm[2][1] = c->xmm[2][2] = c->xmm[2][3] = 0.0f;
            } else {
                for (uint32_t i = 0; i < 4u; ++i) { VW(0x3Cu + 4u * i, L[i]); AW(0x20u - 4u * i, sn_u(q[i])); }
                edx = L[3];
                goto placed;
            }
        } else {
            for (uint32_t i = 0; i < 4u; ++i) AW(0x20u - 4u * i, sn_u(q[i]));
            edx = sn_u(q[3]);
        }
    placed:
        f |= 0xC00u;
        VW(0x28u, f);
    }
    if (!play) { ++dpl_sndnat_n[1]; c->r[2] = edx; return 1; }
    ++dpl_sndnat_n[0];
    if (f & 0x10u) {
        const uint32_t b0 = X_M32(buf), px = VR(0x3C), py = VR(0x40), pz = VR(0x44);
        SW(4u, 1u); SW(8u, pz); SW(0xCu, py); SW(0x10u, px); SW(0x14u, 0x1D2544u); SW(0x18u, a);
        SW(0x1Cu, 1u); SW(0x20u, pz); SW(0x24u, py); SW(0x28u, px); SW(0x2Cu, b0); SW(0x30u, 0x1CF70Bu);
        c->r[4] = S - 0x30u;
        XV_HLE_CALL(0x2AA169u, xv_hle_IDirectSoundBuffer_SetPosition);
        const uint32_t vx = VR(0x4C), vy = VR(0x50), vz = VR(0x54), b1 = X_M32(buf);
        SW(8u, vz); SW(0xCu, vy); SW(0x10u, vx); SW(0x14u, 0x1D255Au);       /* (the other words are the same as above) */
        SW(0x1Cu, 1u); SW(0x20u, vz); SW(0x24u, vy); SW(0x28u, vx); SW(0x2Cu, b1); SW(0x30u, 0x1CF72Bu);
        edx = vx;
        c->r[4] = S - 0x30u;
        XV_HLE_CALL(0x2AA19Eu, xv_hle_IDirectSoundBuffer_SetVelocity);
    }
    if (f & 0x400u) {
        const float m = X_MF32(o + 0x20324u);                                /* 0x1D0070: the group volume by the voice's kind */
        double g;
        edx = o;
        switch (f & 7u) {
        case 1u: g = (double)X_MF32(o + 0x20318u) * (double)X_MF32(o + 0x20300u) * (double)m; break;
        case 2u: g = (double)m * (double)X_MF32(o + 0x2031Cu); break;
        case 4u: g = (double)X_MF32(o + 0x20320u) * (double)X_MF32(o + 0x20300u) * (double)m; break;
        default: g = (double)m; break;
        }
        float s = (float)(g * (double)VF(0x30));                             /* 0x1CF630: the level in 1/100 dB */
        if (0.0f > s) s = 0.0f; else if (s > 1.0f) s = 1.0f;
        uint32_t db;
        if (!(s >= 0x1.4f8b58p-17f)) db = 0xFFFFD8F0u;
        else {
            const uint32_t key = ~sn_u(s);
            if (SN_MUT(1) ? !sn_vol[slot].nkey : sn_vol[slot].nkey != key) {
                double x = (double)s * (double)0x1.ffad6cp-1f + (double)0x1.4a4d2cp-11f;
                x = 0.301029995663981195214 * log2(x);
                sn_vol[slot].nkey = key; sn_vol[slot].x = x * 2000.0; ++dpl_sndnat_n[3];
            }
            SW(0x10u, 0x1CF671u);
            db = sn_ftol(c, DPL_BASES, S - 0x10u, S - 0xCu, sn_vol[slot].x, &edx);
        }
        const uint32_t b1 = X_M32(buf);
        SW(4u, db); SW(8u, 0x1D257Eu); SW(0xCu, a); SW(0x10u, db); SW(0x14u, b1); SW(0x18u, 0x1CF75Fu);
        c->r[4] = S - 0x18u;
        XV_HLE_CALL(0x2A9819u, xv_hle_IDirectSoundBuffer_SetVolume);
        f &= 0xFFFFFBFFu;
        VW(0x28u, f);
    }
    if (f & 0x800u) {
        const double hz = (double)VR(0x24) * (double)X_MF32(o + 0x2032Cu) * (double)VF(0x2C);
        SW(4u, 0x1D25AEu);
        const uint32_t n = sn_ftol(c, DPL_BASES, S - 4u, a, hz, &edx), b1 = X_M32(buf);
        if ((int32_t)n < 0xBC) {
            edx = buf;
            SW(4u, 0xFFFFD8F0u); SW(8u, b1); SW(0xCu, 0x1D25C5u);
            c->r[4] = S - 0xCu;
            XV_HLE_CALL(0x2A9819u, xv_hle_IDirectSoundBuffer_SetVolume);
        } else {
            SW(4u, n); SW(8u, 0x1D25D0u); SW(0xCu, a); SW(0x10u, n); SW(0x14u, b1); SW(0x18u, 0x1CF73Fu);
            c->r[4] = S - 0x18u;
            XV_HLE_CALL(0x2AA0C9u, xv_hle_IDirectSoundBuffer_SetFrequency);
        }
        f &= 0xFFFFF7FFu;
        VW(0x28u, f);
    }
    c->r[2] = edx;
    if (f & 0x2000u) return 1;                                               /* (bits 100h and not 40h are given) */
    c->r[2] = a - 0x10u;
    SW(4u, a - 0x10u); SW(8u, X_M32(buf)); SW(0xCu, 0x1D2651u);
    c->r[4] = S - 0xCu;
    XV_HLE_CALL(0x2A9909u, xv_hle_IDirectSoundBuffer_GetStatus);
    if (c->r[0] == 0u && !(DPL_SM8(a - 0x10u) & 1u)) {                       /* it has played to its end: the typed stop, as the game calls it */
        SW(4u, 0x1D267Eu);
        c->r[1] = v; c->r[3] = E - 4u; c->r[4] = S - 4u; c->r[5] = a; c->r[6] = v;
        c->r[7] = (f & 0x10u) ? v + 0x3Cu : edi;
        SN_OWN(0x1CFEA0u, xv_hle_DplSnd1CFEA0);
    }
    return 1;
}
/* at the loop's head (as dpl_snd_skip): fa = this voice's flag word, left = voices to go (1..150), e = the pass's entry esp. Returns how many
 * voices are done, at most left - 1; one with flag bit 2 after its update sets [ebp - 1], as the loop does after its call */
uint32_t dpl_sndnat_run(xctx *restrict c, uint32_t fa, uint32_t left, uint32_t e)
{
    DPL_LOCAL_BASES(c);
    uint32_t n = 0, any = 0;
    if ((c->fcw & 0xC20u) != 0x20u || left > 150u) return 0;                 /* round to nearest, the precision exception masked: the game's state */
    for (; n + 1u < left; ++n, fa += 0x68u) {
        uint32_t f = X_M32(fa);
        if ((f & 0x140u) == 0x100u) {
            if (!sn_voice(c, DPL_BASES, fa, f, e - 0x30u, left - 1u - n, fa)) { ++dpl_sndnat_n[2]; break; }
            f = X_M32(fa);
        }
        any |= f;
    }
    if ((any & 2u) && !SN_MUT(4)) DPL_SW32(e - 8u) = (DPL_SM32(e - 8u) & 0x00FFFFFFu) | 0x01000000u;
    return n;
}
#if defined(XH_HARNESS)
/* (the tests) one voice as a replacement of 0x1D2060: 1 = done here */
int xh_sndnat_voice(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4], v = c->r[1], f = X_M32(v + 0x28u), a = (E - 12u) & ~15u, r3 = c->r[3], r5 = c->r[5], r6 = c->r[6], r7 = c->r[7];
    if ((f & 0x140u) != 0x100u || (c->fcw & 0xC20u) != 0x20u || !sn_voice(c, DPL_BASES, v + 0x28u, f, E, 0u, r7)) return 0;
    c->r[3] = r3; c->r[5] = r5; c->r[6] = r6; c->r[7] = r7; c->r[4] = E + 4u;
    DPL_SW32(a - 0x50u) = r7; DPL_SW32(a - 0x4Cu) = r6; DPL_SW32(a) = r5; DPL_SW32(a + 4u) = DPL_SM32(E); DPL_SW32(E - 4u) = r3;
    return 1;
}
#endif
