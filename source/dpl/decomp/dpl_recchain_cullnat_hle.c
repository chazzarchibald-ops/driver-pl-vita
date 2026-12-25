/* CULL ALL NATIVE (recchain RC-24, 2026-12-22, ADD96 BA336 row 2a). The per-object cull of a render view, 0x251760
 * (xv_hle_DplCull, dpl_cull_hle.c), by hand in one piece on core 0: the 8 corners through the instance matrix
 * (0x276DB1), the frustum / room / occluder tests (0x1E0F20 / 0x1E0B20 / 0x1E0CC0, with D3DXVec4Transform 0x2A6020)
 * and the shadow volume (0x2508D0 with its leaves 0x250380 / 0x2503F0 / 0x2503C0), with no emulated frames and no
 * guest calls.
 * `int dpl_cullnat_native = 0;` (menu CULL ALL NATIVE): 1 = xv_hle_DplCull calls dpl_cullnat_251760 first.
 * Two steps: guest objects -> plain floats (the model's 8 corners, the instance matrix, the view's planes) and plain
 * floats -> the answer (cu_* below take plain pointers, except the tests that walk the view's plane lists).
 * Exact: the same result in eax, ebx / ebp / esi / edi kept, the same guest words outside the dead stack (it writes
 * none: the original's stores are all to its frames and the arguments' slots). SSE steps in float in the original's
 * operand order, the x87 sums of D3DXVec4Transform in double as dpl_d3dx87_hle.c (or its NEON mode, the same
 * DPL_D3DX switch), the x87 steps of 0x2508D0 in double rounded where it stores (= float: one add of two floats).
 * NOT written (ruling BA324): the frames of 0x251760 and its callees, the third argument slot (0x2508D0 stores its
 * sum there), eax..edx's dead values, xmm, x87.
 * The draw-distance option (dpl_cull_max_dist) as dpl_cull_dist.h computes it, on the plain corners. */
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(XH_HARNESS)
int dpl_cullnat_native = 0;
#else
int dpl_cullnat_native = 1;   /* R475: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_cullnat_n[4];         /* with the switch on: calls; drawn; shadow volumes; culled by the draw distance */
extern float dpl_cull_max_dist;    /* dpl_cull_hle.c */
#if defined(XH_HARNESS)
int xh_cull_mut;                   /* (the tests' planted faults) */
#define CU_MUT(n) (xh_cull_mut == (n))
#else
#define CU_MUT(n) 0
#endif
#define CU_AI static inline __attribute__((always_inline))
typedef uint32_t cu_u __attribute__((may_alias));

