/* dpl_solver_hle.c - PH-33: the world step's joint / contact solver by hand (Physics, 2026-12-22; ruling ADD96 BA349).
 *
 * WHAT IT IS. A group is a tree of rigid bodies held by joints. The game solves it with the articulated-body method: 6-vectors
 * ("sv": two 3-vectors) and 6x6 matrices kept as four 3x3 blocks A B C D. The original works on 16-byte rows, returns every
 * product through the stack and copies each matrix two or three times. Here: plain pointers, no copies, one maths kit.
 *
 * EXACT: the same operations on the same operands in the same order (sums of three keep their grouping); no fused multiply-add,
 * scalar only (NEON would flush denormals). NOT kept: the dead stack below the entry, the scratch registers, the X_PREEMPT checks,
 * and the 4th word of a row where the original stores an unset stack word there - PAD writes 0 (BA312 c3).
 * GIVEN BACK (sv_* returns 0, nothing written): a body or group that is not aligned / not in one mapped run, an unknown joint
 * type, more than SV_MAXB bodies. The caller then runs the typed body.
 *
 * Body B: +90h / +150h the two velocity parts, +A0h orientation, +D0h, +E0h, +170h inertia, +1C0h mass, +1D8h -> D.
 * Data D: +A0h joint axis, +C0h parent -> child transform (3x3, offset), +100h child -> parent, +160h the 6x6, +220h force sv,
 *         +240h, +260h joint sv, +280h acceleration sv, +2A0h, +2C0h, +2E0h, +300h, +324h group, +328h index, +32Ch parent, +330h joint type. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_math.h"
#include "dpl_solver.h"

#if defined(XH_HARNESS)
int dpl_solver_native = 0;               /* 0 the typed bodies (default), 1 this file; menu "solvnat" */
#else
int dpl_solver_native = 1;   /* R477: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_solver_n[SV_N_ROOTS];       /* roots run here */
uint32_t dpl_solver_back[SV_N_ROOTS];    /* roots given back to the typed body */
uint32_t dpl_solver_singular;            /* "GAUSSIAN ERROR" passes (the original prints and goes on) */

typedef float __attribute__((may_alias)) sf;
typedef uint32_t __attribute__((may_alias)) su;
#define INL static inline __attribute__((always_inline))
#define SV_MAXB 32u
#if defined(XH_HARNESS)
int (*dpl_solver_check)(xctx *c, int k);
float dpl_solver_pad;                    /* (tests: another value for the unset 4th words) */
#define SV_PAD dpl_solver_pad
#elif !defined(SV_PAD)
#define SV_PAD 0.0f
#endif
#define PAD(p) ((p)[3] = SV_PAD)
#define F_(p, o) ((p)[(o) / 4])
#define U_(p, o) (((const su *)(p))[(o) / 4])

/* ---- guest pointers --------------------------------------------------------------------------------------------------- */
/* n bytes at a: 4-aligned and in one mapped run (each page following the last in the arena) */
static int sv_run(xctx *c, uint32_t a, uint32_t n, int wr)
{
    DPL_LOCAL_BASES(c);
    if (a < 0x1000u || (a & 3u)) return 0;
    for (uint32_t p = a & ~0xFFFu, q = (a + n - 1u) & ~0xFFFu; p != q; p += 0x1000u)
        if ((uint8_t *)X_G(p + 0x1000u) != (uint8_t *)X_G(p) + 0x1000) return 0;
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
    if (wr) (void)X_GWN(a, n);
#else
    (void)wr;
#endif
    return 1;
}
INL sf *sv_p(xctx *c, uint32_t a) { DPL_LOCAL_BASES(c); return (sf *)X_G(a); }
#define B_LEN 0x1DCu
#define D_LEN 0x3A0u
typedef struct { sf *b, *d; } sbody;
INL sf *sv_d(xctx *c, uint32_t b) { return sv_p(c, U_(sv_p(c, b), 0x1D8)); }
INL sbody sv_b(xctx *c, uint32_t b) { sbody s; s.b = sv_p(c, b); s.d = sv_p(c, U_(s.b, 0x1D8)); return s; }
static int sv_ok_body(xctx *c, uint32_t b)
{
    if (!sv_run(c, b, B_LEN, 1)) return 0;
    const uint32_t d = U_(sv_p(c, b), 0x1D8);
    return sv_run(c, d, D_LEN, 1) && U_(sv_p(c, d), 0x330) <= 2u;
}
typedef struct { uint32_t n; const su *body; const sf *q; sf *dq; } sgroup;
/* the whole group, before anything is written */
static int sv_ok_group(xctx *c, uint32_t g, sgroup *G)
{
    if (!sv_run(c, g, 0x2Cu, 0)) return 0;
    const sf *const p = sv_p(c, g);
    const uint32_t n = U_(p, 0);
    if (n - 1u >= SV_MAXB || !sv_run(c, U_(p, 0x28), 4u * n, 0) || !sv_run(c, U_(p, 0x20), 4u * n, 0) || !sv_run(c, U_(p, 0x24), 4u * n, 1)) return 0;
    G->n = n; G->body = (const su *)sv_p(c, U_(p, 0x28)); G->q = sv_p(c, U_(p, 0x20)); G->dq = sv_p(c, U_(p, 0x24));
    for (uint32_t i = 0; i < n; ++i) if (!sv_ok_body(c, G->body[i])) return 0;
    for (uint32_t i = 0; i < n; ++i) {              /* every parent comes before its child in the group: no loops, depth < n */
        const sf *const d = sv_d(c, G->body[i]);
        const uint32_t P = U_(d, 0x32C);
        if (U_(d, 0x324) != g || U_(d, 0x328) >= n) return 0;
        if (P) { uint32_t k = 0; while (k < i && G->body[k] != P) ++k; if (k == i) return 0; }
    }
    return 1;
}

/* ---- the maths kit: rows of 4 floats (the 4th unused); M 3 rows; S = A B C D, 12 rows; sv 2 rows ------------------------ */
/* o = v M, summed as the original: row2 v.z + (row1 v.y + row0 v.x) */
#define VM(o0, o1, o2, x, y, z) \
    o0 = M[8] * (z) + (M[4] * (y) + M[0] * (x)); o1 = M[9] * (z) + (M[5] * (y) + M[1] * (x)); o2 = M[10] * (z) + (M[6] * (y) + M[2] * (x));
