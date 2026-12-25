/* dpl_m6_occ_hle.c - OCCLUSION SHAPES NATIVE (M6, 2026-12-22; ADD96 BA371): 0x1E1970 with 0x1E17C0, 0x1E00D0, 0x553D0 and its 0x2A6020 calls, by hand.
 *
 * What it does. The view keeps up to 20 occluders (this + i * A0h): +0 four planes as a 4x4 matrix, +40h the shape's four corners, +80h its own plane, +90h
 * in use. Slot 0 is the view itself when +12D4h is set. +12C0h the camera, +12D0h slots used, +12D8h the smallest size worth keeping, +12DCh the free slots'
 * numbers, +1354h how many. Each call offers one shape (four corners by value):
 *   1. outside one plane of the view with all four corners, or too small on screen: dropped (four calls in five);
 *   2. against every occluder: hidden behind it: dropped; half behind it: cut at its edge;
 *   3. stored with its five planes, turned to face away from the camera;
 *   4. every other occluder against the new one: hidden: its slot is freed; half hidden: cut, its planes made again.
 * Where the time went: the original finds all 20 distances of 1 and 2 before it looks at any; here only those that can still change the answer.
 *
 * int dpl_occ_nat: on = this, off (0, the default) = the typed row's body. dpl_occ_n: 0 calls, 1 list full, 2 outside the view, 3 too small, 4 hidden,
 * 5 stored, 6 given back, 7 cuts.
 * EXACT in guest memory but for the dead stack (its frames, its callees' and its own argument words, which the original overwrites when it cuts or turns the
 * shape). eax, ecx, edx, xmm0-7 and the flags are left as they were; ebx, esi, edi, ebp, esp exact. The float forms are the original's: x87 values are
 * doubles rounded at the store, SSE ones floats, in its order; compares keep its answers for NaN.
 * GIVEN BACK (0, nothing written): an object that is not one run of host memory; slot counts or free numbers out of range; DPL_D3DX's NEON transforms.
 * No pause in here: the longest call is a few microseconds. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_m6_occ.h"

#if defined(XH_HARNESS)
int dpl_occ_nat = 0;
#else
int dpl_occ_nat = 1;   /* R479: on by default on the Vita (= the menu row's default); the PC tests start at 0 */
#endif
uint32_t dpl_occ_n[8];
#if defined(XH_HARNESS) && !defined(OC_SLIP)
int dpl_occ_slip = 0;       /* the harness's planted faults (tests/t_lod_occnat.c, XH_OC_SLIP=n); defined here: area m6 links this file without that test */
#define OC_SLIP dpl_occ_slip
#endif
#ifndef OC_SLIP
#define OC_SLIP 0
#endif

typedef float __attribute__((may_alias)) f32a;
typedef uint32_t __attribute__((may_alias)) u32a;
enum { SLOT = 0xA0, CAM = 0x12C0, USED = 0x12D0, VIEW0 = 0x12D4, SMALL = 0x12D8, FREE = 0x12DC, NFREE = 0x1354, OBJ = 0x1358, ONE = 0x2FCB3C, TINY = 0x2FCC18, CUTS = 0x310CBC };
#define OC_INLINE static inline __attribute__((always_inline))
#define OC_STORED(h, a, n) do { for (uint32_t q_ = 0; q_ < (n); q_ += 4u) DPL_STAMP((const uint8_t *)(h) + q_, (a) + q_); } while (0)   /* (nothing in a release build) */

static int oc_neon_transforms(void)              /* dpl_d3dx87_hle.c's d3dx_mode */
{
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("DPL_D3DX"); mode = e ? atoi(e) : 0; }
    return mode;
}