/* D3DXVec4Transform's mode as dpl_d3dx87_hle.c reads it: DPL_D3DX unset or 0, the x87-exact sums; else NEON */
static int cu_d3dx_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("DPL_D3DX");
        mode = e ? atoi(e) : 0;
    }
    return mode;
}
/* bytes of floats: one translation in one page, else x_guest_read */
CU_AI void cu_ld(DPL_BASES_PARAMS, float *d, uint32_t a, uint32_t bytes)
{
    DPL_BASES_USED();
    if (__builtin_expect((a & 0xFFFu) <= 0x1000u - bytes, 1)) {
        const cu_u *s = (const cu_u *)X_G(a); cu_u *o = (cu_u *)d;   /* words: no library copy */
        for (uint32_t i = 0; i < bytes / 4u; ++i) o[i] = s[i];
    } else x_guest_read(d, a, bytes);
}
/* 0x276DB1: r = v * M, per lane ((v.x*M0 + v.y*M1) + v.z*M2) + v.w*M3 in float */
CU_AI void cu_xform(float r[4], const float v[4], const float m[16])
{
    for (int k = 0; k < 4; ++k) {
        float s = v[0] * m[k], a = v[1] * m[4 + k], b = v[2] * m[8 + k], d = v[3] * m[12 + k];
        s = s + a; s = s + b; r[k] = s + d;
    }
}
/* 0x2A6020: r = v * M, double sums rounded once (exact), or NEON in float */
CU_AI void cu_d3dx(float r[4], const float v[4], const float m[16], int exact)
{
    if (exact) {
        for (int j = 0; j < 4; ++j) {
            double s = (double)v[0] * (double)m[j];
            s = s + (double)v[1] * (double)m[4 + j];
            s = s + (double)v[2] * (double)m[8 + j];
            s = s + (double)v[3] * (double)m[12 + j];
            r[j] = (float)s;
        }
    } else {
#if defined(__ARM_NEON)
        float32x4_t acc = vmulq_n_f32(vld1q_f32(m), v[0]);
        acc = vmlaq_n_f32(acc, vld1q_f32(m + 4), v[1]);
        acc = vmlaq_n_f32(acc, vld1q_f32(m + 8), v[2]);
        acc = vmlaq_n_f32(acc, vld1q_f32(m + 12), v[3]);
        vst1q_f32(r, acc);
#else
        for (int j = 0; j < 4; ++j) r[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
#endif
    }
}
CU_AI unsigned cu_code(const float q[4])
{
    return (unsigned)((q[0] < 0.0f) | (q[1] < 0.0f) << 1 | (q[2] < 0.0f) << 2 | (q[3] < 0.0f) << 3);
}

/* 0x1E0F20: is any corner possibly visible (V = the visibility object) */
static int cu_frustum(DPL_BASES_PARAMS, uint32_t V, const float C[8][4], int exact)
{
    DPL_BASES_USED();
    if (!X_M8(V + 0x12D4u)) return 0;
    float M[16], q[4];
    cu_ld(DPL_BASES, M, V, 64u);
    const float px = X_MF32(V + 0x80u), py = X_MF32(V + 0x84u), pz = X_MF32(V + 0x88u), pw = X_MF32(V + 0x8Cu);
    float dot, term;
    cu_d3dx(q, C[0], M, exact);
    unsigned all = cu_code(q);
    dot = py * C[0][1]; term = pz * C[0][2]; dot = dot + term;
    term = pw * C[0][3]; dot = dot + term;
    term = px * C[0][0]; dot = dot + term;
    if (dot < 0.0f) all |= 0x10u;
    for (uint32_t k = 1; all && k < 8u; ++k) {
        cu_d3dx(q, C[k], M, exact);
        unsigned code = cu_code(q);
        dot = py * C[k][1]; term = pz * C[k][2]; dot = dot + term;
        term = px * C[k][0]; dot = dot + term;
        term = pw * C[k][3]; dot = dot + term;
        if (dot < 0.0f) code |= 0x10u;
        all &= code;
    }
    return all == 0 && !CU_MUT(1);
}
/* 0x1E0B20: is the box outside every room plane set (1: culled) */
static int cu_room(DPL_BASES_PARAMS, uint32_t V, const float C[8][4], uint32_t mask, int exact)
{
    DPL_BASES_USED();
    if (X_M32(V + 0x135Cu) & mask) return 0;
    if (!X_IMG8(0x00310CBEu)) return 0;
    if ((int32_t)X_M32(V + 0x1358u) <= 0) return 1;
    unsigned all = 0xFFu;
    uint32_t i = 0, n;
    do {
        const uint32_t e = V + 0x1360u + 0xA0u * i;
        if (X_M32(e + 0x98u) & mask) {
            float M[16], q[4];
            cu_ld(DPL_BASES, M, e, 64u);
            const float px = X_MF32(e + 0x80u), py = X_MF32(e + 0x84u), pz = X_MF32(e + 0x88u), pw = X_MF32(e + 0x8Cu);
            for (uint32_t k = 0; k < 8u; ++k) {
                cu_d3dx(q, C[k], M, exact);
                unsigned code = cu_code(q);
                float dot = py * C[k][1], term = pz * C[k][2]; dot = dot + term;
                term = pw * C[k][3]; dot = dot + term;
                term = px * C[k][0]; dot = dot + term;
                if (dot < 0.0f) code |= 0x10u;
                all &= code;
                if (!all) return CU_MUT(2);
            }
        }
        n = X_M32(V + 0x1358u);
        ++i;
    } while ((int32_t)i < (int32_t)n);
    return 1;
}
/* 0x1E0CC0: is the box inside one of the view's occluders (1: hidden) */
static int cu_occluded(DPL_BASES_PARAMS, uint32_t V, const float C[8][4], int exact)
{
    DPL_BASES_USED();
    const int32_t n = (int32_t)X_M32(V + 0x12D0u);
    for (uint32_t i = X_M8(V + 0x12D4u) ? 1u : 0u; (int32_t)i < n; ++i) {
        const uint32_t e = V + 0xA0u * i;
        if (!X_M8(e + 0x90u)) continue;
        float M[16], q[4];
        cu_ld(DPL_BASES, M, e, 64u);
        const float px = X_MF32(e + 0x80u), py = X_MF32(e + 0x84u), pz = X_MF32(e + 0x88u), pw = X_MF32(e + 0x8Cu);
        cu_d3dx(q, C[0], M, exact);
        unsigned code = cu_code(q);
        float dot = py * C[0][1], term = pw * C[0][3]; dot = dot + term;
        term = px * C[0][0]; dot = dot + term;
        term = pz * C[0][2]; dot = dot + term;
        if (dot < 0.0f) code |= 0x10u;
        for (uint32_t k = 1; !code && k < 8u; ++k) {
            cu_d3dx(q, C[k], M, exact);
            code = cu_code(q);
            dot = py * C[k][1]; term = pz * C[k][2]; dot = dot + term;
            term = pw * C[k][3]; dot = dot + term;
            term = px * C[k][0]; dot = dot + term;
            if (dot < 0.0f) code |= 0x10u;
            if (!code && k == 7u) return !CU_MUT(3);
        }
    }
    return 0;
}
/* 0x250380: the dot of a and b as its SSE sum leaves it: p = a * b lanewise, ((p0 + p3) + p2) + p1 */
CU_AI float cu_dot(const float a[4], const float b[4])
{
    const float p0 = a[0] * b[0], p1 = a[1] * b[1], p2 = a[2] * b[2], p3 = a[3] * b[3];
    float s = p0 + p3; s = s + p2; return s + p1;
}
/* maxps / minps dst, src: dst > src ? dst : src (NaN or equal: src) */
CU_AI float cu_max(float d, float s) { return d > s ? d : s; }
CU_AI float cu_min(float d, float s) { return d < s ? d : s; }
/* 0x2508D0(C, L, h) on C in place: the box's silhouette pushed along L. k1 = the image's word at 0x2FCB3C. */
static void cu_shadow(float C[8][4], const float L[4], float h, float k1)
{
    float d[8];
    d[0] = cu_dot(C[0], L);
    float dmax = d[0];
    uint32_t im = 0;
    for (uint32_t i = 1; i < 8u; ++i) {
        d[i] = cu_dot(C[i], L);
        if (d[i] > dmax) { dmax = d[i]; im = i; }
    }
    const float neg = 0.0f - dmax, inv = k1 / L[1];
    float mx[4], mn[4];
    {
        const uint32_t j = im ^ 1u;
        const float t = dmax - d[j];
        for (int l = 0; l < 4; ++l) { float m = L[l] * t; mx[l] = mn[l] = C[j][l] + m; }
    }
    for (uint32_t e = 2; e < 7u; ++e) {
        const uint32_t j = e ^ im;
        const float t = dmax - d[j];
        float Q[4];
        for (int l = 0; l < 4; ++l) { float m = L[l] * t; Q[l] = m + C[j][l]; }
        for (int l = 0; l < 4; ++l) mx[l] = cu_max(mx[l], Q[l]);
        for (int l = 0; l < 4; ++l) mn[l] = cu_min(mn[l], Q[l]);
    }
    float g[4];
    {
        const uint32_t a = im, b = im ^ 7u;
        for (int l = 0; l < 4; ++l) g[l] = C[a][l] - C[b][l];
    }
    const float h2 = CU_MUT(4) ? h : cu_dot(g, L) + h;
    /* the 4 top corners: (mx.x, mx.y, mx.z, mx.w), (mx.x, mx.y, mn.z, mx.w), mn, (mn.x, mx.y, mx.z, mx.w) */
    const float P[4][4] = { { mx[0], mx[1], mx[2], mx[3] }, { mx[0], mx[1], mn[2], mx[3] },
                            { mn[0], mn[1], mn[2], mn[3] }, { mn[0], mx[1], mx[2], mx[3] } };
    for (int k = 0; k < 4; ++k) {
        const float kk = cu_dot(P[k], L) + neg;
        float t = inv * kk;
        const float y = P[k][1] - t;
        C[k][0] = P[k][0]; C[k][1] = y; C[k][2] = P[k][2]; C[k][3] = P[k][3];
        float m0 = L[0] * h2, m1 = L[1] * h2, m2 = L[2] * h2, m3 = L[3] * h2;
        C[k + 4][0] = P[k][0] - m0; C[k + 4][1] = y - m1; C[k + 4][2] = P[k][2] - m2; C[k + 4][3] = P[k][3] - m3;
    }
}
/* dpl_cull_dist.h's test on the plain corners (0: kept) */
static int cu_far(DPL_BASES_PARAMS, uint32_t view, const float C[8][4])
{
    DPL_BASES_USED();
    const float D = dpl_cull_max_dist;
    if (!(D > 0.0f)) return 0;
    const float ax = C[7][0] - C[0][0], ay = C[7][1] - C[0][1], az = C[7][2] - C[0][2];
    const float bx = C[6][0] - C[1][0], by = C[6][1] - C[1][1], bz = C[6][2] - C[1][2];
    const float da = ax * ax + ay * ay + az * az, db = bx * bx + by * by + bz * bz;
    const float r = 0.5f * sqrtf(da > db ? da : db);
    const float cx = X_MF32(view + 0x210u) - 0.5f * (C[0][0] + C[7][0]), cy = X_MF32(view + 0x214u) - 0.5f * (C[0][1] + C[7][1]);
    const float cz = X_MF32(view + 0x218u) - 0.5f * (C[0][2] + C[7][2]);
    const float R = D + r;
    return cx * cx + cy * cy + cz * cz > R * R;
}

/* (the game's instructions are left out here)
 * Always handles the call: returns 1. */
int dpl_cullnat_251760(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4], view = c->r[1], model = DPL_SM32(E + 4u);
    uint32_t ret = 0xFFFFFFFFu;
    ++dpl_cullnat_n[0];
    if (!model) goto out;
    {
        uint32_t V = X_M32(view + 0x5Cu);
        if (!V) { ret = 0; goto out; }
        const uint32_t inst = DPL_SM32(E + 8u);
        float M[16], B[8][4], C[8][4];
        cu_ld(DPL_BASES, M, inst, 64u);
        cu_ld(DPL_BASES, &B[0][0], model + 0x24u, 128u);
        for (int k = 0; k < 8; ++k) cu_xform(C[k], B[k], M);
        if (CU_MUT(5)) C[3][1] = -C[3][1];
        if (cu_far(DPL_BASES, view, C)) { ++dpl_cullnat_n[3]; goto out; }
        const int exact = !cu_d3dx_mode();
        const uint32_t mask = X_M32(inst + 0x58u);
        uint8_t rooms = X_IMG8(0x00312938u);
        if (cu_frustum(DPL_BASES, V, C, exact)) {
            if (!rooms) { ret = 0; goto out; }
            if (!cu_room(DPL_BASES, V, C, mask, exact) && !cu_occluded(DPL_BASES, V, C, exact)) { ret = 0; goto out; }
        }
        if (!DPL_SM8(E + 0x0Cu)) goto out;
        ++dpl_cullnat_n[2];
        float L[4], k1;
        for (int l = 0; l < 4; ++l) L[l] = 0.0f - X_MF32(view + 0x280u + 4u * (uint32_t)l);
        { uint32_t u = X_IMG32(0x002FCB3Cu); memcpy(&k1, &u, 4); }
        cu_shadow(C, L, 25.0f, k1);
        V = X_M32(view + 0x5Cu);
        rooms = X_IMG8(0x00312938u);
        if (cu_frustum(DPL_BASES, V, C, exact)) {
            if (!rooms) { ret = 0; goto out; }
            if (!cu_occluded(DPL_BASES, V, C, exact)) { ret = 0; goto out; }
        }
    }
out:
    if (!ret) ++dpl_cullnat_n[1];
    c->r[0] = ret;
    c->r[4] = E + 16u;
    return 1;
}