INL void v3m(float *o, const sf *M, const sf *v) { const float x = v[0], y = v[1], z = v[2]; float a, b, d; VM(a, b, d, x, y, z) o[0] = a; o[1] = b; o[2] = d; }
/* O = V M (each row of V through M) */
static void mmul(sf *restrict O, const sf *restrict V, const sf *restrict Mp)
{
    const float M[11] = { Mp[0], Mp[1], Mp[2], 0, Mp[4], Mp[5], Mp[6], 0, Mp[8], Mp[9], Mp[10] };
    #pragma GCC unroll 3
    for (int r = 0; r < 12; r += 4) { const float x = V[r], y = V[r + 1], z = V[r + 2]; VM(O[r], O[r + 1], O[r + 2], x, y, z) }
}
INL void cross(float *o, float ax, float ay, float az, float bx, float by, float bz) { o[0] = ay * bz - az * by; o[1] = az * bx - ax * bz; o[2] = ax * by - ay * bx; }
/* K(r): the matrix whose rows give the cross product with an offset */
INL void skew(sf *K, float x, float y, float z)
{
    K[0] = 0.0f; K[1] = z; K[2] = 0.0f - y; K[4] = 0.0f - z; K[5] = 0.0f; K[6] = x; K[8] = y; K[9] = 0.0f - x; K[10] = 0.0f;
}
/* 0x34650: o0 = i0 A + i1 B, o1 = i0 C + i1 D */
static void s6mul(sf *restrict o, const sf *restrict S, const sf *restrict i)
{
    float a[3], b[3];
    v3m(a, S, i); v3m(b, S + 12, i + 4); o[0] = a[0] + b[0]; o[1] = a[1] + b[1]; o[2] = a[2] + b[2];
    v3m(a, S + 24, i); v3m(b, S + 36, i + 4); o[4] = a[0] + b[0]; o[5] = a[1] + b[1]; o[6] = a[2] + b[2];
}
/* 0x347B0: the transposed product: o1 = A i1 + C i0, o0 = B i1 + D i0 */
#define DOTR(r, v) (((r)[1] * (v)[1] + (r)[2] * (v)[2]) + (r)[0] * (v)[0])
static void s6mult(sf *restrict o, const sf *restrict S, const sf *restrict i)
{
    #pragma GCC unroll 3
    for (int k = 0; k < 3; ++k) {
        o[4 + k] = DOTR(S + 4 * k, i + 4) + DOTR(S + 24 + 4 * k, i);
        o[k] = DOTR(S + 12 + 4 * k, i + 4) + DOTR(S + 36 + 4 * k, i);
    }
}
/* the "power" of two svs: x1 . y0 + x0 . y1 */
#define PW(x, y) (DOTR((x) + 4, y) + DOTR(x, (y) + 4))
INL void svadd(sf *o, const sf *a, const sf *b) { o[0] = a[0] + b[0]; o[1] = a[1] + b[1]; o[2] = a[2] + b[2]; o[4] = a[4] + b[4]; o[5] = a[5] + b[5]; o[6] = a[6] + b[6]; }
INL void svscale(sf *o, const sf *a, float s) { o[0] = a[0] * s; o[1] = a[1] * s; o[2] = a[2] * s; o[4] = a[4] * s; o[5] = a[5] * s; o[6] = a[6] * s; }
INL void svpad(sf *o) { PAD(o); PAD(o + 4); }
INL void svzero(sf *o) { memset(o, 0, 32); }
/* 0x35680: an sv into another body's frame: X = 3x3 and an offset */
static void xform(sf *restrict o, const sf *restrict X, const sf *restrict i)
{
    float a[3], b[3], k[3];
    v3m(a, X, i); v3m(b, X, i + 4);
    cross(k, X[12], X[13], X[14], a[0], a[1], a[2]);
    o[0] = a[0]; o[1] = a[1]; o[2] = a[2];
    o[4] = b[0] + k[0]; o[5] = b[1] + k[1]; o[6] = b[2] + k[2];
}
/* 0x35AD0: a vector through a 3x3, summed (y + z) + x */
INL void v3myz(sf *o, const sf *M, float x, float y, float z)
{
    const float a = (M[4] * y + M[8] * z) + M[0] * x, b = (M[5] * y + M[9] * z) + M[1] * x, d = (M[6] * y + M[10] * z) + M[2] * x;
    o[0] = a; o[1] = b; o[2] = d;
}
/* 0x35070 (the outer product of a and b, b's halves swapped) with what its callers do next: O = I + outer * s, or O = I - outer */
INL void outer(sf *restrict O, const sf *restrict a, const sf *restrict b, const sf *restrict I, const int plus, const float s)
{
    #pragma GCC unroll 2
    for (int h = 0; h < 2; ++h) {                 /* a0: the columns of A and B, a1: of C and D */
        const float x = a[4 * h], y = a[4 * h + 1], z = a[4 * h + 2];
        sf *const Oh = O + 24 * h; const sf *const Ih = I + 24 * h;
        #pragma GCC unroll 6
        for (int j = 0; j < 6; ++j) {
            const float t = b[j < 3 ? 4 + j : j - 3];
            if (plus) { Oh[4 * j] = Ih[4 * j] + (t * x) * s; Oh[4 * j + 1] = Ih[4 * j + 1] + (t * y) * s; Oh[4 * j + 2] = Ih[4 * j + 2] + (t * z) * s; }
            else { Oh[4 * j] = Ih[4 * j] - t * x; Oh[4 * j + 1] = Ih[4 * j + 1] - t * y; Oh[4 * j + 2] = Ih[4 * j + 2] - t * z; }
        }
    }
}
static void minus_outer(sf *restrict O, const sf *restrict a, const sf *restrict b, const sf *restrict I) { outer(O, a, b, I, 0, 0.0f); }
/* 0x35E90 + 0x34B10: P += the 6x6 I carried through X (3x3 R, offset r) into the parent's frame. (I's D is not read: it is A turned.) */
static void carry_add(sf *restrict P, const sf *restrict X, const sf *restrict I)
{
    sf RT[12], t[12], a[12], b[12], k[12], kb[12], c0[12], ak[12], kk[12];
    RT[0] = X[0]; RT[1] = X[4]; RT[2] = X[8]; RT[4] = X[1]; RT[5] = X[5]; RT[6] = X[9]; RT[8] = X[2]; RT[9] = X[6]; RT[10] = X[10];
    mmul(t, I, X); mmul(a, RT, t);
    mmul(t, I + 12, X); mmul(b, RT, t);
    mmul(t, I + 24, X); mmul(c0, RT, t);
    skew(k, X[12], X[13], X[14]);
    mmul(kb, k, b);
    mmul(ak, a, k);
    mmul(kk, kb, k);
    #pragma GCC unroll 3
    for (int i = 0; i < 3; ++i) {
        #pragma GCC unroll 3
        for (int j = 0; j < 3; ++j) {
            const float A = a[4 * i + j] - kb[4 * i + j];
            const float C = ((ak[4 * j + i] + ak[4 * i + j]) - kk[4 * i + j]) + c0[4 * i + j];
            P[4 * i + j] = P[4 * i + j] + A;
            P[12 + 4 * i + j] = P[12 + 4 * i + j] + b[4 * i + j];
            P[24 + 4 * i + j] = P[24 + 4 * i + j] + C;
            P[36 + 4 * j + i] = P[36 + 4 * j + i] + A;
        }
    }
    for (int r = 0; r < 48; r += 4) PAD(P + r);
}
/* 0x35110: x from S x = r, with pivoting. m[j][i] = row j, column i of the four blocks (i < 3: A over B, else C over D). S and r are
 * left as the original leaves them when wb is set (it works in place). 1 = singular: x not written. */