static inline float oc_f32(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
/* component j of p * M as 0x2A6020 leaves it */
OC_INLINE float oc_tr(const f32a *p, const f32a *m, unsigned j)
{
    if (OC_SLIP == 9) return ((p[0] * m[j] + p[1] * m[4u + j]) + p[2] * m[8u + j]) + p[3] * m[12u + j];
    double s = (double)p[0] * (double)m[j];
    s = s + (double)p[1] * (double)m[4u + j];
    s = s + (double)p[2] * (double)m[8u + j];
    s = s + (double)p[3] * (double)m[12u + j];
    return (float)s;
}
/* behind the slot's own plane: the view and the new shape sum y z w x, the others x z y w (nv) */
OC_INLINE float oc_pl(const f32a *p, const f32a *m, int nv)
{
    if (OC_SLIP == 3 ? !nv : nv) return ((p[0] * m[0x20] + p[2] * m[0x22]) + p[1] * m[0x21]) + p[3] * m[0x23];
    return ((p[1] * m[0x21] + p[2] * m[0x22]) + p[3] * m[0x23]) + p[0] * m[0x20];
}
/* outside any of the five planes? */
static __attribute__((noinline)) int oc_out(const f32a *p, const f32a *m, int nv)
{
    if (oc_pl(p, m, nv) < 0.0f) return 1;
    for (unsigned j = 0; j < 4u; ++j) if (oc_tr(p, m, j) < 0.0f) return 1;
    return 0;
}

/* 0x1E00D0: a and b moved along dir to the slot's nearest edge (planes 0, 1 and its own), never backwards */
static __attribute__((noinline)) void oc_cut(f32a *a, f32a *b, const float *dir, const f32a *m, float one)
{
    float ta = 0.0f, tb = 0.0f, d;
    d = 0.0f - oc_tr(dir, m, 0);
    if (!(d == 0.0f)) { const float q = one / d; ta = q * oc_tr(a, m, 0); tb = q * oc_tr(b, m, 0); }
    d = 0.0f - oc_tr(dir, m, 1);
    if (!(d == 0.0f)) {
        const float q = one / d, x = q * oc_tr(a, m, 1), y = q * oc_tr(b, m, 1);
        if (x > 0.0f && !(x > ta)) ta = x;
        if (y > 0.0f && !(y > tb)) tb = y;
    }
    d = 0.0f - (((dir[1] * m[0x21] + dir[2] * m[0x22]) + dir[3] * m[0x23]) + dir[0] * m[0x20]);
    if (!(d == 0.0f)) {
        const float q = one / d;
        const float x = (((a[3] * m[0x23] + a[2] * m[0x22]) + a[1] * m[0x21]) + a[0] * m[0x20]) * q;
        const float y = (((b[3] * m[0x23] + b[2] * m[0x22]) + b[1] * m[0x21]) + b[0] * m[0x20]) * q;
        if (x > 0.0f && !(x > ta)) ta = x;
        if (y > 0.0f && !(y > tb)) tb = y;
    }
    if (0.0f > ta) ta = 0.0f;
    if (0.0f > tb) tb = 0.0f;
    if (OC_SLIP == 5) tb = ta;
    for (unsigned i = 0; i < 4u; ++i) { a[i] = a[i] + dir[i] * ta; b[i] = b[i] + dir[i] * tb; }
    ++dpl_occ_n[7];
}
/* four corners against one occluder: 0 apart, 1 hidden, 2 cut */
static int oc_against(f32a *q, const f32a *m, int nv, int cuts, float one)
{
    const int side = oc_out(q, m, nv) || oc_out(q + 12, m, nv);
    if (!cuts && side) return 0;
    const int other = oc_out(q + 4, m, nv) || oc_out(q + 8, m, nv);
    if (!cuts) return other ? 0 : 1;
    if (side && other) return 0;
    if (!side && !other) return 1;
    float dir[4];
    if (side) { for (unsigned i = 0; i < 4u; ++i) dir[i] = q[4u + i] - q[i]; oc_cut(q + 4, q + 8, dir, m, one); }
    else { for (unsigned i = 0; i < 4u; ++i) dir[i] = q[i] - q[4u + i]; oc_cut(q, q + 12, dir, m, one); }
    return 2;
}

/* 0x553D0 */
OC_INLINE void oc_cross(float *n, const float *a, const float *b)
{
    n[0] = b[2] * a[1] - b[1] * a[2];
    n[1] = a[2] * b[0] - b[2] * a[0];
    n[2] = b[1] * a[0] - a[1] * b[0];
}
/* 0x1E17C0: the plane through a, b, c, written as column k of the matrix at m (step 4) or as a row (step 1) */
static __attribute__((noinline)) void oc_plane(f32a *m, unsigned step, const f32a *a, const f32a *b, const f32a *cc, float one, float tiny)
{
    float n[3], u[3], v[3];
    for (unsigned i = 0; i < 3u; ++i) { u[i] = b[i] - a[i]; v[i] = cc[i] - a[i]; }
    oc_cross(n, u, v);
    const float s = (n[2] * n[2] + n[1] * n[1]) + n[0] * n[0];
    if (s > tiny) {
        const double q = OC_SLIP == 6 ? (double)(one / sqrtf(s)) : (double)one / sqrt((double)s);
        for (unsigned i = 0; i < 3u; ++i) n[i] = (float)((double)n[i] * q);
    }
    const float w = 0.0f - ((n[2] * a[2] + n[1] * a[1]) + n[0] * a[0]);
    m[0] = n[0]; m[step] = n[1]; m[2u * step] = n[2]; m[3u * step] = w;
}
static void oc_planes(f32a *m, const f32a *q, const f32a *cam, float one, float tiny)
{
    oc_plane(m + 0x20, 1, q, q + 4, q + 8, one, tiny);
    oc_plane(m, 4, q, cam, q + 12, one, tiny);
    oc_plane(m + 1, 4, cam, q + 4, q + 8, one, tiny);
    oc_plane(m + 2, 4, q, q + 4, cam, one, tiny);
    oc_plane(m + 3, 4, cam, q + 8, q + 12, one, tiny);
}

/* 1 / length and the offset of a corner from the camera */
OC_INLINE double oc_len(float *d, const f32a *p, const f32a *cam)
{
    for (unsigned i = 0; i < 3u; ++i) d[i] = p[i] - cam[i];
    return sqrt(((double)d[2] * (double)d[2] + (double)d[1] * (double)d[1]) + (double)d[0] * (double)d[0]);
}
OC_INLINE float oc_absdot(const float *a, const float *b)
{
    const float d = (a[2] * b[2] + a[1] * b[1]) + a[0] * b[0];
    return d > 0.0f ? d : 0.0f - d;
}

 
int dpl_occ_row(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t self = c->r[1], e = c->r[4];
    uint8_t *const o = dpl_view_map_t(DPL_XPT(c), self, OBJ).h;
    if (__builtin_expect(!o || (self & 3u) || oc_neon_transforms(), 0)) { ++dpl_occ_n[6]; return 0; }
    const int32_t used = *(const int32_t __attribute__((may_alias)) *)(o + USED);
    if (__builtin_expect(used < 0, 0)) { ++dpl_occ_n[6]; return 0; }
    f32a P[16];
    const f32a *const cam = (const f32a *)(o + CAM);
    const uint32_t view = o[VIEW0] != 0;
    if (used >= 20) { ++dpl_occ_n[1]; goto done; }
    for (uint32_t i = 0; i < 16u; ++i) ((u32a *)P)[i] = DPL_SM32(e + 4u + 4u * i);
    const float one = oc_f32(X_IMG32(ONE));

    if (view) {
        const f32a *const m = (const f32a *)o;
        uint32_t all = 0x1Fu;                                     /* the planes that every corner so far is outside of */
        for (uint32_t k = 0; k < (OC_SLIP == 1 ? 12u : 16u) && all; k += 4u) {
            const f32a *const p = P + k; uint32_t t = 0;
            for (unsigned j = 0; j < 4u; ++j) if ((all & (1u << j)) && oc_tr(p, m, j) < 0.0f) t |= 1u << j;
            if ((all & 0x10u) && oc_pl(p, m, 0) < 0.0f) t |= 0x10u;
            all = t;
        }
        if (all) { ++dpl_occ_n[2]; goto done; }

        float d0[3], d1[3], d3[3];                                /* how much of the view's width and height it covers, about */
        const float i0 = (float)((double)one / oc_len(d0, P, cam));
        const float i1 = (float)((double)one / oc_len(d1, P + 4, cam));
        const float i3 = (float)((double)one / oc_len(d3, P + 12, cam));
        const float a1 = one - (oc_absdot(d1, d0) * i1) * i0, a3 = one - (oc_absdot(d3, d0) * i3) * i0;
        if (*(const f32a *)(o + SMALL) > (OC_SLIP == 2 ? a3 : a3 * a1)) { ++dpl_occ_n[3]; goto done; }
    }

    const int cuts = X_IMG8(CUTS) != 0;
    uint32_t live = 0;
    for (uint32_t i = view; i < (uint32_t)used; ++i) {
        const uint8_t *const s = o + i * SLOT;
        if (!s[0x90]) continue;
        ++live;
        if (oc_against(P, (const f32a *)s, 1, cuts, one) == 1) { ++dpl_occ_n[4]; goto done; }
    }

    {                                                             /* the side that faces the camera */
        float u[3], v[3], n[3], w[4];
        for (unsigned i = 0; i < 3u; ++i) { u[i] = P[4u + i] - P[i]; v[i] = P[8u + i] - P[i]; }
        oc_cross(n, u, v);
        for (unsigned i = 0; i < 4u; ++i) w[i] = cam[i] - P[i];
        if (((w[0] * n[0] + w[3] * 0.0f) + w[2] * n[2]) + w[1] * n[1] > 0.0f && OC_SLIP != 4)
            for (unsigned i = 0; i < 4u; ++i) { float t = P[i]; P[i] = P[12u + i]; P[12u + i] = t; t = P[4u + i]; P[4u + i] = P[8u + i]; P[8u + i] = t; }
    }

    int32_t *const nfree = (int32_t __attribute__((may_alias)) *)(o + NFREE);
    u32a *const freed = (u32a *)(o + FREE);
    if (__builtin_expect(*nfree < 0 || *nfree > 29 || *nfree + (int32_t)live > 30, 0)) { ++dpl_occ_n[6]; return 0; }
    uint32_t k = (uint32_t)used, last = (uint32_t)used;
    if (*nfree > 0) { k = freed[*nfree - 1]; if (__builtin_expect(k >= 20u, 0)) { ++dpl_occ_n[6]; return 0; } --*nfree; OC_STORED(nfree, self + NFREE, 4); }
    else { *(u32a *)(o + USED) = ++last; OC_STORED(o + USED, self + USED, 4); }
    const float tiny = oc_f32(X_IMG32(TINY));
    f32a *const N = (f32a *)(o + k * SLOT);
    ((uint8_t *)N)[0x90] = 1;
    oc_planes(N, P, cam, one, tiny);
    memcpy(N + 0x10, P, 64);
    OC_STORED(N, self + k * SLOT, 0x94);
    ++dpl_occ_n[5];

    for (uint32_t i = view; i < last; ++i) {                      /* the others against the new one */
        f32a *const s = (f32a *)(o + i * SLOT);
        if (!((const uint8_t *)s)[0x90] || i == k) continue;
        const int r = oc_against(s + 0x10, N, 0, cuts, one);
        if (r == 2) { if (OC_SLIP != 7) oc_planes(s, s + 0x10, cam, one, tiny); OC_STORED(s, self + i * SLOT, 0x94); }
        else if (r == 1) {
            ((uint8_t *)s)[0x90] = 0; OC_STORED(s + 0x24, self + i * SLOT + 0x90u, 4);
            if (OC_SLIP != 8) freed[*nfree] = i;
            ++*nfree; OC_STORED(freed, self + FREE, 0x7C);
        }
    }
done:
    ++dpl_occ_n[0];
    c->r[4] = e + 4u + 0x40u;
    return 1;
}