#define ME(j, i) m[6 * (j) + (i)]
INL int solve_step(float *restrict m, float *restrict r, const int k)
{
    float big = 0.0f; int p = 0;
    #pragma GCC unroll 6
    for (int i = k; i < 6; ++i) { const float v = ME(k, i), a = v > 0.0f ? v : 0.0f - v; if (a > big) { big = a; p = i; } }
    if (1e-05f > big) return 1;
    const float inv = 1.0f / ME(k, p);
    float col[6], rk;
    if (p != k) {
        ME(k, p) = ME(k, k);
        rk = r[p] * inv; r[p] = r[k];
        #pragma GCC unroll 6
        for (int j = k + 1; j < 6; ++j) { const float t = ME(j, p) * inv; ME(j, p) = ME(j, k); col[j] = t; ME(j, k) = t; }
    } else {
        #pragma GCC unroll 6
        for (int j = k + 1; j < 6; ++j) { const float t = ME(j, k) * inv; col[j] = t; ME(j, k) = t; }
        rk = r[k] * inv;
    }
    r[k] = rk;
    #pragma GCC unroll 6
    for (int i = k + 1; i < 6; ++i) {
        const float f = ME(k, i);
        r[i] = r[i] - f * rk;
        #pragma GCC unroll 6
        for (int j = k + 1; j < 6; ++j) ME(j, i) = ME(j, i) - col[j] * f;
    }
    return 0;
}
static int solve6(sf *restrict x, sf *restrict S, sf *restrict rh, int wb)
{
    float m[36], r[6]; int bad;
    #pragma GCC unroll 6
    for (int j = 0; j < 6; ++j) { const sf *const a = S + 4 * j, *const b = a + 24; float *const d = m + 6 * j; d[0] = a[0]; d[1] = a[1]; d[2] = a[2]; d[3] = b[0]; d[4] = b[1]; d[5] = b[2]; }
    r[0] = rh[0]; r[1] = rh[1]; r[2] = rh[2]; r[3] = rh[4]; r[4] = rh[5]; r[5] = rh[6];
    bad = solve_step(m, r, 0) || solve_step(m, r, 1) || solve_step(m, r, 2) || solve_step(m, r, 3) || solve_step(m, r, 4) || solve_step(m, r, 5);
    if (wb) {
        #pragma GCC unroll 6
        for (int j = 0; j < 6; ++j) { sf *const a = S + 4 * j, *const b = a + 24; const float *const d = m + 6 * j; a[0] = d[0]; a[1] = d[1]; a[2] = d[2]; b[0] = d[3]; b[1] = d[4]; b[2] = d[5]; }
        rh[0] = r[0]; rh[1] = r[1]; rh[2] = r[2]; rh[4] = r[3]; rh[5] = r[4]; rh[6] = r[5];
    }
    if (bad) return 1;
    const float x5 = r[5];
    const float x4 = r[4] - ME(5, 4) * x5;
    const float x3 = (r[3] - ME(4, 3) * x4) - ME(5, 3) * x5;
    const float x2 = ((r[2] - ME(3, 2) * x3) - ME(4, 2) * x4) - ME(5, 2) * x5;
    const float x1 = (((r[1] - ME(2, 1) * x2) - ME(3, 1) * x3) - ME(4, 1) * x4) - ME(5, 1) * x5;
    const float x0 = ((((r[0] - ME(1, 0) * x1) - ME(2, 0) * x2) - ME(3, 0) * x3) - ME(4, 0) * x4) - ME(5, 0) * x5;
    x[0] = x0; x[1] = x1; x[2] = x2; x[4] = x3; x[5] = x4; x[6] = x5;
    return 0;
}
/* 0x119C0: v turned by the quaternion q (two factored products); o[3] = the fourth part, ~0 */
static void qrot(sf *restrict o, float vx, float vy, float vz, float qx, float qy, float qz, float w)
{
    const float nx = 0.0f - qx, ny = 0.0f - qy, nz = 0.0f - qz;
    const float t1 = (vz + vx) * (nx + ny), a = (w - nz) * vy, b = (w + nz) * (0.0f - vy), s = (b + a) + t1;
    const float t = ((vz - vx) * (nx - ny) + s) * 0.5f;
    const float X = ((w + nx) * vx + t) - s, Y = ((nz + ny) * (0.0f - vx) + t) - b, Z = ((vz + vy) * (w - nx) + t) - a, W = ((vz - vy) * (ny - nz) + t) - t1;
    const float m3 = (Y + X) * (qz + qx), m4 = (W - Z) * (w + qy), m5 = (W + Z) * (w - qy), s2 = (m5 + m4) + m3;
    const float u = ((X - Y) * (qz - qx) + s2) * 0.5f;
    o[0] = ((W + X) * (w + qx) + u) - s2; o[1] = ((Z + Y) * (w - qx) + u) - m5; o[2] = ((W - X) * (qz + qy) + u) - m4; o[3] = ((Y - Z) * (qz - qy) + u) - m3;
}

/* ---- one body --------------------------------------------------------------------------------------------------------- */
/* 0x3DCD0 (and inside 0x373A0): the body's own 6x6 = mass and inertia on the diagonals */
INL void own_inertia(const sf *b, sf *d)
{
    sf *const S = d + 0x160 / 4; const float m = F_(b, 0x1C0);
    const float z = 0.0f * m;
    memset(S, 0, 0xC0);
    S[12] = S[17] = S[22] = m; S[13] = S[14] = S[16] = S[18] = S[20] = S[21] = z;
    S[24] = F_(b, 0x170); S[29] = F_(b, 0x174); S[34] = F_(b, 0x178);
}
/* the parent's velocity in this body's frame (0x37070, 0x38330); no parent: 0 */
static void parent_vel(xctx *c, sf *restrict o, const sf *d)
{
    const uint32_t P = U_(d, 0x32C);
    if (!P) { memset(o, 0, 32); return; }
    const sbody p = sv_b(c, P);
    sf t[8];
    if (U_(p.d, 0x330) == 0u) {
        v3myz(t, p.d + 0xC0 / 4, F_(p.b, 0x150), F_(p.b, 0x154), F_(p.b, 0x158));
        v3myz(t + 4, p.d + 0xC0 / 4, F_(p.b, 0x90), F_(p.b, 0x94), F_(p.b, 0x98));
    } else {
        t[0] = F_(p.b, 0x150); t[1] = F_(p.b, 0x154); t[2] = F_(p.b, 0x158); t[4] = F_(p.b, 0x90); t[5] = F_(p.b, 0x94); t[6] = F_(p.b, 0x98);
    }
    xform(o, d + 0xC0 / 4, t);
}
/* 0x37070: the body's velocity from its parent's and its joint's */
static void joint_vel(xctx *c, const sgroup *G, uint32_t body)
{
    const sbody s = sv_b(c, body);
    const uint32_t ty = U_(s.d, 0x330);
    if (!ty) return;
    sf v[8]; parent_vel(c, v, s.d);
    const float dq = G->dq[U_(s.d, 0x328)];
    const float x = F_(s.d, 0xA0) * dq, y = F_(s.d, 0xA4) * dq, z = F_(s.d, 0xA8) * dq;
    float l0 = 0.0f, l1 = 0.0f, l2 = 0.0f, a0 = x, a1 = y, a2 = z;
    if (ty == 1u) { l0 = x; l1 = y; l2 = z; a0 = F_(s.d, 0x140) * dq; a1 = F_(s.d, 0x144) * dq; a2 = F_(s.d, 0x148) * dq; }
    sf *const w = s.b + 0x150 / 4, *const u = s.b + 0x90 / 4;
    w[0] = v[0] + l0; w[1] = v[1] + l1; w[2] = v[2] + l2; PAD(w);
    u[0] = v[4] + a0; u[1] = v[5] + a1; u[2] = v[6] + a2; PAD(u);
}
/* 0x373A0: the body's own inertia, its force sv (+220h) and the joint's velocity terms (+240h) */
static void body_forces(xctx *c, const sgroup *G, uint32_t body)
{
    const sbody s = sv_b(c, body); sf *const b = s.b, *const d = s.d;
    const float nm = 0.0f - F_(b, 0x1C0);
    const float qx = F_(b, 0xA0), qy = F_(b, 0xA4), qz = F_(b, 0xA8), qw = F_(b, 0xAC);
    const float cx = 0.0f - qx, cy = 0.0f - qy, cz = 0.0f - qz;
    sf f0[4], w[4], r[4]; float J[3], h[3], k[3];
    const uint32_t ty = U_(d, 0x330);
    qrot(f0, F_(b, 0xE0) * nm - F_(b, 0xC0), F_(b, 0xE4) * nm - F_(b, 0xC4), F_(b, 0xE8) * nm - F_(b, 0xC8), cx, cy, cz, qw);
    if (!ty) qrot(w, F_(b, 0x150), F_(b, 0x154), F_(b, 0x158), cx, cy, cz, qw);
    else { w[0] = F_(b, 0x150); w[1] = F_(b, 0x154); w[2] = F_(b, 0x158); }
    J[0] = F_(b, 0x170); J[1] = F_(b, 0x174); J[2] = F_(b, 0x178);
    h[0] = 0.0f * w[2] + (0.0f * w[1] + J[0] * w[0]); h[1] = 0.0f * w[2] + (J[1] * w[1] + 0.0f * w[0]); h[2] = J[2] * w[2] + (0.0f * w[1] + 0.0f * w[0]);
    cross(k, w[0], w[1], w[2], h[0], h[1], h[2]);
    qrot(r, F_(b, 0xD0), F_(b, 0xD4), F_(b, 0xD8), qx, qy, qz, qw);
    sf *const Z = d + 0x220 / 4;
    Z[0] = f0[0]; Z[1] = f0[1]; Z[2] = f0[2]; Z[3] = f0[3];
    Z[4] = r[0] + k[0]; Z[5] = r[1] + k[1]; Z[6] = r[2] + k[2]; Z[7] = r[3];
    own_inertia(b, d);

    sf *const C0 = d + 0x240 / 4, *const C1 = d + 0x250 / 4;
    const uint32_t P = U_(d, 0x32C);
    if (!ty) return;
    if (!P) {
        svzero(C0);
        if (ty == 1u) { const float dq = G->dq[U_(d, 0x328)], q2 = dq * dq; C1[0] = q2 * F_(d, 0x150); C1[1] = F_(d, 0x154) * q2; C1[2] = F_(d, 0x158) * q2; C1[3] = r[3]; }
        return;
    }
    const sbody p = sv_b(c, P); sf pw[3] = { F_(p.b, 0x150), F_(p.b, 0x154), F_(p.b, 0x158) };
    if (U_(p.d, 0x330) == 0u) v3myz(pw, p.d + 0xC0 / 4, pw[0], pw[1], pw[2]);
    v3myz(pw, d + 0xC0 / 4, pw[0], pw[1], pw[2]);
    const float wx = pw[0], wy = pw[1], wz = pw[2], dq = G->dq[U_(d, 0x328)];
    const float ax = F_(d, 0xA0) * dq, ay = F_(d, 0xA4) * dq, az = F_(d, 0xA8) * dq;
    const float ox = F_(d, 0xF0) * -1.0f, oy = F_(d, 0xF4) * -1.0f, oz = F_(d, 0xF8) * -1.0f;
    float u[3], t[3], e[3];
    cross(u, wx, wy, wz, ox, oy, oz); cross(t, wx, wy, wz, u[0], u[1], u[2]);
    if (ty == 1u) {
        const float q2 = dq * dq, dd = dq * 2.0f;
        cross(e, wx, wy, wz, ax, ay, az); C0[0] = e[0]; C0[1] = e[1]; C0[2] = e[2]; PAD(C0);
        cross(e, wx, wy, wz, F_(d, 0x140), F_(d, 0x144), F_(d, 0x148));
        C1[0] = F_(d, 0x150) * q2 + (t[0] + e[0] * dd); C1[1] = F_(d, 0x154) * q2 + (t[1] + e[1] * dd); C1[2] = F_(d, 0x158) * q2 + (t[2] + e[2] * dd); PAD(C1);
    } else {
        svzero(C0);
        cross(e, wx, wy, wz, ax, ay, az);
        C1[0] = e[0] * 2.0f + t[0]; C1[1] = e[1] * 2.0f + t[1]; C1[2] = e[2] * 2.0f + t[2]; PAD(C1);
    }
}
/* 0x38330: the joint's spring, damper and drag */
static float joint_spring(xctx *c, const sgroup *G, const sf *d)
{
    const uint32_t i = U_(d, 0x328);
    float r = (G->q[i] - F_(d, 0x360)) * F_(d, 0x350) + G->dq[i] * F_(d, 0x354);
    if (!(F_(d, 0x368) > 0.0f)) return r;
    sf v[8]; parent_vel(c, v, d);
    const double x = v[4], y = v[5], z = v[6];
    const float len = (float)sqrt((z * z + y * y) + x * x);
    if (!(len > 10.0f)) return r;
    float t = (F_(d, 0x148) * v[6] + F_(d, 0x144) * v[5]) + F_(d, 0x140) * v[4];
    t = t * ((len - 10.0f) / len); t = t * F_(d, 0x368);
    return t > 0.0f ? t * t + r : (0.0f - t) * t + r;
}
/* 0x381E0: the joint's stop */
static float joint_stop(const sgroup *G, sf *d)
{
    const uint32_t i = U_(d, 0x328);
    const float e = F_(d, 0x384) - G->q[i], dq = G->dq[i], k = e > 0.0f ? F_(d, 0x388) : F_(d, 0x38C);
    float a = PW(d + 0x260 / 4, d + 0x220 / 4);
    a = a + (((k * e - dq) * k) * 2.0f) / F_(d, 0x370);
    if (F_(d, 0x398) != 0.0f) { F_(d, 0x390) = F_(d, 0x390) * 0.25f; F_(d, 0x398) = 0.0f; }
    float v = F_(d, 0x390) + 0.05f; if (!(1.0f > v)) v = 1.0f;
    F_(d, 0x390) = v;
    return 0.0f - v * a;
}
/* 0x38000: the body's inertia and force, less what its joint takes, onto its parent */
static void to_parent(xctx *c, sf *d)
{
    const uint32_t P = U_(d, 0x32C);
    if (!P) return;
    sf *const p = sv_d(c, P); const sf *const I = d + 0x160 / 4;
    sf H[8], M[48], t[8];
    s6mul(H, I, d + 0x260 / 4);
    outer(M, H, d + 0x2A0 / 4, I, 1, 0.0f - F_(d, 0x370));
    carry_add(p + 0x160 / 4, d + 0x100 / 4, M);
    svscale(H, H, (F_(d, 0x378) - F_(d, 0x374)) * F_(d, 0x370));
    svadd(H, H, d + 0x2C0 / 4); svadd(H, H, d + 0x220 / 4);
    xform(t, d + 0x100 / 4, H);
    svadd(p + 0x220 / 4, p + 0x220 / 4, t); svpad(p + 0x220 / 4);
}
/* 0x38590: the body's acceleration */
static void joint_accel(xctx *c, sf *d)
{
    const uint32_t P = U_(d, 0x32C); sf *const A = d + 0x280 / 4; sf t[8];
    if (!P && !U_(d, 0x330)) {
        sf *const Z = d + 0x220 / 4;
        svscale(Z, Z, -1.0f); svpad(Z);
        (void)solve6(A, d + 0x160 / 4, Z, 1);
        return;
    }
    float q = F_(d, 0x378);
    if (P) { xform(t, d + 0xC0 / 4, sv_d(c, P) + 0x280 / 4); q = q - PW(d + 0x2A0 / 4, t); }
    q = (q - F_(d, 0x374)) * F_(d, 0x370); F_(d, 0x37C) = q;
    if ((int32_t)U_(d, 0x338) <= 0) return;
    svscale(A, d + 0x260 / 4, q); svadd(A, A, d + 0x240 / 4);
    if (P) svadd(A, A, t);
    svpad(A);
}
/* 0x3DDE0: the joint's effective mass, and the body's 6x6 less the joint onto its parent */
static void joint_mass(xctx *c, sf *d)
{
    const sf *const I = d + 0x160 / 4; sf *const H = d + 0x2E0 / 4, *const U = d + 0x300 / 4; const uint32_t P = U_(d, 0x32C);
    s6mul(H, I, d + 0x260 / 4); svpad(H);
    svscale(U, d + 0x260 / 4, 1.0f / PW(H, d + 0x260 / 4)); svpad(U);
    if (!P) return;
    sf L[8], M[48];
    s6mult(L, I, U); minus_outer(M, H, L, I);
    carry_add(sv_d(c, P) + 0x160 / 4, d + 0x100 / 4, M);
}
INL float len2(const sf *v) { return (v[0] * v[0] + v[1] * v[1]) + v[2] * v[2]; }
INL float len2z(const sf *v) { return (v[2] * v[2] + v[0] * v[0]) + v[1] * v[1]; }     /* 0x3EC70's second one */
/* 0x3DFD0: an impulse on the body carried to its parent */
static void impulse_up(xctx *c, const sf *d, int flag)
{
    sf *const z = sv_d(c, U_(d, 0x32C)) + 0x220 / 4; const sf *const Z = d + 0x220 / 4;
    if ((flag && U_(d, 0x36C)) || (1e-10f > len2(Z) && 1e-10f > len2(Z + 4))) { svzero(z); return; }
    static const sf one[48] = { [0] = 1.0f, [5] = 1.0f, [10] = 1.0f, [36] = 1.0f, [41] = 1.0f, [46] = 1.0f };
    sf M[48], t[8];
    minus_outer(M, d + 0x2E0 / 4, d + 0x300 / 4, one);
    s6mul(t, M, Z);
    xform(z, d + 0x100 / 4, t); svpad(z);
}
void f_0026E89B(xctx *c);
static __attribute__((noinline, cold)) void sv_message(xctx *c)             /* 0x3E396: "GAUSSIAN ERROR", the game's own printf */
{
    DPL_LOCAL_BASES(c);
    uint32_t r[8]; memcpy(r, c->r, sizeof r);
    ++dpl_solver_singular;
    c->r[4] = r[4] - 0x800u; DPL_SW32(c->r[4]) = 0x3E3A0u; DPL_SW32(c->r[4] + 4u) = 0x2FCB1Cu;
    f_0026E89B(c);
    memcpy(c->r, r, sizeof r);
}
/* 0x3E250 (push 0) and 0x3EC70 (push 1, the joint pushed by s): the acceleration an impulse gives the body */
static void impulse_accel(xctx *c, sf *d, int flag, int push, float s)
{
    const uint32_t P = U_(d, 0x32C); sf *const A = d + 0x280 / 4; const sf *const Z = d + 0x220 / 4; sf t[8], L[8]; float q;
    if (!P) {
        if (push) q = F_(d, 0x370) * s;
        else if (U_(d, 0x330)) q = 0.0f - PW(Z, d + 0x300 / 4);
        else {
            svscale(t, Z, -1.0f);
            if (solve6(A, d + 0x160 / 4, t, 0)) sv_message(c);
            return;
        }
    } else {
        xform(t, d + 0xC0 / 4, sv_d(c, P) + 0x280 / 4);
        s6mul(L, d + 0x160 / 4, t);
        if (!(1e-10f > len2(Z) && 1e-10f > (push ? len2z(Z + 4) : len2(Z + 4)))) svadd(L, L, Z);
        q = (push ? F_(d, 0x370) * s : 0.0f) - PW(L, d + 0x300 / 4);
    }
    F_(d, 0x37C) = q;
    if ((int32_t)U_(d, 0x338) <= 0 && !flag) return;
    svscale(A, d + 0x260 / 4, q); if (P) svadd(A, A, t);
    svpad(A);
}
/* an impulse's way to the root: st[0] = the body, st[m] = the root */
static int chain_up(xctx *c, uint32_t *st, int flag)
{
    for (int m = 0;;) { const sf *const d = sv_d(c, st[m]); const uint32_t P = U_(d, 0x32C); if (!P) return m; impulse_up(c, d, flag); st[++m] = P; }
}
/* 0x3D730: the acceleration at the body from an impulse on it */
static void response(xctx *c, sf *restrict out, uint32_t body, const sf *restrict imp)
{
    uint32_t st[SV_MAXB + 1u]; sf *const d = sv_d(c, body);
    svscale(d + 0x220 / 4, imp, -1.0f); svpad(d + 0x220 / 4);
    st[0] = body;
    for (int m = chain_up(c, st, 0); m >= 0; --m) impulse_accel(c, sv_d(c, st[m]), 1, 0, 0.0f);
    memcpy(out, d + 0x280 / 4, 32);
}
/* 0x3E540's and 0x3D880's second half: every body's change of velocity from the impulse on the chain st[0..m]; self pushed by s */
static void apply(xctx *c, const sgroup *G, const uint32_t *st, int m, uint32_t self, float s)
{
    for (uint32_t i = 0; i < G->n; ++i) {
        const uint32_t B = G->body[i]; sf *const d = sv_d(c, B);
        if (m >= 0 && B == st[m]) --m; else svzero(d + 0x220 / 4);
        impulse_accel(c, d, 0, B == self, s);
        if (U_(d, 0x330)) { G->dq[i] = F_(d, 0x37C) + G->dq[i]; continue; }
        const sbody r = sv_b(c, G->body[0]); sf v[4], w[4], *const u = r.b + 0x90 / 4, *const o = r.b + 0x150 / 4;   /* (the root is the group's first body) */
        const float qx = F_(r.b, 0xA0), qy = F_(r.b, 0xA4), qz = F_(r.b, 0xA8), qw = F_(r.b, 0xAC);
        qrot(v, F_(r.d, 0x290), F_(r.d, 0x294), F_(r.d, 0x298), qx, qy, qz, qw);
        qrot(w, F_(r.d, 0x280), F_(r.d, 0x284), F_(r.d, 0x288), qx, qy, qz, qw);
        u[0] = u[0] + v[0]; u[1] = u[1] + v[1]; u[2] = u[2] + v[2]; PAD(u);
        o[0] = o[0] + w[0]; o[1] = o[1] + w[1]; o[2] = o[2] + w[2]; PAD(o);
    }
    for (uint32_t i = 0; i < G->n; ++i) joint_vel(c, G, G->body[i]);
}

/* ---- the roots (each: 1 done, c's return state set; 0 given back, nothing written) -------------------------------------- */
#define ROOT(k, ok) do { if (!(ok)) { ++dpl_solver_back[k]; return 0; } ++dpl_solver_n[k]; } while (0)
#define RET(n) do { c->r[0] = 0u; c->r[4] += 4u + (n); return 1; } while (0)
/* 0x387E0(group): the step's forward dynamics */
int sv_387E0(xctx *c)
{
    DPL_LOCAL_BASES(c);
    sgroup G; ROOT(SV_387E0, sv_ok_group(c, DPL_SM32(c->r[4] + 4u), &G));
    for (uint32_t i = 0; i < G.n; ++i) joint_vel(c, &G, G.body[i]);
    for (uint32_t i = 0; i < G.n; ++i) body_forces(c, &G, G.body[i]);
    for (uint32_t i = G.n; i-- > 0;) {
        sf *const d = sv_d(c, G.body[i]); const sf *const s = d + 0x260 / 4, *const I = d + 0x160 / 4; sf L[8]; float r;
        s6mult(d + 0x2A0 / 4, I, s); svpad(d + 0x2A0 / 4);
        F_(d, 0x370) = 1.0f / PW(d + 0x2A0 / 4, s);
        s6mul(d + 0x2C0 / 4, I, d + 0x240 / 4); svpad(d + 0x2C0 / 4);
        svadd(L, d + 0x2C0 / 4, d + 0x220 / 4);
        F_(d, 0x374) = PW(s, L);
        switch (U_(d, 0x380)) {
        case 0: r = joint_spring(c, &G, d); break;
        case 1: { const uint32_t k = U_(d, 0x328); const float e = F_(d, 0x384) - G.q[k]; F_(d, 0x394) = e;
                  r = 0.0f - ((F_(d, 0x378) + (0.0f - G.dq[k] * F_(d, 0x38C))) + F_(d, 0x388) * e); break; }
        case 2: r = joint_stop(&G, d); break;
        default: r = 0.0f;
        }
        F_(d, 0x378) = 0.0f - r;
        to_parent(c, d);
    }
    for (uint32_t i = 0; i < G.n; ++i) joint_accel(c, sv_d(c, G.body[i]));
    RET(4u);
}
int sv_3DCD0(xctx *c) { ROOT(SV_3DCD0, sv_ok_body(c, c->r[3])); { const sbody s = sv_b(c, c->r[3]); own_inertia(s.b, s.d); } RET(0u); }
int sv_3DDE0(xctx *c)
{
    ROOT(SV_3DDE0, sv_ok_body(c, c->r[6]) && (!U_(sv_d(c, c->r[6]), 0x32C) || sv_ok_body(c, U_(sv_d(c, c->r[6]), 0x32C))));
    joint_mass(c, sv_d(c, c->r[6])); RET(0u);
}
/* 0x3EA30(body, f): push the joint so its speed changes by f, unless the push is too big */
int sv_3EA30(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t B = DPL_SM32(c->r[4] + 4u); const float f = DPL_SMF32(c->r[4] + 8u); sgroup G;
    ROOT(SV_3EA30, sv_ok_body(c, B) && sv_ok_group(c, U_(sv_d(c, B), 0x324), &G));
    sf *const d = sv_d(c, B); const uint32_t P = U_(d, 0x32C); uint32_t st[SV_MAXB + 1u]; sf t[8]; int m;
    svzero(d + 0x220 / 4);
    if (P) {
        sf *const z = sv_d(c, P) + 0x220 / 4;
        svscale(t, d + 0x2E0 / 4, F_(d, 0x370)); xform(z, d + 0x100 / 4, t); svpad(z);
        st[0] = P; for (m = chain_up(c, st, 0); m >= 0; --m) impulse_accel(c, sv_d(c, st[m]), 0, 0, 0.0f);
    }
    impulse_accel(c, d, 0, 1, 1.0f);
    const float x = f / F_(d, 0x37C), a = x > 0.0f ? x : 0.0f - x;
    if (!(a > 500000.0f)) {              /* 0x3E540 */
        m = -1;
        if (P) {
            sf *const z = sv_d(c, P) + 0x220 / 4;
            svzero(d + 0x220 / 4);
            svscale(t, d + 0x2E0 / 4, F_(d, 0x370) * x); xform(z, d + 0x100 / 4, t); svpad(z);
            st[0] = P; m = chain_up(c, st, 0);
        }
        apply(c, &G, st, m, B, x);
    }
    RET(8u);
}
/* 0x3D880: an impulse on a body of the group: every body's velocity changes */
static void push_group(xctx *c, const sgroup *G, uint32_t B, const sf *imp)
{
    uint32_t st[SV_MAXB + 1u]; sf *const z = sv_d(c, B) + 0x220 / 4;
    svscale(z, imp, -1.0f); svpad(z);
    st[0] = B; { const int m = chain_up(c, st, 1); apply(c, G, st, m, 0u, 0.0f); }
}
int sv_3D880(xctx *c)                    /* (body ecx, impulse eax) */
{
    const uint32_t B = c->r[1]; sgroup G;
    ROOT(SV_3D880, sv_run(c, c->r[0], 0x20u, 0) && sv_ok_body(c, B) && sv_ok_group(c, U_(sv_d(c, B), 0x324), &G));
    push_group(c, &G, B, sv_p(c, c->r[0]));
    RET(0u);
}
/* 0x3CE30: how a point v of a body moves for a unit push along each axis (o, 3x3); s1: the push as an impulse on the body (6x6).
 * M the body's frame, Q the contact's */
static void point_response(xctx *c, const sgroup *G, uint32_t B, const sf *v, const sf *M, const sf *Q, sf *o, sf *s1)
{
    sf N[12], NT[12], K[12], S1[48], S2[48], r[4], res[12];
    for (uint32_t i = 0; i < G->n; ++i) { const sbody s = sv_b(c, G->body[i]); own_inertia(s.b, s.d); }      /* 0x3D6E0 */
    for (uint32_t i = G->n; i-- > 0;) joint_mass(c, sv_d(c, G->body[i]));
    mmul(N, M, Q);
    NT[0] = N[0]; NT[1] = N[4]; NT[2] = N[8]; NT[4] = N[1]; NT[5] = N[5]; NT[6] = N[9]; NT[8] = N[2]; NT[9] = N[6]; NT[10] = N[10]; NT[3] = NT[7] = NT[11] = 0.0f;
    v3m(r, NT, v); skew(K, r[0], r[1], r[2]);
    memcpy(S1, NT, 48); memset(S1 + 12, 0, 48); mmul(S1 + 24, NT, K); S1[27] = S1[31] = S1[35] = 0.0f; memcpy(S1 + 36, NT, 48);
    skew(K, v[0] * -1.0f, v[1] * -1.0f, v[2] * -1.0f);
    N[3] = N[7] = N[11] = 0.0f;
    memcpy(S2, N, 48); memset(S2 + 12, 0, 48); mmul(S2 + 24, N, K); memcpy(S2 + 36, N, 48);
    for (int k = 0; k < 3; ++k) {
        sf u[8] = { 0 }, im[8], ac[8], pt[8];
        u[k] = 1.0f;
        s6mul(im, S1, u); response(c, ac, B, im); s6mul(pt, S2, ac);
        res[4 * k] = pt[4]; res[4 * k + 1] = pt[5]; res[4 * k + 2] = pt[6]; res[4 * k + 3] = 0.0f;   /* (the original sets this 4th word) */
    }
    memcpy(o, res, 48); memcpy(s1, S1, 0xC0);
}
int sv_3CE30(xctx *c)                    /* (point eax, frame ecx; out 3x3, out 6x6, body, 3x3) */
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], O = DPL_SM32(e + 4u), T = DPL_SM32(e + 8u), B = DPL_SM32(e + 0xCu), Q = DPL_SM32(e + 0x10u); sgroup G;
    ROOT(SV_3CE30, sv_run(c, c->r[0], 0xCu, 0) && sv_run(c, c->r[1], 0x30u, 0) && sv_run(c, O, 0x30u, 1) && sv_run(c, T, 0xC0u, 1) && sv_run(c, Q, 0x30u, 0)
         && sv_ok_body(c, B) && sv_ok_group(c, U_(sv_d(c, B), 0x324), &G));
    point_response(c, &G, B, sv_p(c, c->r[0]), sv_p(c, c->r[1]), sv_p(c, Q), sv_p(c, O), sv_p(c, T));
    RET(0x10u);
}

/* ---- a contact --------------------------------------------------------------------------------------------------------- */
/* Contact C: +0 its frame (3x3), +30h the same turned, +60h / +A0h the two points' velocities, +70h, +80h (side 1) and +B0h, +C0h (side 2)
 * arm and spin, +E0h relative velocity, +F0h parting, +F4h slow. Both live on the caller's stack. */
/* 0x393B0 + 0x395F0: the frame from the normal, and every input in it */
int sv_395F0(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], C = c->r[1]; uint32_t a[6]; int ok = sv_run(c, C, 0xF8u, 1) && sv_run(c, c->r[0], 0xCu, 0);
    for (int i = 0; i < 6; ++i) { a[i] = DPL_SM32(e + 4u + 4u * (uint32_t)i); ok = ok && sv_run(c, a[i], 0xCu, 0); }
    ROOT(SV_395F0, ok);
    const float slow = DPL_SMF32(e + 0x1Cu);
    sf *const q = sv_p(c, C); const sf *const nv = sv_p(c, c->r[0]);
    DplVec3 n = { nv[0], nv[1], nv[2], 0.0f }, t; float x[3], d[3];
    n = dpl_vec3_normalised(&n);
    { const float N[3] = { n.x, n.y, n.z }; float T[3], big = N[0] > 0.0f ? N[0] : 0.0f - N[0]; int i = 0;
      const float b1 = fabsf(N[1]), b2 = fabsf(N[2]);
      if (b1 > big) { i = 1; big = b1; }
      if (b2 > big) i = 2;
      const int j = i == 2 ? 0 : i + 1, k = j == 2 ? 0 : j + 1;
      T[i] = 0.0f - (N[k] + N[j]) / N[i]; T[j] = 1.0f; T[k] = 1.0f;
      t.x = T[0]; t.y = T[1]; t.z = T[2]; }
    t = dpl_vec3_normalised(&t);
    cross(x, n.x, n.y, n.z, t.x, t.y, t.z);
    q[0] = t.x; q[1] = x[0]; q[2] = n.x; PAD(q); q[4] = t.y; q[5] = x[1]; q[6] = n.y; q[7] = 0.0f; q[8] = t.z; q[9] = x[2]; q[10] = n.z; PAD(q + 8);
    q[12] = t.x; q[13] = t.y; q[14] = t.z; PAD(q + 12); q[16] = x[0]; q[17] = x[1]; q[18] = x[2]; q[19] = 0.0f; q[20] = n.x; q[21] = n.y; q[22] = n.z; PAD(q + 20);
    static const uint8_t to[6] = { 0x60 / 4, 0x70 / 4, 0x80 / 4, 0xA0 / 4, 0xB0 / 4, 0xC0 / 4 };
    for (int i = 0; i < 6; ++i) { v3m(d, q, sv_p(c, a[i])); sf *const o = q + to[i]; o[0] = d[0]; o[1] = d[1]; o[2] = d[2]; PAD(o); }
    { float w1[3], w2[3]; const sf *const p = q + 0x70 / 4, *const r = q + 0x80 / 4, *const p2 = q + 0xB0 / 4, *const r2 = q + 0xC0 / 4, *const v1 = q + 0x60 / 4, *const v2 = q + 0xA0 / 4; sf *const v = q + 0xE0 / 4;
      cross(w1, p[0], p[1], p[2], r[0], r[1], r[2]); cross(w2, p2[0], p2[1], p2[2], r2[0], r2[1], r2[2]);
      for (int i = 0; i < 3; ++i) v[i] = (v1[i] + (w1[i] - w2[i])) - v2[i];
      v[3] = 0.0f;
      const int parting = v[2] >= 0.0f;
      ((su *)q)[0xF0 / 4] = (uint32_t)parting; ((su *)q)[0xF4 / 4] = !parting && v[2] > 0.0f - slow; }
    RET(0x1Cu);
}
/* 0x3B2A0: the impulse in the contact's frame: bounce and grip along the normal, the sideways part kept inside the friction cone */
static void impulse_of(float *P, const sf *N, const sf *v, float mu, float bounce, float grip, const sf *inv)
{
    float r[3]; const float q0 = 0.0f, q2 = (-1.0f / N[10]) * v[2], b1 = bounce + 1.0f;
    v3m(r, inv, v);
    const float ux = 0.0f - r[0], uy = 0.0f - r[1], uz = 0.0f - r[2], dx = ux - q0, dy = uy - q0, dz = uz - q2;
    const float gx = b1 * q0, gz = q2 * b1;
    float x = dx * grip + gx, y = dy * grip + gx, z = dz * grip + gz;
    const float m = z * mu;
    if ((0.0f * 0.0f + y * y) + x * x > m * m) {
        const float den = (float)(sqrt(((double)0.0f * 0.0f + (double)uy * uy) + (double)ux * ux) - (double)dz * mu), a = den > 0.0f ? den : 0.0f - den;
        if (a > 1e-05f) { const float s = ((b1 * q2) * mu) / den; x = dx * s + b1 * q0; y = dy * s + b1 * q0; z = dz * s + q2 * b1; }
        else x = y = z = 0.0f;
    }
    P[0] = x; P[1] = y; P[2] = z;
}
/* a free body's side: how the point at arm r moves for a push: 1/m - K (J K) */
static void free_response(sf *restrict o, const sf *J, float mass, const sf *r)
{
    sf K[12], X[12], Y[12]; const float s = 1.0f / mass, z = 0.0f * s;
    skew(K, r[0], r[1], r[2]); mmul(X, J, K); mmul(Y, K, X);
    o[0] = s - Y[0]; o[1] = z - Y[1]; o[2] = z - Y[2]; o[4] = z - Y[4]; o[5] = s - Y[5]; o[6] = z - Y[6]; o[8] = z - Y[8]; o[9] = z - Y[9]; o[10] = s - Y[10];
}
/* 0x399A0: states that do not move (the switch table at 0x399D4) */
INL int fixed_state(uint32_t st) { return st == 0x6Eu || st == 0x78u || st == 0x8Cu || st == 0xA0u; }
void xv_hle_DplCs1D930(xctx *c);
static void wake(xctx *c, uint32_t C, uint32_t A, uint32_t ret)          /* 0x1D930 (typed) */
{
    DPL_LOCAL_BASES(c);
    uint32_t r[8]; memcpy(r, c->r, sizeof r);
    c->r[4] = r[4] - 0x35Cu; DPL_SW32(c->r[4]) = ret; c->r[3] = A + 0x80u; c->r[5] = C; c->r[6] = A;
    xv_hle_DplCs1D930(c);
    memcpy(c->r, r, sizeof r);
}
/* 0x39BA0(contact, body A, body B, friction, bounce, grip, out): what the contact does to both sides. out: +0 / +10h A's push and turn, +20h / +30h
 * B's, +40h the impulse. A body in a joint group is pushed here (0x3D880) and gets no out words. */
int sv_39BA0(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], C = DPL_SM32(e + 4u), A = DPL_SM32(e + 8u), B = DPL_SM32(e + 0xCu), O = DPL_SM32(e + 0x1Cu); sgroup GA, GB; int ga = 0, gb = 0, ok;
    ok = sv_run(c, C, 0xF8u, 0) && sv_run(c, A, B_LEN, 1) && sv_run(c, B, 4u, 0) && sv_run(c, O, 0x50u, 1);
    if (ok) {
        const uint32_t tb = U_(sv_p(c, B), 0);
        ok = tb == 0u ? sv_run(c, B, B_LEN, 1) : tb == 1u;
        if (ok && U_(sv_p(c, A), 0) != 1u && U_(sv_p(c, A), 0x1D8)) { ga = 1; ok = sv_ok_body(c, A) && sv_ok_group(c, U_(sv_d(c, A), 0x324), &GA); }
        if (ok && !tb && U_(sv_p(c, B), 0x1D8)) { gb = 1; ok = sv_ok_body(c, B) && sv_ok_group(c, U_(sv_d(c, B), 0x324), &GB); }
    }
    ROOT(SV_39BA0, ok);
    const sf *const q = sv_p(c, C); const sf *const a = sv_p(c, A); const sf *const b = U_(sv_p(c, B), 0) ? NULL : sv_p(c, B); sf *const o = sv_p(c, O);
    #define STATE(p) U_(p, 0x1C4)
    if (!b && fixed_state(STATE(a))) { memset(o, 0, 0x50); RET(0x1Cu); }
    #define HEAVY(p) (F_(p, 0x1C0) > 1000.0f || STATE(p) == 0xA0u)
    if (!U_(q, 0xF4) || HEAVY(a) || (b && HEAVY(b))) {
        wake(c, C, A, 0x39CC6u); if (b) wake(c, C, B, 0x39CD6u);
    }
    const sf *const W = q + 12, *const ra = q + 0x80 / 4, *const rb = q + 0xC0 / 4;
    sf T[12], J[12], Ka[12], Kb[12], Sa[48], Sb[48]; float ma, mb;
    #define INERTIA(p) ((p) + 0x120 / 4)
    /* 0x39AD0: a side that does not move counts as 10^6 times the other */
    if (!fixed_state(STATE(a))) ma = F_(a, 0x1C0); else ma = F_(b, 0x1C0) * 1000000.0f;
    if (b && !fixed_state(STATE(b))) mb = F_(b, 0x1C0); else mb = F_(a, 0x1C0) * 1000000.0f;
    if (ga) point_response(c, &GA, A, ra, a + 0xF0 / 4, q, Ka, Sa);
    else {
        if (!fixed_state(STATE(a))) mmul(T, W, INERTIA(a));
        else { sf I[12] = { 0 }; I[0] = I[5] = I[10] = 1.0f / ma; mmul(T, W, I); }
        mmul(J, T, q); free_response(Ka, J, ma, ra);
    }
    if (gb) point_response(c, &GB, B, rb, b + 0xF0 / 4, q, Kb, Sb);
    else {
        if (b && !fixed_state(STATE(b))) mmul(T, W, INERTIA(b));
        else { static const sf Z[12]; mmul(T, W, Z); }
        mmul(J, T, q); free_response(Kb, J, mb, rb);
    }
    sf N[12]; float P[3] = { 0.0f, 0.0f, 0.0f }, c0[3], c1[3], c2[3];
    #pragma GCC unroll 3
    for (int r = 0; r < 12; r += 4) { N[r] = Ka[r] + Kb[r]; N[r + 1] = Ka[r + 1] + Kb[r + 1]; N[r + 2] = Ka[r + 2] + Kb[r + 2]; }
    cross(c0, N[0], N[1], N[2], N[4], N[5], N[6]);
    const float det = (c0[1] * N[9] + N[10] * c0[2]) + c0[0] * N[8], ad = det > 0.0f ? det : 0.0f - det;
    if ((double)ad > 1e-17 && N[10] > 1e-05f) {
        sf inv[12]; const float i = 1.0f / ((c0[1] * N[9] + c0[0] * N[8]) + c0[2] * N[10]);
        cross(c1, N[4], N[5], N[6], N[8], N[9], N[10]); cross(c2, N[8], N[9], N[10], N[0], N[1], N[2]);
        inv[0] = c1[0] * i; inv[4] = c1[1] * i; inv[8] = c1[2] * i; inv[1] = c2[0] * i; inv[5] = c2[1] * i; inv[9] = c2[2] * i; inv[2] = c0[0] * i; inv[6] = c0[1] * i; inv[10] = c0[2] * i;
        impulse_of(P, N, q + 0xE0 / 4, DPL_SMF32(e + 0x10u), DPL_SMF32(e + 0x14u), DPL_SMF32(e + 0x18u), inv);
    }
    float v[3], w[3];
    if (ga) { sf in[8] = { P[0], P[1], P[2] }, im[8]; s6mul(im, Sa, in); push_group(c, &GA, A, im); }
    else if (STATE(a) == 0x65u) {
        const float s = 1.0f / ma; const sf p[3] = { s * P[0], P[1] * s, P[2] * s }; sf k[3]; cross(w, ra[0], ra[1], ra[2], P[0], P[1], P[2]); k[0] = w[0]; k[1] = w[1]; k[2] = w[2];
        v3m(v, W, p); o[0] = v[0]; o[1] = v[1]; o[2] = v[2]; PAD(o); v3m(v, W, k); o[4] = v[0]; o[5] = v[1]; o[6] = v[2]; PAD(o + 4);
    } else memset(o, 0, 32);
    if (gb) { sf in[8] = { P[0], P[1], P[2] }, im[8]; svscale(in, in, -1.0f); s6mul(im, Sb, in); push_group(c, &GB, B, im); }
    else if (b) {
        if (STATE(b) == 0x65u) {
            const float s = -1.0f / mb; const sf p[3] = { s * P[0], P[1] * s, P[2] * s }; sf k[3]; cross(w, P[0], P[1], P[2], rb[0], rb[1], rb[2]); k[0] = w[0]; k[1] = w[1]; k[2] = w[2];
            v3m(v, W, p); o[8] = v[0]; o[9] = v[1]; o[10] = v[2]; PAD(o + 8); v3m(v, W, k); o[12] = v[0]; o[13] = v[1]; o[14] = v[2]; PAD(o + 12);
        } else memset(o + 8, 0, 32);
    }
    { const sf p[3] = { P[0], P[1], P[2] }; v3m(v, W, p); o[16] = v[0]; o[17] = v[1]; o[18] = v[2]; PAD(o + 16); }
    RET(0x1Cu);
}
