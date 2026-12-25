/* dpl_boxes_hle.c - PH-33 piece 2: do two bodies touch, and where (Physics, 2026-12-22; ruling ADD96 BA349 / BA350).
 *
 * WHAT IT IS. 0x18450 (body A, body B): each body has a list of shapes (kind 0 a box, 1 a cylinder, 2 a sphere). The first shape of each is the
 * bound. If the bounds touch, every pair of the other shapes is tested and the deepest contact is kept in the game's record at 0x3F13F0 (R): +0 / +10h
 * the point on A and on B, +20h the normal, +30h the depth, +34h touching or not, +40h / +44h the materials, +58h / +5Ch the two shapes.
 * The tests are separating axes: on each axis depth = reach of both shapes - distance. Below 0 on any axis: apart. Else the shallowest axis wins.
 *
 * HOW. On an axis every part's reach is added as |s| (the original turns the sign of s instead: the same bits), so the direction and the points are
 * worked out only once, for the axis that won. A shape's world matrix is made once, not once per pair. Plain C values, no copies.
 *
 * EXACT: the same operations on the same operands with the same rounding steps; sums of three keep their grouping; scalar only, no fused
 * multiply-add; what the original does in x87 is done in double. NOT kept: the dead stack below the entry, the scratch registers, and the 4th word of
 * a point where the original stores an unset stack word (BX_PAD writes 0: BA324 4, BA312 c3).
 * GIVEN BACK (returns 0, nothing written): another kind of shape, more than BX_MAX shapes, memory not aligned or not in one run, a matrix whose last
 * column is not 0 0 0 1. The caller then runs the typed body. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_math.h"
#include "dpl_boxes.h"

#if defined(XH_HARNESS)
int dpl_boxes_native = 0;                /* 0 the typed bodies (default), 1 this file; menu "boxnat" */
#else
int dpl_boxes_native = 1;   /* R478: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_boxes_n[BX_N_ROOTS];        /* calls run here */
uint32_t dpl_boxes_back[BX_N_ROOTS];     /* calls given back to the typed body */
#if defined(XH_HARNESS)
int (*dpl_boxes_check)(xctx *c, int k);
float dpl_boxes_pad; int dpl_boxes_mut;  /* (tests: another value for the unset 4th words; planted faults) */
#define BX_PAD dpl_boxes_pad
#define BX_MUT(k) (dpl_boxes_mut == (k))
#else
#if !defined(BX_PAD)
#define BX_PAD 0.0f
#endif
#define BX_MUT(k) 0
#endif

typedef float __attribute__((may_alias)) bf;
typedef uint32_t __attribute__((may_alias)) bu;
#define INL static inline __attribute__((always_inline))
#define BX_MAX 32u
#define FAR 1000000.0f
#define EPS 1e-05f
#define TINY 1e-10f
INL float fab(float v) { return v > 0.0f ? v : 0.0f - v; }

/* n bytes at a: 4-aligned and in one mapped run */
static int bx_run(xctx *c, uint32_t a, uint32_t n)
{
    DPL_LOCAL_BASES(c);
    if (a < 0x1000u || (a & 3u)) return 0;
    for (uint32_t p = a & ~0xFFFu, q = (a + n - 1u) & ~0xFFFu; p != q; p += 0x1000u)
        if ((uint8_t *)X_G(p + 0x1000u) != (uint8_t *)X_G(p) + 0x1000) return 0;
    return 1;
}
INL const bf *bx_p(xctx *c, uint32_t a) { DPL_LOCAL_BASES(c); return (const bf *)X_G(a); }

/* ---- maths ------------------------------------------------------------------------------------------------------------- */
typedef struct { float x, y, z; } v3;
INL v3 mk(float x, float y, float z) { v3 r = { x, y, z }; return r; }
INL v3 ld(const bf *p) { return mk(p[0], p[1], p[2]); }
INL float dzyx(v3 a, v3 b) { return (a.z * b.z + a.y * b.y) + a.x * b.x; }      /* the sum's grouping: z and y first */
INL float dxyz(v3 a, v3 b) { return (a.x * b.x + a.y * b.y) + a.z * b.z; }
INL float dxzy(v3 a, v3 b) { return (a.x * b.x + a.z * b.z) + a.y * b.y; }
INL v3 add(v3 a, v3 b) { return mk(a.x + b.x, a.y + b.y, a.z + b.z); }
INL v3 sub(v3 a, v3 b) { return mk(a.x - b.x, a.y - b.y, a.z - b.z); }
INL v3 mul(v3 a, float s) { return mk(a.x * s, a.y * s, a.z * s); }
INL v3 neg(v3 a) { return mk(0.0f - a.x, 0.0f - a.y, 0.0f - a.z); }
INL v3 norm(v3 a) { const DplVec3 v = { a.x, a.y, a.z, 0.0f }, r = dpl_vec3_normalised(&v); return mk(r.x, r.y, r.z); }   /* 0x11550: in double */
INL void st(bf *p, v3 v, float w) { p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = w; }

/* a matrix without its last column (0 0 0 1): rows m[0..2], m[3..5], m[6..8], the place m[9..11] */
typedef struct { float m[12]; } m43;
#define ROW(q, k) mk((q)->m[3 * (k)], (q)->m[3 * (k) + 1], (q)->m[3 * (k) + 2])
/* 0x2A60B9 (D3DXMatrixMultiply): element = (a2 b2 + a0 b0) + (a1 b1 + a3 b3) in double, rounded once. A product of two floats is exact in double, so the A9's
 * vmla (rounds the product, then the sum) is a product and a sum. a: rows of as words (the 4th is used), b: rows of bs words, columns 0 to 2 */
static __attribute__((noinline)) void m_mul(m43 *restrict o, const bf *restrict a, const bf *restrict b)
{
#if defined(__arm__) && defined(__ARM_NEON)
    uint32_t n = 4; float *r = o->m;
    __asm__ volatile(
        "vldmia %[b], {s0-s15}\n\t"
        "vcvt.f64.f32 d16, s0\n\t"  "vcvt.f64.f32 d17, s1\n\t"  "vcvt.f64.f32 d18, s2\n\t"
        "vcvt.f64.f32 d19, s4\n\t"  "vcvt.f64.f32 d20, s5\n\t"  "vcvt.f64.f32 d21, s6\n\t"
        "vcvt.f64.f32 d22, s8\n\t"  "vcvt.f64.f32 d23, s9\n\t"  "vcvt.f64.f32 d24, s10\n\t"
        "vcvt.f64.f32 d25, s12\n\t" "vcvt.f64.f32 d26, s13\n\t" "vcvt.f64.f32 d27, s14\n"
        "1:\n\t"
        "vldmia %[a]!, {s0-s3}\n\t"
        "vcvt.f64.f32 d4, s0\n\t"   "vcvt.f64.f32 d5, s1\n\t"   "vcvt.f64.f32 d6, s2\n\t"   "vcvt.f64.f32 d7, s3\n\t"
        "vmul.f64 d0, d6, d22\n\t"  "vmul.f64 d1, d6, d23\n\t"  "vmul.f64 d2, d6, d24\n\t"
        "vmul.f64 d28, d5, d19\n\t" "vmul.f64 d29, d5, d20\n\t" "vmul.f64 d30, d5, d21\n\t"
        "vmla.f64 d0, d4, d16\n\t"  "vmla.f64 d1, d4, d17\n\t"  "vmla.f64 d2, d4, d18\n\t"
        "vmla.f64 d28, d7, d25\n\t" "vmla.f64 d29, d7, d26\n\t" "vmla.f64 d30, d7, d27\n\t"
        "vadd.f64 d0, d0, d28\n\t"  "vadd.f64 d1, d1, d29\n\t"  "vadd.f64 d2, d2, d30\n\t"
        "subs %[n], %[n], #1\n\t"
        "vcvt.f32.f64 s0, d0\n\t"   "vcvt.f32.f64 s1, d1\n\t"   "vcvt.f32.f64 s2, d2\n\t"
        "vstmia %[r]!, {s0-s2}\n\t"
        "bne 1b\n"
        : [r] "+r"(r), [a] "+r"(a), [n] "+r"(n) : [b] "r"(b)
        : "cc", "memory", "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "d16", "d17", "d18", "d19", "d20", "d21", "d22", "d23", "d24", "d25", "d26", "d27", "d28", "d29", "d30");
#else
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j) {
        const double a0 = a[4 * i], a1 = a[4 * i + 1], a2 = a[4 * i + 2], a3 = a[4 * i + 3];
        o->m[3 * i + j] = (float)((a2 * (double)b[8 + j] + a0 * (double)b[j]) + (a1 * (double)b[4 + j] + a3 * (double)b[12 + j]));
    }
#endif
}
INL int last_col(const bf *m) { const bu *const u = (const bu *)m; return !(u[3] | u[7] | u[11]) && u[15] == 0x3F800000u; }

/* ---- shapes in the world ------------------------------------------------------------------------------------------------ */
typedef struct { v3 r[3], s[3], p; float e[3]; } box;       /* axes, axes x half size, middle, half sizes */
typedef struct { v3 a, c, h; float rad, hh; } cyl;          /* axis, middle, axis x half height, radius, half height */
static void mk_box(box *restrict o, const m43 *restrict M, const bf *restrict e)
{
    #pragma GCC unroll 3
    for (int k = 0; k < 3; ++k) { const v3 r = ROW(M, k); const float h = e[k]; o->e[k] = h; o->r[k] = r; o->s[k] = mul(r, h); }
    o->p = ROW(M, 3);
}
static void mk_cyl(cyl *o, const m43 *M, const bf *e) { o->a = ROW(M, 1); o->c = ROW(M, 3); o->rad = e[0]; o->hh = e[1]; o->h = mul(o->a, e[1]); }

/* a contact being looked for */
typedef struct { v3 p0, p1, n; float w0, w1, depth; int hit, two, local; } res;
typedef struct { v3 e[4], n; } edge;                        /* two edges (e0-e1 of the first, e2-e3 of the second) and the axis */

/* 0x2E8D0: the points of two edges nearest to each other; 0: they do not cross inside both */
static __attribute__((noinline)) int nearest(const edge *E, res *o)
{
    const v3 r = sub(E->e[0], E->e[2]), d2 = sub(E->e[3], E->e[2]), d1 = sub(E->e[1], E->e[0]);
    const float e = dzyx(d2, d2); if (TINY > e) return 0;
    const float a = dzyx(d1, d1); if (TINY > a) return 0;
    const float f = dzyx(r, d2), b = dzyx(d1, d2), den = a * e - b * b;
    if (EPS > fabsf(den)) return 0;
    const float g = dzyx(r, d1) * e, s = (b * f - g) / den, t = (s * b + f) / e;
    if (0.0f > s || s > 1.0f || 0.0f > t || t > 1.0f) return 0;
    o->p0 = add(E->e[0], mul(d1, s)); o->p1 = add(E->e[2], mul(d2, t)); o->w0 = o->w1 = BX_PAD;
    { const v3 q = sub(o->p0, o->p1); const double x = q.x, y = q.y, z = q.z; o->depth = (float)sqrt((z * z + y * y) + x * x); }
    return 1;
}

/* ---- box and box: 0x2EC50, 0x2F0E0, 0x2F250, 0x2F6A0 ------------------------------------------------------------------------ */
/* Q's three faces against P (d: from one middle to the other). -1 apart, else the best axis so far */
INL int faces(const box *restrict P, const box *restrict Q, const v3 d, float *restrict depth, int best, const int base)
{
    #pragma GCC unroll 3
    for (int k = 0; k < 3; ++k) {
        const v3 n = Q->r[k]; float dep = Q->e[k] - fabsf(dzyx(n, d));
        dep = dep + fabsf(dzyx(P->s[0], n)); dep = dep + fabsf(dzyx(P->s[1], n)); dep = dep + fabsf(dzyx(P->s[2], n));
        if (0.0f > dep) return -1;
        if (*depth > dep) { *depth = dep; best = base + k; }
    }
    return best;
}
/* the winning face's normal and point: 0x2F250's second half */
static void face_point(res *o, const box *P, const box *Q, const int k, const int turn)
{
    v3 n = Q->r[k], p = P->p;
    if (0.0f > dzyx(n, sub(P->p, Q->p))) n = neg(n);
    for (int m = 0; m < 3; ++m) p = 0.0f > dzyx(P->s[m], n) ? add(P->s[m], p) : sub(p, P->s[m]);
    o->p0 = p; o->w0 = BX_PAD; o->n = turn ? neg(n) : n;
}
static int box_box(const box *restrict A, const box *restrict B, res *restrict o)
{
    const v3 d = sub(B->p, A->p); float depth = FAR; int best = 9;
    o->two = 0;
    if ((best = faces(B, A, d, &depth, best, 0)) < 0 || (best = faces(A, B, d, &depth, best, 3)) < 0) return 0;
    float ed = depth; int win = -1; v3 wn = { 0, 0, 0 };
    #pragma GCC unroll 3
    for (int i = 0; i < 3; ++i) {
        const v3 a = A->r[i];
        for (int j = 0; j < 3; ++j) {
            const v3 b = B->r[j]; v3 n = mk(b.z * a.y - b.y * a.z, b.x * a.z - b.z * a.x, b.y * a.x - b.x * a.y);
            if (TINY > dzyx(n, n)) continue;                 /* the edges are parallel */
            n = norm(n);
            float dep = 0.0f - fabsf(dzyx(d, n));
            /* the parts in the original's order: A's and B's by turns, without the two edges themselves */
#define PA(k) if (i != (k)) dep = dep + fabsf(dzyx(A->s[k], n))
#define PB(k) if (j != (k)) dep = dep + fabsf(dzyx(B->s[k], n))
            PA(0); PB(0); PA(1); PB(1); PA(2); PB(2);
#undef PA
#undef PB
            if (0.0f > dep) return 0;
            if (ed > dep) { ed = dep; if (dep > 0.0f) { win = 3 * i + j; wn = n; } }
        }
    }
    if (win >= 0) {
        const int i = win / 3, j = win % 3; edge E; v3 pa = A->p, pb = B->p, n = wn;
        if (0.0f > dzyx(d, n)) n = neg(n);
        for (int k = 0; k < 3; ++k) {
            if (k != i) pa = 0.0f > dzyx(A->s[k], n) ? sub(pa, A->s[k]) : add(A->s[k], pa);
            if (k != j) pb = 0.0f > dzyx(B->s[k], n) ? add(pb, B->s[k]) : sub(pb, B->s[k]);
        }
        E.e[0] = add(A->s[i], pa); E.e[1] = sub(pa, A->s[i]); E.e[2] = add(B->s[j], pb); E.e[3] = sub(pb, B->s[j]);
        if (nearest(&E, o)) { o->n = neg(n); o->two = 1; return 1; }
    }
    if (best > 5) return 0;
    if (best < 3) face_point(o, B, A, best, 1); else face_point(o, A, B, best - 3, 0);
    o->depth = depth;
    return 1;
}

/* ---- box and cylinder: 0x29580 with 0x29240, 0x29C10, 0x29D90, 0x2A220, 0x2AA90, 0x2B720, 0x2AE90 ----------------------------- */
#define TAKE(o, dep) ((o)->depth > (dep))
/* the way to a cylinder's rim along n: its axis turned out of n, as long as its radius. 0: n runs along the axis */
INL int rim(v3 *t, const cyl *q, const v3 n, const double c)
{
    if (!(1.0 - fabs(c) > (double)EPS) || BX_MUT(8)) return 0;
    *t = mul(norm(add(mul(q->a, (float)c), n)), q->rad);
    return 1;
}
static int box_faces_cyl(res *restrict o, const box *restrict X, const cyl *restrict q)          /* 0x29D90 x 3 */
{
    const v3 d = sub(q->c, X->p);
    for (int k = 0; k < 3; ++k) {
        v3 n = X->r[k], t = { 0, 0, 0 }; const float dot = dzyx(n, d); const int f = 0.0f > dot; if (f) n = neg(n);
        float dep = X->e[k] + (f ? dot : 0.0f - dot), w = BX_PAD; const float s = dzyx(q->h, n);
        dep = dep + fabsf(s);
        const double c = -(((double)n.x * q->a.x + (double)n.z * q->a.z) + (double)n.y * q->a.y); float s2 = 0.0f; const int r = rim(&t, q, n, c);
        if (r) { s2 = dzyx(t, n); dep = dep + fabsf(s2); }
        if (0.0f > dep) return 0;
        if (TAKE(o, dep)) {
            v3 p = 0.0f > s ? add(q->c, q->h) : sub(q->c, q->h);
            if (r) p = 0.0f > s2 ? add(t, p) : sub(p, t);
            o->depth = dep; o->hit = 1; o->p0 = p; o->w0 = w; o->n = neg(n);
        }
    }
    return 1;
}
static int box_side_cyl(res *restrict o, const v3 *restrict L, const v3 pos, const v3 *restrict S, const cyl *restrict q)   /* 0x2A220 */
{
    (void)L;
    if (EPS > fabsf(pos.x) && EPS > fabsf(pos.z)) return 1;
    v3 t = norm(mk(pos.x, 0.0f, pos.z)), p = pos;
    float dep = (0.0f - ((t.z * pos.z + pos.x * t.x) + t.y * 0.0f)) + q->rad;
    for (int m = 0; m < 3; ++m) { const float s = dzyx(S[m], t); dep = dep + fabsf(s); p = 0.0f > s ? add(S[m], p) : sub(p, S[m]); }
    if (0.0f > dep) return 0;
    const float r2 = p.z * p.z + p.x * p.x;
    if (q->rad * q->rad > r2 && q->hh > fab(p.y)) {
        const float r = (float)sqrt((double)r2), dd = q->rad - r;
        if (TAKE(o, dd)) {
            o->p0 = p; o->w0 = BX_PAD; o->depth = dd; o->hit = 1;
            if (fab(r) > EPS) { o->n = norm(mk(p.x, 0.0f, p.z)); o->local = 1; } else o->n = mk(0.0f, 1.0f, 0.0f);     /* (local not set: as the game) */
        }
    }
    { const double inv = 1.0 / sqrt((double)p.z * p.z + (double)p.x * p.x); t = mk((float)(p.x * inv), (float)(0.0 * inv), (float)(p.z * inv)); }
    dep = (0.0f - dzyx(pos, t)) + q->rad;
    for (int m = 0; m < 3; ++m) dep = dep + fabsf(dzyx(S[m], t));
    return !(0.0f > dep);
}
static int box_caps_cyl(res *restrict o, const v3 pos, const v3 *restrict S, const cyl *restrict q)      /* 0x2AA90 */
{
    const int below = 0.0f > pos.y; v3 p = pos; float dep = q->hh + (below ? pos.y : pos.y * -1.0f);
    for (int m = 0; m < 3; ++m) { const float s = S[m].y; dep = dep + fabsf(s); p = 0.0f > s ? add(p, S[m]) : sub(p, S[m]); }
    if (0.0f > dep) return 0;
    if (TAKE(o, dep)) { o->p0 = p; o->w0 = BX_PAD; o->n = mk(0.0f, below ? -1.0f : 1.0f, 0.0f); o->depth = dep; o->hit = 1; o->local = 1; }
    return 1;
}
static int box_edges_rim(res *restrict o, const v3 *restrict L, const v3 pos, const v3 *restrict S, const cyl *restrict q)   /* 0x2B720 x 3 */
{
    for (int k = 0; k < 3; ++k) {
        const v3 r = L[k], v = mk(r.z - 0.0f * r.y, 0.0f * r.x - r.z * 0.0f, r.y * 0.0f - r.x);
        if (TINY > dxzy(v, v)) continue;
        v3 n = norm(mk(v.y * r.z - v.z * r.y, v.z * r.x - r.z * v.x, r.y * v.x - v.y * r.x));
        const float dot = dxzy(pos, n); float dep; if (0.0f > dot) { n = neg(n); dep = dot; } else dep = 0.0f - dot;
        const v3 g = mul(norm(mk(v.z - v.y * 0.0f, 0.0f * v.x - v.z * 0.0f, v.y * 0.0f - v.x)), q->rad), u = mk(0.0f * q->hh, q->hh, 0.0f * q->hh);
        const float s = dxzy(g, n), s2 = dzyx(n, u); const v3 f = 0.0f > s ? neg(g) : g;
        dep = dep + fabsf(s); dep = dep + fabsf(s2);
        for (int m = 0; m < 3; ++m) if (m != k) dep = dep + fabsf(dxzy(S[m], n));
        if (0.0f > dep) return 0;
        if (TAKE(o, dep)) {
            o->depth = dep;
            if (dep > 0.0f) { o->p0 = o->p1 = 0.0f > s2 ? sub(f, g) : add(g, f); o->w0 = o->w1 = 0.0f; o->n = n; o->hit = 1; o->local = 1; }   /* (g, not the height: as the game) */
        }
    }
    return 1;
}
/* 0x2AE90 x 3: the box's edges against the side. -1 apart, 0 nothing nearer, 1 E is the nearest */
static int box_edges_side(edge *restrict E, float ed, const v3 *restrict L, const v3 pos, const v3 *restrict S, const cyl *restrict q)
{
    int win = -1; v3 wn = { 0, 0, 0 };
    for (int k = 0; k < 3; ++k) {
        const v3 r = L[k]; const float a1 = k == 0 ? r.y : k == 1 ? r.z : r.x, a2 = k == 0 ? r.z : k == 1 ? r.x : r.y;
        if (EPS > fabsf(a1) && EPS > fabsf(a2)) continue;
        v3 n = mk(r.z - 0.0f * r.y, 0.0f * r.x - r.z * 0.0f, r.y * 0.0f - r.x);
        if (TINY > dzyx(n, n)) continue;
        n = norm(n);
        const float dot = dzyx(n, pos); float dep; if (0.0f > dot) { n = neg(n); dep = dot; } else dep = 0.0f - dot;
        dep = q->rad + dep;
        for (int m = 0; m < 3; ++m) if (m != k) dep = dep + fabsf(dzyx(S[m], n));
        if (0.0f > dep) return -1;
        if (ed > dep) { ed = dep; if (dep > 0.0f) { win = k; wn = n; } }
    }
    if (win < 0) return 0;
    { v3 p = pos; const v3 g = mul(wn, q->rad);
      for (int m = 0; m < 3; ++m) if (m != win) p = 0.0f > dzyx(S[m], wn) ? add(S[m], p) : sub(p, S[m]);
      E->e[0] = mk(g.x, q->hh, g.z); E->e[1] = mk(g.x, 0.0f - q->hh, g.z); E->e[2] = add(p, S[win]); E->e[3] = sub(p, S[win]); E->n = wn; }
    return 1;
}
/* (v, 1) through a matrix: 0x2A6020, in double */
INL v3 through(const m43 *M, v3 v)
{
    v3 r; float *const o = &r.x; const double x = v.x, y = v.y, z = v.z;
    #pragma GCC unroll 3
    for (int j = 0; j < 3; ++j) o[j] = (float)(((x * (double)M->m[j] + y * (double)M->m[3 + j]) + z * (double)M->m[6 + j]) + (double)M->m[9 + j]);
    return r;
}
static int box_cyl(const m43 *restrict MB, const bf *restrict be, const m43 *restrict MC, const bf *restrict ce, res *restrict o)
{
    box X; cyl q; m43 L; v3 S[3], lr[3]; edge E;
    mk_box(&X, MB, be); mk_cyl(&q, MC, ce);
    o->depth = FAR; o->hit = o->two = o->local = 0; o->p0 = o->p1 = o->n = mk(0.0f, 0.0f, 0.0f); o->w0 = o->w1 = BX_PAD;
    if (!box_faces_cyl(o, &X, &q)) return 0;
    {   /* 0x29240: the box in the cylinder's own space (MB x the inverse of MC) */
        bf a[16], v[16]; const float *const m = MC->m; const float tx = m[9], ty = m[10], tz = m[11];
        for (int i = 0; i < 4; ++i) { a[4 * i] = MB->m[3 * i]; a[4 * i + 1] = MB->m[3 * i + 1]; a[4 * i + 2] = MB->m[3 * i + 2]; a[4 * i + 3] = i == 3 ? 1.0f : 0.0f; }
        for (int i = 0; i < 3; ++i) {
            v[4 * i] = m[i]; v[4 * i + 1] = m[3 + i]; v[4 * i + 2] = m[6 + i]; v[4 * i + 3] = 0.0f;
        }
        for (int j = 0; j < 3; ++j) v[12 + j] = ((v[8 + j] * tz + v[4 + j] * ty) + v[j] * tx) * -1.0f;
        v[15] = 1.0f;
        m_mul(&L, a, v);
    }
    #pragma GCC unroll 3
    for (int k = 0; k < 3; ++k) { lr[k] = ROW(&L, k); S[k] = mul(lr[k], X.e[k]); }
    const v3 pos = ROW(&L, 3);
    if (!box_side_cyl(o, lr, pos, S, &q) || !box_caps_cyl(o, pos, S, &q) || !box_edges_rim(o, lr, pos, S, &q)) return 0;
    {
        const int e = box_edges_side(&E, o->hit ? o->depth : FAR, lr, pos, S, &q);
        if (e < 0) return 0;
        if (e) { if (nearest(&E, o)) { o->n = E.n; o->two = 1; o->local = 1; } }
        else if (!o->hit) return 0;
    }
    if (!o->local) { o->p1 = o->p0; o->w1 = o->w0; return 1; }
    o->n = sub(through(MC, o->n), q.c); o->p0 = through(MC, o->p0); o->w0 = 0.0f;
    o->p1 = o->two ? through(MC, o->p1) : o->p0; o->w1 = 0.0f;
    return 1;
}

/* ---- two cylinders: 0x30010 with 0x30290, 0x303C0, 0x30AC0, 0x31100 ----------------------------------------------------------- */
typedef struct { v3 p, n; float wp, wn, depth; int hit; } cap;
static int cyl_axes(const cyl *restrict P, const cyl *restrict Q, res *restrict o, edge *restrict E)     /* 0x303C0: the two axes' common normal. 0 apart */
{
    v3 n = mk(Q->h.z * P->h.y - Q->h.y * P->h.z, Q->h.x * P->h.z - Q->h.z * P->h.x, Q->h.y * P->h.x - Q->h.x * P->h.y);
    if (TINY > dzyx(n, n)) {                                 /* side by side: the distance of the axes */
        const v3 a = sub(P->c, mul(P->a, dzyx(P->c, P->a))), b = sub(Q->c, mul(Q->a, dzyx(Q->c, Q->a))), d = sub(a, b); const double x = d.x, y = d.y, z = d.z;
        return !(sqrt((z * z + y * y) + x * x) >= (double)P->rad + (double)Q->rad);
    }
    n = norm(n);
    const float dot = dzyx(sub(Q->c, P->c), n); float dep; if (0.0f > dot) { n = neg(n); dep = dot; } else dep = 0.0f - dot;
    dep = P->rad + dep; dep = dep + Q->rad;
    if (0.0f > dep) return 0;
    if (TAKE(o, dep)) {
        const v3 a = add(P->c, mul(n, P->rad)), b = sub(Q->c, mul(n, Q->rad));
        o->depth = dep; o->hit = o->two = 1; o->n = n;
        E->e[0] = add(a, P->h); E->e[1] = sub(a, P->h); E->e[2] = add(Q->h, b); E->e[3] = sub(b, Q->h);
    }
    return 1;
}
static int cyl_cap(const cyl *restrict P, const cyl *restrict Q, cap *restrict o, const int turn)       /* 0x30AC0: Q's flat ends */
{
    const v3 d = sub(P->c, Q->c); v3 n = Q->a, p, t; const float dot = dzyx(d, n); float dep;
    if (0.0f > dot) { n = neg(n); dep = dot; } else dep = 0.0f - dot;
    dep = Q->hh + dep;
    { const float s = dzyx(P->h, n); dep = dep + fabsf(s); p = 0.0f > s ? add(P->h, P->c) : sub(P->c, P->h); }
    if (!rim(&t, P, n, -(((double)n.z * P->a.z + (double)n.y * P->a.y) + (double)n.x * P->a.x))) {
        t = sub(d, mul(P->a, dzyx(P->a, d)));
        t = TINY > dzyx(t, t) ? mk(0.0f, 0.0f, 0.0f) : mul(norm(t), P->rad);
    }
    { const float s = dzyx(t, n); dep = dep + fabsf(s); p = 0.0f > s ? add(t, p) : sub(p, t); }
    if (0.0f > dep) return 0;
    if (TAKE(o, dep)) { o->depth = dep; o->hit = 1; o->p = p; o->wp = BX_PAD; o->n = turn ? neg(n) : n; o->wn = 0.0f; }
    return 1;
}
static int cyl_side(const cyl *restrict P, const cyl *restrict Q, cap *restrict o, const int turn)      /* 0x31100: Q's round side */
{
    const v3 d = sub(P->c, Q->c), g = mul(Q->a, dxyz(Q->a, d)); v3 v = sub(d, g), p, t; float dep;
    if (TINY > dzyx(g, g)) return 1;
    if (!(TINY > dzyx(v, v))) v = norm(v);
    const float dot = (v.y * d.y + v.z * d.z) + v.x * d.x; if (0.0f > dot) { v = neg(v); dep = dot; } else dep = 0.0f - dot;
    dep = Q->rad + dep;
    { const float s = dzyx(P->h, v); dep = dep + fabsf(s); p = 0.0f > s ? add(P->h, P->c) : sub(P->c, P->h); }
    t = sub(d, mul(P->a, (d.y * P->a.y + d.z * P->a.z) + P->a.x * d.x));
    t = TINY > dzyx(t, t) ? mk(0.0f, 0.0f, 0.0f) : mul(norm(t), P->rad);
    { const float s = dzyx(t, v); dep = dep + fabsf(s); p = 0.0f > s ? add(t, p) : sub(p, t); }
    if (0.0f > dep) return 0;
    v3 w = sub(p, Q->c); w = sub(w, mul(Q->a, dxyz(Q->a, w)));
    { const double x = w.x, y = w.y, z = w.z; const float len = (float)sqrt((x * x + z * z) + y * y);
      if (len > Q->rad) return 1;
      if (TAKE(o, len)) { o->depth = len; o->hit = 1; o->p = p; o->wp = BX_PAD; o->n = turn ? neg(v) : v; o->wn = turn ? 0.0f : BX_PAD; } }
    return 1;
}
static int cyl_cyl(const m43 *MA, const bf *ae, const m43 *MB, const bf *be, res *restrict o, float *wn)
{
    cyl A, B; cap k; edge E; mk_cyl(&A, MA, ae); mk_cyl(&B, MB, be);
    k.depth = o->depth = FAR; k.hit = o->hit = o->two = 0; *wn = 0.0f;
    if (!cyl_axes(&A, &B, o, &E) || !cyl_cap(&B, &A, &k, 1) || !cyl_cap(&A, &B, &k, 0) || !cyl_side(&B, &A, &k, 1) || !cyl_side(&A, &B, &k, 0)) return 0;
    if (!(o->depth > k.depth) && o->two) { const v3 n = neg(o->n); if (nearest(&E, o)) { o->n = n; return 1; } }
    if (!k.hit) return 0;
    o->p0 = o->p1 = k.p; o->w0 = o->w1 = k.wp; o->n = k.n; *wn = k.wn; o->depth = k.depth; o->two = 0;
    return 1;
}

/* ---- a sphere: 0x2C780 (sphere), 0x2C9E0 (box), 0x2D7C0 (cylinder) ----------------------------------------------------------------- */
typedef struct { v3 p, q, n; float wp, wn, depth; } hit;    /* the points on the first and the second, the normal */
/* a point in a shape's own space: (p, 1) x the inverse. The inverse's last row is summed another way for a box */
INL v3 into(const m43 *M, const v3 p, const int isbox)
{
    v3 r; float *const o = &r.x; const v3 t = ROW(M, 3); const double x = p.x, y = p.y, z = p.z;
    #pragma GCC unroll 3
    for (int j = 0; j < 3; ++j) {
        const v3 a = ROW(M, j); const float b = (isbox && j == 0 ? dxyz(a, t) : isbox && j == 1 ? dxzy(a, t) : dzyx(a, t)) * -1.0f;
        o[j] = (float)((z * (double)a.z + x * (double)a.x) + (y * (double)a.y + (double)b));
    }
    return r;
}
static int box_sphere(const m43 *restrict M, const bf *restrict be, const m43 *restrict MS, float r, hit *restrict h)
{
    const v3 mid = ROW(MS, 3), cv = into(M, mid, 1); const float c[3] = { cv.x, cv.y, cv.z }; float sg[3], a[3], d[3]; int k, mode;
    #pragma GCC unroll 3
    for (int i = 0; i < 3; ++i) { sg[i] = 0.0f > c[i] ? -1.0f : 1.0f; a[i] = sg[i] * c[i]; d[i] = a[i] - be[i]; }
    /* out of the box on: at most one side: a face (k); two: an edge (along k); three: a corner */
    { const int ox = !(0.0f >= d[0]), oy = !(0.0f >= d[1]), oz = !(0.0f >= d[2]);
      if (!oy) { if (!oz) { mode = 0; k = 0; } else if (!ox) { mode = 0; k = 2; } else { mode = 1; k = 1; } }
      else if (!oz) { if (!ox) { mode = 0; k = 1; } else { mode = 1; k = 2; } }
      else if (!ox) { mode = 1; k = 0; } else { mode = 2; k = 0; } }
    if (!mode) {
        const float dep = (be[k] + r) - a[k]; if (!(dep > 0.0f)) return 0;
        h->depth = dep; h->n = mul(ROW(M, k), sg[k] * -1.0f); h->wn = 0.0f; h->p = h->q = sub(mid, mul(h->n, r)); h->wp = 0.0f;
        return 1;
    }
    {
        float v[3] = { be[0] * sg[0], be[1] * sg[1], be[2] * sg[2] }; if (mode == 1) v[k] = c[k];
        const v3 q = sub(mk(v[0], v[1], v[2]), cv); const double x = q.x, y = q.y, z = q.z, l = sqrt((z * z + y * y) + x * x); const float len = (float)l, dep = r - len;
        if ((double)EPS > l || !(dep > 0.0f)) return 0;
        const v3 n = mul(q, 1.0f / len); const float *const m = M->m;
        h->depth = dep; h->n = mk((m[3] * n.y + m[6] * n.z) + m[0] * n.x, (m[4] * n.y + m[7] * n.z) + m[1] * n.x, (m[5] * n.y + m[8] * n.z) + m[2] * n.x); h->wn = BX_PAD;
        h->p = h->q = add(mid, mul(h->n, r)); h->wp = BX_PAD;
    }
    return 1;
}
static int cyl_sphere(const m43 *restrict M, const bf *restrict ce, const m43 *restrict MS, float r, hit *restrict h)
{
    const v3 mid = ROW(MS, 3), c = into(M, mid, 0); const float rad = ce[0], hh = ce[1], sy = 0.0f > c.y ? -1.0f : 1.0f, y = c.y * sy, dcap = (hh + r) - y, r2 = c.x * c.x + c.z * c.z;
    v3 n; float by; h->wp = h->wn = BX_PAD;
    const double rd = sqrt((double)r2); const float rho = (float)rd;
    if (EPS >= r2 || (double)EPS >= rd) {                    /* on the axis: the flat end, whatever the depth */
        h->depth = dcap; h->n = mul(ROW(M, 1), sy * -1.0f); h->wn = 0.0f; h->p = h->q = add(mul(h->n, r), mid); h->wp = 0.0f;
        return 1;
    }
    if (hh >= y) {
        const float drad = (rad + r) - rho; if (!(drad > 0.0f)) return 0;
        if (drad > dcap) goto end;
        h->depth = drad; n = mk(c.x, 0.0f, c.z); by = rho * -1.0f;
    } else if (rad >= rho) {
        if (!(dcap > 0.0f)) return 0;
end:    h->depth = dcap; h->n = mul(ROW(M, 1), sy * -1.0f); h->p = h->q = add(mid, mul(h->n, r));
        return 1;
    } else {                                                 /* past the end and past the side: the rim */
        const float a = y - hh, b = rho - rad, q2 = a * a + b * b; if (!(r * r > q2)) return 0;
        const double qd = sqrt((double)q2); const float qf = (float)qd;
        if (!((double)EPS < qd)) { h->depth = r; n = c; by = (float)(sqrt((double)y * y + (double)r2) * -1.0); }
        else {
            if (!(r > qf)) return 0;
            const float k = (1.0f / rho) * rad;
            h->depth = r - qf; n = sub(c, mk(k * c.x, hh * sy, k * c.z)); by = qf * -1.0f;
        }
    }
    n = mul(n, 1.0f / by);
    { const float *const m = M->m; h->n = mk((m[0] * n.x + n.y * m[3]) + n.z * m[6], (m[1] * n.x + n.y * m[4]) + n.z * m[7], (m[2] * n.x + n.y * m[5]) + n.z * m[8]); }
    h->p = h->q = add(mid, mul(h->n, r));
    return 1;
}
/* 0x2C780. The depth is stored whether they touch or not */
static int sphere_sphere(const m43 *restrict MA, float ra, const m43 *restrict MB, float rb, hit *restrict h)
{
    const v3 a = ROW(MA, 3), b = ROW(MB, 3), d = sub(a, b); const double x = d.x, y = d.y, z = d.z; const float len = (float)sqrt((z * z + y * y) + x * x);
    h->depth = (ra + rb) - len; if (0.0f >= h->depth) return 0;
    h->n = mul(d, 1.0f / len); h->p = sub(a, mul(h->n, ra)); h->q = add(mul(h->n, rb), b); h->wp = h->wn = BX_PAD;
    return 1;
}

/* ---- 0x188F0: one pair of shapes into a record -------------------------------------------------------------------------------- */
typedef struct { const bf *s; m43 m; } shape;               /* the shape (60h bytes) and its place in the world */
#define KIND(s) (((const bu *)(s))[0x50 / 4] & 0xFFu)
static int pair(const shape *A, const shape *B, bf *R)
{
    res o; float wn = 0.0f; int ok; const uint32_t ka = KIND(A->s), kb = KIND(B->s);
    if (ka == 2u || kb == 2u) {
        hit h; const shape *const S = kb == 2u ? B : A, *const O = kb == 2u ? A : B;
        if (ka == kb) { ok = sphere_sphere(&A->m, A->s[0], &B->m, B->s[0], &h); R[12] = h.depth; }
        else ok = KIND(O->s) ? cyl_sphere(&O->m, O->s, &S->m, S->s[0], &h) : box_sphere(&O->m, O->s, &S->m, S->s[0], &h);
        if (ok) { st(R, h.p, h.wp); st(R + 4, h.q, h.wp); st(R + 8, h.n, h.wn); R[12] = h.depth; }
        ((bu *)R)[13] = (uint32_t)ok;
        if (ka == kb || ka != 2u) return ok;
        goto turned;
    }
    if (!ka && !kb) {
        box a, b; mk_box(&a, &A->m, A->s); mk_box(&b, &B->m, B->s); ok = box_box(&a, &b, &o);
        if (ok && !o.two) { o.p1 = o.p0; o.w1 = o.w0; }
    } else if (ka && kb) ok = cyl_cyl(&A->m, A->s, &B->m, B->s, &o, &wn);
    else ok = ka ? box_cyl(&B->m, B->s, &A->m, A->s, &o) : box_cyl(&A->m, A->s, &B->m, B->s, &o);
    if (ok) { st(R, o.p0, o.w0); st(R + 4, o.p1, o.w1); st(R + 8, o.n, wn); R[12] = o.depth; }
    ((bu *)R)[13] = (uint32_t)ok;
    if (ka && !kb) {
turned:;                                                     /* 0x1895C: tested the other way round: the record turned, touching or not */
        bu *const u = (bu *)R; uint32_t t;
        st(R + 8, neg(ld(R + 8)), 0.0f);
#define SWP(i, j) (t = u[i], u[i] = u[j], u[j] = t)
        SWP(14, 15); SWP(18, 19); SWP(20, 21); SWP(0, 4); SWP(1, 5); SWP(2, 6); SWP(3, 7);
#undef SWP
    }
    return ok;
}

/* ---- 0x18450 -------------------------------------------------------------------------------------------------------------------- */
#define ROOT(k, ok) do { if (!(ok)) { ++dpl_boxes_back[k]; return 0; } ++dpl_boxes_n[k]; } while (0)
/* the body's shapes: *n of them at *s; 0: not for this file */
static int shapes(xctx *c, const bf *body, uint32_t list, const bf **s, uint32_t *n)
{
    if (!bx_run(c, list, 8u)) return 0;
    const bu *const l = (const bu *)bx_p(c, list); *n = l[0]; if (!*n) return 1;
    if (*n > BX_MAX || !bx_run(c, l[1], 0x60u * *n) || !last_col(body + 4)) return 0;
    *s = bx_p(c, l[1]);
    for (uint32_t i = 0; i < *n; ++i) if (KIND(*s + 24u * i) > 2u || !last_col(*s + 24u * i + 4)) return 0;
    return 1;
}
#define OFF(s) (((const bu *)(s))[0x50 / 4] >> 31)
#define U_IS0(b) (((const bu *)(b))[0] == 0u)       /* a moving body: its place is at +80h, else +40h */
#define MAT(s) ((uint32_t)((const uint8_t *)(s))[0x51])
/* the two bodies into the record at 0x3F13F0. 0: given back, nothing written */
static int test(xctx *c, uint32_t aa, uint32_t ba)
{
    DPL_LOCAL_BASES(c);
    uint32_t na = 0, nb = 0; const bf *A, *B, *sa = NULL, *sb = NULL; int ok = bx_run(c, aa, 0xC0u) && bx_run(c, ba, 0xC0u);
    if (ok) {
        A = bx_p(c, aa); B = bx_p(c, ba); const uint32_t la = ((const bu *)A)[3], lb = ((const bu *)B)[3];
        ok = !la || !lb || (shapes(c, A, la, &sa, &na) && shapes(c, B, lb, &sb, &nb));
    }
    ROOT(BX_18450, ok);
    bf *const R = (bf *)X_GWN(0x3F13F0u, 0xC0u), *const R2 = R + 24; bu *const U = (bu *)R;
    if (!na || !nb || (na == 1u && OFF(sa)) || (nb == 1u && OFF(sb))) { U[13] = 0u; goto out; }
    {
        shape a, b[BX_MAX]; uint32_t made = 0; uint32_t mata, matb;
        a.s = sa; m_mul(&a.m, sa + 4, A + 4); b[0].s = sb; m_mul(&b[0].m, sb + 4, B + 4);
        if (!pair(&a, &b[0], R)) { if (!U[13]) goto out; }
        if (na == 1u && nb == 1u) { mata = MAT(sa); matb = MAT(sb); }
        else {
            bf *t = R; if (nb == 1u) made = 1u;
            for (uint32_t i = na > 1u; i < na; ++i) {
                if (OFF(sa + 24u * i)) continue;
                if (i) { a.s = sa + 24u * i; m_mul(&a.m, a.s + 4, A + 4); }
                for (uint32_t j = nb > 1u; j < nb; ++j) {
                    if (OFF(sb + 24u * j)) continue;
                    if (!(made >> j & 1u)) { b[j].s = sb + 24u * j; m_mul(&b[j].m, b[j].s + 4, B + 4); made |= 1u << j; }
                    if (!pair(&a, &b[j], t)) continue;
                    if (t == R) { U[16] = i; U[17] = j; t = R2; }
                    else if (BX_MUT(1) ? t[12] >= R[12] : t[12] > R[12]) { R[12] = t[12]; U[16] = i; U[17] = j; memcpy(R, t, 48); }
                }
            }
            if (t == R) goto out;
            { const uint32_t i = U[16], j = U[17]; U[22] = i; U[23] = j; mata = MAT(sa + 24u * i); matb = MAT(sb + 24u * j); }
        }
        U[16] = mata;
        const bf *const oa = A + (U_IS0(A) ? 32 : 16), *const ob = B + (U_IS0(B) ? 32 : 16);
        R[0] = R[0] - oa[0]; R[1] = R[1] - oa[1]; R[2] = R[2] - oa[2]; R[4] = R[4] - ob[0]; R[5] = R[5] - ob[1]; R[6] = R[6] - ob[2]; U[17] = matb;
    }
out:
    return 1;
}
int bx_18450(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], rec = c->r[0];
    if ((e & 3u) || !test(c, DPL_SM32(e + 4u), DPL_SM32(e + 8u))) return 0;
    X_W32(rec) = 0x3F13F0u; c->r[0] = 0xFFFFFFFFu; c->r[4] = e + 0xCu;
    return 1;
}
/* for the walk: 1 they touch, 0 not (or not deeper than 1e-5), -1 the typed body has to do it */
static int shape_test(xctx *c, uint32_t aa, uint32_t ba)
{
    DPL_LOCAL_BASES(c);
    if (!test(c, aa, ba)) return -1;
    { const bf *const R = (const bf *)X_G(0x3F13F0u); return ((const bu *)R)[13] != 0u && R[12] > EPS; }
}

/* ==== the pairs: which bodies are looked at (0x178C0) and what is near them (0x1B5B0) ===========================================
 * After M6's natives (dpl_m6_pairs_hle.c, M6-17), without the stack words and registers those keep for the old narrow phase: here nothing reads them.
 * The manager CM: +4 / +8 the city's cells, +24h the mesh bodies' list, +32C0h the static pairs, +32C8h ten extra pairs, +33ECh.. where the walk is.
 * A pair: +0 A, +4 B (or a thing's id), +8 owner, +0Ch kind, +0Eh how many steps to leave it alone. */
typedef uint16_t __attribute__((may_alias)) bh;
#define IN1(a, n) (((a) & 4095u) <= 4096u - (n))
#define HU(o) (*(bu *)(H + ((o) - 0x32C0u)))
#define HW(o, v) do { HU(o) = (v); DPL_STAMP(H + ((o) - 0x32C0u), CM + (o)); } while (0)
#define T32(a, v) (DPL_SW32(a) = (v))
#define PRE(again, esp) do { if (again) { c->r[4] = (esp); X_PREEMPT(); } (again) = 1; } while (0)     /* (the callback runs below every live word) */
void f_00015420(xctx *c); void f_0001AA00(xctx *c); void f_0001AAB0(xctx *c); void f_0001AB50(xctx *c); void f_0001AB90(xctx *c); void f_0001ADA0(xctx *c); void f_0001AF90(xctx *c); void f_0001CFF0(xctx *c); void f_0001D0E0(xctx *c);
void f_00028EB0(xctx *c); void f_000319F0(xctx *c); void f_0003F140(xctx *c);
void xv_hle_DplNp1E160(xctx *c); void xv_hle_DplNp1E1C0(xctx *c); void xv_hle_DplNp1E320(xctx *c);
#if defined(XH_HARNESS)
#define BX_CALL(a, f) do { const uint32_t was_ = xv_cur_fn; xv_cur_fn = 0x80000000u | (a); f(c); xv_cur_fn = was_; } while (0)
#else
#define BX_CALL(a, f) XV_HLE_CALL(a, f)
#endif

/* 0x1B710 until a pair is due (0: no more): every pair passed on the way counts down by one */
static __attribute__((noinline)) uint32_t next_pair(xctx *restrict c, uint8_t *restrict H, const uint32_t E, const uint32_t CM)
{
    DPL_LOCAL_BASES(c);
    uint32_t pair = 0u, at = HU(0x33ECu), idx = HU(0x33F0u), cur = HU(0x33F4u);
    /* a run of pairs in one page: count down until one is at 0 */
#define RUN(p, n) do { uint8_t *h = (uint8_t *)X_G((p) + 0xEu); i = 0u; do { const uint32_t v = *(bh *)h; if (BX_MUT(2) ? v <= 1u : !v) break; *(bh *)h = (uint16_t)(v - 1u); DPL_STAMP(h, (p) + 16u * i + 0xEu); h += 16; } while (++i < (n)); } while (0)
    if (at == 1u) {                                          /* the static pairs */
        const uint32_t cnt = HU(0x32C4u), list = HU(0x32C0u);
        while (idx != cnt) {
            const uint32_t p = list + 16u * idx; uint32_t n = IN1(p, 16u) ? (4096u - (p & 4095u)) >> 4 : 1u, i; if (n > cnt - idx) n = cnt - idx;
            RUN(p, n); idx += i;
            if (i < n) { ++idx; pair = p + 16u * i; goto out; }
        }
        cur = X_M32(CM + 0x24u); at = 2u; idx = 0u;
    }
    if (at == 2u) {                                          /* each mesh body's own, in pages of 32 */
        while (cur) {
            const uint32_t grid = X_M32(cur + 0x1Cu), lev = X_M32(grid), cnt = lev != ~0u ? X_M32(grid + 4u * lev + 0x6C4u) : 0u;
            if (lev == ~0u || (int32_t)idx >= (int32_t)cnt) { cur = X_M32(cur + 0x14u); idx = 0u; continue; }
            const uint32_t page = X_M32(grid + 4u * (uint32_t)((int32_t)idx >> 5) + 0x684u), p = page + 16u * (idx & 31u);
            if (!page) {                                     /* (the game would fetch one: its own function) */
                T32(E - 0x5Cu, CM); T32(E - 0x60u, E - 0x2Cu); T32(E - 0x58u, 0x1B785u);
                c->r[0] = idx; c->r[1] = cur; c->r[2] = 0u; c->r[3] = CM; c->r[4] = E - 0x58u; c->r[5] = 0u; c->r[6] = E - 0x2Cu; c->r[7] = grid; f_0001ADA0(c);
                ++idx; pair = DPL_SM32(E - 0x2Cu); const uint32_t v = X_M16(pair + 0xEu); if (v) { X_W16(pair + 0xEu) = (uint16_t)(v - 1u); pair = 0u; continue; }
                goto out;
            }
            uint32_t n = 32u - (idx & 31u), i; if (n > cnt - idx) n = cnt - idx;
            if (!IN1(p, 16u)) n = 1u; else { const uint32_t m = (4096u - (p & 4095u)) >> 4; if (n > m) n = m; }
            RUN(p, n); idx += i;
            if (i < n) { ++idx; pair = p + 16u * i; goto out; }
        }
        idx = 0u; X_W32(CM + 0x68u + 0x2EF0u) = X_M16(CM + 0x2F5Eu); at = 3u;
    }
    if (at == 3u || at == 4u) {                              /* the pairs of moving boxes: a record is filled for each; always due */
        const uint32_t a = CM + 0x68u, id = X_M32(a + 0x2EF0u);
        if (id) {
            const uint32_t q = a + 0x2EFCu, b = a + 6u * id, o = X_M32(X_M32(a + 4u) + 0xCu);
            X_W32(q) = X_M32((X_M8(b + 0x10u) << 5) + o); X_W16(q + 0xEu) = 0u; X_W32(q + 4u) = X_M32((X_M8(b + 0x11u) << 5) + o); X_W16(q + 0xCu) = 0u;
            X_W32(a + 0x2EF0u) = X_M16(a + 6u * (id + 3u)); at = 4u; pair = q; goto out;
        }
        if (at == 3u && (int32_t)HU(0x3368u) <= 0) { at = 0u; goto out; }
        at = 5u; idx = 0u;
    }
    if (at == 5u) {                                          /* up to ten from elsewhere */
        for (;;) {
            if ((int32_t)idx >= (int32_t)HU(0x3368u)) { idx = 0u; at = 0u; break; }
            const uint32_t o = 0x32C8u + 16u * idx, v = HU(o + 0xCu) >> 16; ++idx;
            if (!v) { pair = CM + o; break; }
            HW(o + 0xCu, HU(o + 0xCu) - 0x10000u);
        }
        goto out;
    }
    at = 0u;
out:
    HW(0x33ECu, at); HW(0x33F0u, idx); HW(0x33F4u, cur);
    return pair;
#undef RUN
}
/* 0x1AF90: a thing's shape when it is in the table and ready. ~0: the game's function has to build it. 0: it is on already */
INL uint32_t thing(DPL_BASES_PARAMS, const uint32_t tab, const uint32_t id, const uint32_t own)
{
    DPL_BASES_USED();
    const uint32_t k = X_M16(id + 2u);
    if (X_M32(X_M32(own + 8u) + 4u * (k >> 5)) >> (k & 31u) & 1u) return 0u;
    const uint32_t i = id % 0x101u; if (X_M32(tab + 4u * i + 0x8100u) != id) return ~0u;
    const uint32_t w = X_M32(X_M32(tab + 0x8508u)) + 4u * (i >> 5); X_W32(w) = X_M32(w) | 1u << (i & 31u);
    return (i << 7) + tab;
}
/* 0x1E320: do the two touch, and the answer to it. n: the call's esp (the arguments are written) */
static void meet(xctx *restrict c, const uint32_t n, const uint32_t A, const uint32_t B, const uint32_t W, const uint32_t pair, const uint32_t mat, const uint32_t both, const uint32_t type)
{
    DPL_LOCAL_BASES(c);
    const int t = shape_test(c, A, B);
    if (!t) return;                                          /* apart, or not deeper than 1e-5 */
    T32(n + 8u, both); T32(n + 4u, A); T32(n, 0x17B68u);
    c->r[0] = B; c->r[1] = type; c->r[2] = both; c->r[3] = B; c->r[4] = n; c->r[5] = pair; c->r[6] = W; c->r[7] = mat;
    if (t < 0 || !(both & 255u)) { BX_CALL(0x1E320u, xv_hle_DplNp1E320); return; }     /* (a shape for the typed body, or a pair that is only reported) */
    const uint32_t R = 0x3F13F0u, end = X_M32(X_M32(0x3F1388u) + 0x218u); if (X_M32(R + 0x40u) == end || X_M32(R + 0x44u) == end) return;
    T32(n - 4u, pair); T32(n - 8u, W);
    T32(n - 0xCu, 0x1E38Eu); c->r[4] = n - 0xCu; c->r[5] = A; c->r[6] = R; BX_CALL(0x1E160u, xv_hle_DplNp1E160);           /* the materials' figures into the record */
    T32(n - 0xCu, B); T32(n - 0x10u, A); T32(n - 0x14u, 0x1E397u); c->r[0] = R; c->r[3] = B; c->r[4] = n - 0x14u; BX_CALL(0x1E1C0u, xv_hle_DplNp1E1C0);
}
int bx_WALK(xctx *restrict c)                                /* 0x178C0(the world, the manager) */
{
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4], W = DPL_SM32(E + 4u), CM = DPL_SM32(E + 8u), keep[4] = { c->r[3], c->r[5], c->r[6], c->r[7] };
    ROOT(BX_WALK, !((E | CM) & 3u) && IN1(CM + 0x32C0u, 0x138u));
    uint8_t *const H = (uint8_t *)X_G(CM + 0x32C0u);
    HW(0x33F0u, 0u); HW(0x33ECu, 1u);
    int again = 0;
    for (uint32_t pair; (pair = next_pair(c, H, E, CM)) != 0u; ) {
        PRE(again, E - 0x3Cu);
        const uint32_t kind = X_M16(pair + 0xCu), k2 = (kind & 3u) == 2u, A = X_M32(pair); uint32_t B = X_M32(pair + 4u);
        if (k2) {
            const uint32_t own = X_M32(pair + 8u), tab = X_M32(CM + 0x32BCu), id = B;
            B = thing(DPL_BASES, tab, id, own);
            if (B == ~0u) {
                T32(E - 0x40u, kind >> 2 & 1u); T32(E - 0x44u, CM); T32(E - 0x48u, own); T32(E - 0x4Cu, id); T32(E - 0x50u, tab); T32(E - 0x54u, 0x1791Eu);
                c->r[0] = tab; c->r[1] = own; c->r[2] = id; c->r[3] = CM; c->r[4] = E - 0x54u; c->r[5] = pair; c->r[6] = E - 0x2Cu; c->r[7] = CM; f_0001AF90(c); B = c->r[0];
            }
        }
        if (!B || !A) continue;
        bu ta[0x74 / 4], tb[0x74 / 4]; const bf *ah, *bh_;
        if (IN1(A, 0x74u) && !(A & 3u)) ah = (const bf *)X_G(A); else { for (uint32_t o = 0; o < 0x74u; o += 4u) ta[o >> 2] = o && o < 0x50u ? 0u : X_M32(A + o); ah = (const bf *)ta; }
        if (IN1(B, 0x74u) && !(B & 3u)) bh_ = (const bf *)X_G(B); else { for (uint32_t o = 0; o < 0x74u; o += 4u) tb[o >> 2] = o && o < 0x50u ? 0u : X_M32(B + o); bh_ = (const bf *)tb; }
#define AF(o) ah[(o) / 4]
#define BF(o) bh_[(o) / 4]
#define AU(o) ((const bu *)ah)[(o) / 4]
#define BU(o) ((const bu *)bh_)[(o) / 4]
        if (AU(0) != 1u) {                                   /* two parts of one thing do not meet */
            const uint32_t oa = X_M32(A + 0x1D8u);
            if (oa && BU(0) != 1u) { const uint32_t ob = X_M32(B + 0x1D8u); if (ob && X_M32(oa + 0x324u) == X_M32(ob + 0x324u)) continue; }
        }
        if (AF(0x50) > BF(0x60) || BF(0x50) > AF(0x60) || AF(0x54) > BF(0x64) || BF(0x54) > AF(0x64) || AF(0x58) > BF(0x68) || BF(0x58) > AF(0x68)) {
            uint32_t left = 0u;                              /* the boxes are apart: for how long, at most? */
            if (k2) {
                uint32_t v = A + 0x90u;
                if (AU(0) != 1u) {                           /* 0x15420: where the body's speed is */
                    const uint32_t o = X_M32(A + 0x1D8u);
                    if (o && X_M32(o + 0x330u)) { T32(E - 0x40u, 0x179DEu); c->r[0] = B; c->r[1] = A; c->r[3] = A; c->r[4] = E - 0x40u; c->r[5] = pair; f_00015420(c); v = c->r[0]; }
                }
                const float vx = X_MF32(v), vy = X_MF32(v + 4u), vz = X_MF32(v + 8u);
                if (X_MF32(0x2FCC9Cu) > (vx * vx + vy * vy) + vz * vz) {
                    float m = 0.0f;                          /* slow enough: not before the widest gap can have closed */
                    #pragma GCC unroll 3
                    for (uint32_t o = 0u; o < 12u; o += 4u) { const float g = BF(0x50u + o) - AF(0x50u + o) > 0.0f ? BF(0x50u + o) - AF(0x60u + o) : AF(0x50u + o) - BF(0x60u + o); if (!(m > g) || BX_MUT(7)) m = g; }
                    const double q = (double)m / ((double)X_MF32(W + 0x1F4u) * (double)X_MF32(0x2FCC98u));
                    left = q > -2147483648.0 && q < 2147483648.0 ? (uint32_t)(int32_t)q : q >= -9223372036854775808.0 && q < 9223372036854775808.0 ? (uint32_t)(int64_t)q : 0u;
                }
            } else if (AU(0) != 1u) {                        /* (0x15420 is called for these too: it leaves the turned speed at 0x3F13D0) */
                const uint32_t o = X_M32(A + 0x1D8u);
                if (o && X_M32(o + 0x330u)) { T32(E - 0x40u, 0x179DEu); c->r[0] = B; c->r[1] = A; c->r[3] = A; c->r[4] = E - 0x40u; c->r[5] = pair; f_00015420(c); }
            }
            X_W16(pair + 0xEu) = (uint16_t)left; continue;
        }
        { const uint32_t type = X_M32(W + 4u * (16u * AU(0x70) + BU(0x70)) + 0x21Cu); if (type) meet(c, E - 0x48u, A, B, W, pair, X_M32(W + 0x214u), type == 2u, type); }
#undef AF
#undef BF
#undef AU
#undef BU
    }
    c->r[0] = 0u; c->r[3] = keep[0]; c->r[4] = E + 0xCu; c->r[5] = keep[1]; c->r[6] = keep[2]; c->r[7] = keep[3];
    return 1;
}

/* ---- the broad phase ------------------------------------------------------------------------------------------------------------ */
typedef struct { uint32_t body, grid, t0, t6; float x1, z1, x2, z2; } look;                  /* the box's corners; t0 / t6: does its type meet the two classes of things */
typedef struct { uint32_t cell[32], node[32], lev[32], head, tail; } ring;                   /* nodes that wait for a deeper level */
#define TOI(v) ((int32_t)truncf(v))
/* 0x33990: one node of a cell's quad tree. 1 when the box touches it: it goes into the body's record, and its things become pairs */
static __attribute__((noinline)) uint32_t node_in(xctx *restrict c, const uint32_t T, const look *restrict k, const uint32_t cell, const uint32_t tree, const uint32_t nodes, const uint32_t node, const uint32_t up)
{
    DPL_LOCAL_BASES(c);
    const uint32_t grid = k->grid, nd = nodes + 16u * node; uint32_t w0, w1; bf tm[7]; const bf *t;
    if (IN1(nd, 8u) && !(nd & 3u)) { const bu *const q = (const bu *)X_G(nd); w0 = q[0]; w1 = q[1]; } else { w0 = X_M32(nd); w1 = X_M32(nd + 4u); }
    if (IN1(tree, 0x1Cu) && !(tree & 3u)) t = (const bf *)X_G(tree); else { for (uint32_t i = 0; i < 7u; ++i) tm[i] = X_MF32(tree + 4u * i); t = tm; }
    const uint32_t lv = w0 >> 16, ix = w1 & 0xFFFFu, iz = w1 >> 16, g4 = grid + 4u * lv, things0 = ((const bu *)t)[2];
    if ((int32_t)up < (int32_t)X_M32(g4 + 4u)) X_W32(g4 + 4u) = up;
    const float s = t[4] / (float)(int32_t)(1u << (lv & 31u)), h = 0.5f, ox = t[5], oz = t[6];
    if (((float)(int32_t)ix - h) * s + ox > k->x2 || ((float)(int32_t)iz - h) * s + oz > k->z2 || k->x1 > ((float)(int32_t)(ix + 1u) + h) * s + ox || !(((float)(int32_t)(iz + 1u) + h) * s + oz >= k->z1)) return 0u;
    { const uint32_t n = X_M32(g4 + 0x644u); X_W32(grid + 8u * n + 0x44u) = cell; X_W32(grid + 8u * n + 0x48u) = node; X_W32(g4 + 0x644u) = X_M32(g4 + 0x644u) + 1u; }   /* (read again: over 192 nodes it runs into the counts, as in the game) */
    const uint32_t m = (w0 & 0xFFFFu) >> 12; if (!m) return 1u;
    const uint32_t ids = X_M32(cell + 8u), cls = X_M32(ids + 0x204u), things = things0 + 4u * (w0 & 0xFFFu), lim = X_M16(cls + 0xCu), lim2 = X_M16(cls + 0x12u), lim3 = X_M16(cls + 0x14u);
    for (uint32_t j = 0; j < m; ++j) {
        const uint32_t q = things + 4u * j, id = X_M16(q + 2u), fix = id < lim || (id >= lim2 && id < lim3);
        if (!(fix ? k->t0 : k->t6) || (X_M32(ids + 4u * (id >> 5)) >> (id & 31u) & 1u)) continue;
        const uint32_t cnt = X_M32(g4 + 0x6C4u), pg = grid + 4u * (uint32_t)((int32_t)cnt >> 5) + 0x684u; uint32_t page = X_M32(pg);
        if (!page) {
            T32(T, 0x319A2u); c->r[0] = 0u; c->r[1] = X_M32(0x3F137Cu); c->r[2] = 0u; c->r[3] = cnt & 31u; c->r[4] = T; c->r[6] = (uint32_t)((int32_t)cnt >> 5); c->r[7] = grid;
            f_0001AA00(c); page = c->r[0]; X_W32(pg) = page; if (!page) continue;
        }
        const uint32_t p = page + 16u * (cnt & 31u), fl = fix ? 2u : 6u;
        if (IN1(p, 16u) && !(p & 3u)) { bu *const h4 = (bu *)X_GWN(p, 16u); h4[0] = k->body; h4[1] = q; h4[2] = cell; h4[3] = fl; } else { X_W32(p) = k->body; X_W32(p + 4u) = q; X_W32(p + 8u) = cell; X_W32(p + 12u) = fl; }
        X_W32(g4 + 0x6C4u) = cnt + 1u;
    }
    return 1u;
}
/* 0x318A0: a node into the ring, by level; not twice */
static void wait_for(ring *restrict r, const uint32_t lv, const uint32_t cell, const uint32_t node)
{
    const uint32_t tail = r->tail; uint32_t i = r->head, e = tail;
    for (; i != tail; i = (i + 1u) & 31u) { if ((int32_t)r->lev[i] > (int32_t)lv) break; if (r->lev[i] == lv && r->cell[i] == cell && r->node[i] == node) return; }
    while (e != i) { const uint32_t d = (e - 1u) & 31u; r->cell[e] = r->cell[d]; r->node[e] = r->node[d]; r->lev[e] = r->lev[d]; e = d; }
    r->cell[i] = cell; r->node[i] = node; r->lev[i] = lv; r->tail = (tail + 1u) & 31u;
}
/* 0x1AC40: what the box may reach before this level has to be looked up again */
static void reach(DPL_BASES_PARAMS, const look *restrict k, const uint32_t lv, const float size, const float ox, const float oz)
{
    DPL_BASES_USED();
    const uint32_t g = k->grid + 16u * lv; const float r = 1.0f / size, h = 0.5f; bf v[4]; uint32_t i;
    v[0] = ((float)TOI((k->x2 - ox) * r + 1.5f) - h) * size + ox; v[1] = ((float)TOI((k->z2 - oz) * r + 1.5f) - h) * size + oz;
    v[2] = ((float)TOI((k->x1 - ox) * r - h) + h) * size + ox; v[3] = ((float)TOI((k->z1 - oz) * r - h) + h) * size + oz;
    if ((int32_t)lv > 0 && !BX_MUT(5)) {                     /* never past the level above */
        bf u[4]; for (i = 0; i < 4u; ++i) ((bu *)u)[i] = X_M32(g + 0x6F4u + 4u * i);
        if (v[0] > u[0]) v[0] = u[0];
        if (v[1] > u[1]) v[1] = u[1];
        if (u[2] > v[2]) v[2] = u[2];
        if (u[3] > v[3]) v[3] = u[3];
    }
    for (i = 0; i < 4u; ++i) X_W32(g + 0x704u + 4u * i) = ((bu *)v)[i];
}
/* 0x1D0E0 from where the box left what its record was looked up for: the levels that still hold are kept. 0: a root that is not of level 0 (the game's function
 * then starts again from the roots) */
static __attribute__((noinline)) int look_up(xctx *restrict c, const uint32_t T, const uint32_t CM, const look *restrict k, const uint32_t lev)
{
    DPL_LOCAL_BASES(c);
    const uint32_t grid = k->grid; uint32_t lv = 0u; ring r; r.head = r.tail = 0u;
    for (int32_t i = (int32_t)lev; i > -1; --i) {            /* the deepest level whose reach still holds the box */
        const uint32_t q = grid + 16u * (uint32_t)i;
        if (X_MF32(q + 0x70Cu) > k->x1 || X_MF32(q + 0x710u) > k->z1 || k->x2 > X_MF32(q + 0x704u) || k->z2 > X_MF32(q + 0x708u)) continue;
        lv = lev + 1u;
        for (int32_t j = i + 1; j <= (int32_t)lev; ++j) { const uint32_t v = X_M32(grid + 4u * (uint32_t)j + 4u) + 1u; if ((int32_t)v < (int32_t)lv) { lv = v; j = (int32_t)v - 1; } }
        if ((int32_t)lv > 0 && (int32_t)lev < (int32_t)lv) return 1;
        break;
    }
    float size = X_MF32(CM + 0x32ACu); const float ox = X_MF32(CM + 0x32A4u), oz = X_MF32(CM + 0x32A8u);
    if (!lv) {                                               /* from the roots: every cell that is not of the class FFFDFFFDh */
        X_W32(grid + 0x6C4u) = 0u; X_W32(grid + 0x644u) = 0u; X_W32(grid + 4u) = 0u; X_W32(grid) = ~0u;
        if (X_M32(grid + 0x684u)) { T32(T + 4u, 0u); T32(T, 0x1D279u); c->r[0] = T + 0x40u; c->r[1] = grid + 0x684u; c->r[2] = 0u; c->r[3] = 0u; c->r[4] = T; c->r[5] = grid; c->r[6] = CM; c->r[7] = 0u; f_0001AB50(c); }
        const uint32_t n = X_M32(CM + 8u), cells = X_M32(CM + 4u); uint32_t sum = 0u;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t cell = cells + 0x1D0u * i, tree = X_M32(cell + 4u); if (!tree) continue;
            if (X_M16(tree + 0x1Cu) == 0xFFFDu && X_M16(tree + 0x20u) == 0xFFFDu) continue;
            const uint32_t nodes = X_M32(tree); if (X_M16(nodes + 2u)) return 0;
            sum += node_in(c, T, k, cell, tree, nodes, 0u, 0u);
        }
        if (!sum) return 1;                                  /* outside every cell */
        reach(DPL_BASES, k, 0u, size, ox, oz); lv = 1u;
    }
    for (uint32_t i = lv; i; --i) size = size * 0.5f;
    for (int again = 0; ; ++lv) {                            /* one level at a time */
        PRE(again, T);
        const uint32_t g4 = grid + 4u * lv, n0 = X_M32(g4 + 0x6C0u), n1 = X_M32(g4 + 0x640u); uint32_t found = 0u;
        X_W32(grid) = lv; X_W32(g4 + 0x6C4u) = n0; X_W32(g4 + 0x644u) = n1; X_W32(g4 + 4u) = lv - 1u;
        for (int32_t i = ((int32_t)n0 >> 5) + ((n0 & 31u) != 0u); i < 0x10; ++i) {           /* pages the level above does not fill go back */
            const uint32_t pg = X_M32(grid + 4u * (uint32_t)i + 0x684u); if (!pg) break;
            T32(T + 4u, pg); T32(T, 0x1D4FAu); c->r[0] = pg; c->r[1] = X_M32(0x3F137Cu); c->r[2] = n1; c->r[3] = 0u; c->r[4] = T; c->r[5] = grid; c->r[6] = (uint32_t)i; c->r[7] = lv;
            f_0001AAB0(c); X_W32(grid + 4u * (uint32_t)i + 0x684u) = 0u;
        }
        for (uint32_t at = lv == 1u ? 0u : X_M32(g4 + 0x63Cu); (int32_t)at < (int32_t)X_M32(g4 + 0x640u); ++at) {        /* 0x33BD0: the children of the level above's nodes */
            const uint32_t e = grid + 8u * at + 0x44u, cell = X_M32(e), node = X_M32(e + 4u), tree = X_M32(cell + 4u), nodes = X_M32(tree), nd = nodes + 16u * node; const uint32_t kids[2] = { X_M32(nd + 8u), X_M32(nd + 12u) };
            for (uint32_t i = 0; i < 4u; ++i) {
                const uint32_t ch = kids[i >> 1] >> 16u * (i & 1u) & 0xFFFFu; if (!ch) continue;
                const uint32_t cl = X_M16(nodes + 16u * ch + 2u);
                if (cl == lv) found += node_in(c, T, k, cell, tree, nodes, ch, lv - 1u); else if ((int32_t)cl > (int32_t)lv) wait_for(&r, cl, cell, node);
            }
        }
        for (uint32_t i = r.head; i != r.tail; i = (i + 1u) & 31u) {                       /* nodes that wait are kept in every level on the way */
            const uint32_t n = X_M32(g4 + 0x644u); ++found; X_W32(grid + 8u * n + 0x44u) = r.cell[i]; X_W32(grid + 8u * n + 0x48u) = r.node[i]; X_W32(g4 + 0x644u) = X_M32(g4 + 0x644u) + 1u;
        }
        while (r.head != r.tail && r.lev[r.head] == lv + 1u) r.head = (r.head + 1u) & 31u;
        reach(DPL_BASES, k, lv, size, ox, oz);
        if (!found) break;
        size = size * 0.5f;
    }
    return 1;
}
/* 0x28EB0 (M = the manager + 0Ch): the four end points of every body's box move to where the box is now. The lists are sorted: an end point that does not pass
 * its neighbour changes nothing else; one that does goes through the game's function */
static void sweep(xctx *restrict c, const uint32_t E, const uint32_t M)
{
    DPL_LOCAL_BASES(c);
    if (X_M32(M + 0x10u) & 255u) { T32(E, 0x1B687u); c->r[0] = M; c->r[4] = E; f_00028EB0(c); return; }
    const uint32_t L[2] = { M + 0x24u, M + 0x40u }, P = M + 0x5Cu;
    for (uint32_t col = X_M32(M + 0x18u); col; ) {
        bu tc[6]; const bu *q; bf tb[7]; const bf *b;
        if (IN1(col, 0x18u) && !(col & 3u)) q = (const bu *)X_G(col); else { for (uint32_t i = 0; i < 6u; ++i) tc[i] = X_M32(col + 4u * i); q = tc; }
        const uint32_t body = q[0], nodes[4] = { q[1], q[2], q[3], q[4] }, nxt = q[5];
        if (IN1(body + 0x50u, 0x1Cu) && !(body & 3u)) b = (const bf *)X_G(body + 0x50u); else { for (uint32_t i = 0; i < 7u; ++i) tb[i] = X_MF32(body + 0x50u + 4u * i); b = tb; }
        const float vs[4] = { b[0], b[4], b[2], b[6] };
        #pragma GCC unroll 4
        for (uint32_t k = 0; k < 4u; ++k) {
            const uint32_t nd = nodes[k]; const float v = vs[k];
            if (__builtin_expect(IN1(nd, 0x18u) && !(nd & 3u), 1)) {
                uint8_t *const h = (uint8_t *)X_G(nd); const uint32_t up = ((bu *)h)[5], dn = ((bu *)h)[4];
                if (__builtin_expect(!h[0xC] && !(up && X_MF32(up) > v) && !(dn && v > X_MF32(dn) && !BX_MUT(6)), 1)) { *(bf *)h = v; DPL_STAMP(h, nd); continue; }
            }
            T32(E - 0x1Cu, P); T32(E - 0x20u, L[k >> 1]); T32(E - 0x24u, 0x28F08u); c->xmm[0][0] = v; c->xmm[0][1] = c->xmm[0][2] = c->xmm[0][3] = 0.0f;
            c->r[0] = c->r[1] = c->r[2] = L[k >> 1]; c->r[3] = body; c->r[4] = E - 0x24u; c->r[5] = P; c->r[6] = nd; c->r[7] = col; f_0003F140(c);
        }
        col = nxt;
    }
}
/* a cell of the class FFFDFFFDh and its root's reach (0x319F0's first test) */
typedef struct { uint32_t rec, tree, word; float xl, zl, xh, zh; } farcell;
static void far_cell(xctx *c, const uint32_t rec, const uint32_t o, farcell *f)
{
    DPL_LOCAL_BASES(c);
    const uint32_t d = X_M32(o), w1 = X_M32(d + 4u), ix = w1 & 0xFFFFu, iz = w1 >> 16; const float s = X_MF32(o + 0x10u) / (float)(int32_t)(1u << (X_M8(d + 2u) & 31u)), ox = X_MF32(o + 0x14u), oz = X_MF32(o + 0x18u);
    f->rec = rec; f->tree = o; f->word = d; f->xl = ((float)(int32_t)ix - 0.5f) * s + ox; f->zl = ((float)(int32_t)iz - 0.5f) * s + oz;
    f->xh = ((float)(int32_t)(ix + 1u) + 0.5f) * s + ox; f->zh = ((float)(int32_t)(iz + 1u) + 0.5f) * s + oz;
}
INL int far_miss(const farcell *f, const bf *b) { return f->xl > b[4] || f->zl > b[6] || b[0] > (BX_MUT(4) ? f->xl : f->xh) || !(f->zh >= b[2]); }
#if defined(XH_HARNESS)
int bx_far_test(xctx *c, uint32_t rec, uint32_t o, const float *b, float *reach_);
int bx_far_test(xctx *c, uint32_t rec, uint32_t o, const float *b, float *reach_) { farcell f; far_cell(c, rec, o, &f); reach_[0] = f.xl; reach_[1] = f.zl; reach_[2] = f.xh; reach_[3] = f.zh; return far_miss(&f, b); }
#endif
int bx_BROAD(xctx *restrict c)                               /* 0x1B5B0(eax = the manager) */
{
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4], CM = c->r[0], keep[4] = { c->r[3], c->r[5], c->r[6], c->r[7] };
    ROOT(BX_BROAD, !((E | CM) & 3u) && IN1(CM + 0x32C0u, 0x138u));
    uint8_t *const H = (uint8_t *)X_G(CM + 0x32C0u); uint32_t px = X_M32(CM + 0x24u);
    farcell far[16]; uint32_t nf = 0u; int known = 0;      /* the cells of the class FFFDFFFDh and their roots' boxes */
    HW(0x32C4u, 0u); HW(0x3368u, 0u);
    for (int again = 0; px; px = X_M32(px + 0x14u)) {
        PRE(again, E - 0x2Cu);
        const uint32_t body = X_M32(px), ty = X_M32(body + 0x1C4u), grid = X_M32(px + 0x1Cu);
        if (!((ty == 0x65u || ty == 0x96u) && X_M32(body + 0xCu))) {
            if ((int32_t)X_M32(grid) > -1) { T32(E - 0x30u, 0x1B673u); c->r[0] = body; c->r[1] = grid; c->r[2] = 0u; c->r[3] = body; c->r[4] = E - 0x30u; c->r[5] = keep[1]; c->r[6] = px; c->r[7] = CM; f_0001AB90(c); }
            continue;
        }
        bf b[8]; const uint32_t row = X_M32(0x3F1380u) + (X_M32(body + 0x70u) << 6), P1 = E - 0x10u, P2 = E - 0x20u;
        if (IN1(body + 0x50u, 0x20u) && !(body & 3u)) memcpy(b, X_G(body + 0x50u), 32); else for (uint32_t i = 0; i < 8u; ++i) ((bu *)b)[i] = X_M32(body + 0x50u + 4u * i);
        look k; k.t0 = X_M32(row + 0x21Cu); const int meets = k.t0 || X_M32(row + 0x228u);
#define CORNERS() do { for (uint32_t i_ = 0; i_ < 4u; ++i_) { T32(P1 + 4u * i_, ((bu *)b)[i_]); T32(P2 + 4u * i_, ((bu *)b)[4u + i_]); } } while (0)
        {
            int left = 1;                                    /* the game's own lookup: a body that is new in this world, or meets nothing */
            if (meets && X_M32(0x3F138Cu) == X_M32(grid + 0x814u)) {
                const uint32_t lev = X_M32(grid), q = grid + 16u * lev + 0x704u; left = 0;
                if ((int32_t)lev <= -1 || X_MF32(q + 8u) > b[0] || X_MF32(q + 12u) > b[2] || b[4] > X_MF32(q) || b[6] > X_MF32(q + 4u)) {       /* out of what its record was looked up for */
                    k.body = body; k.grid = grid; k.t6 = X_M32(row + 0x234u); k.x1 = b[0]; k.z1 = b[2]; k.x2 = b[4]; k.z2 = b[6];
                    left = !look_up(c, E - 0x300u, CM, &k, lev);
                }
            }
            if (left) {
                CORNERS(); T32(E - 0x30u, 0u); T32(E - 0x34u, 7u); T32(E - 0x38u, grid); T32(E - 0x3Cu, P2); T32(E - 0x40u, P1); T32(E - 0x44u, body); T32(E - 0x48u, CM); T32(E - 0x4Cu, 0x1B651u);
                c->r[0] = body; c->r[1] = P1; c->r[2] = P2; c->r[3] = body; c->r[4] = E - 0x4Cu; c->r[5] = keep[1]; c->r[6] = px; c->r[7] = CM; f_0001D0E0(c);
            }
        }
        if (!meets) {
            CORNERS(); T32(E - 0x30u, 7u); T32(E - 0x34u, P2); T32(E - 0x38u, P1); T32(E - 0x3Cu, 0x1B664u);
            c->r[0] = P1; c->r[1] = 0u; c->r[2] = P2; c->r[3] = body; c->r[4] = E - 0x3Cu; c->r[5] = keep[1]; c->r[6] = px; c->r[7] = CM; f_0001CFF0(c);
            continue;
        }
        if (!known) {                                        /* 0x1CFF0: the box into every cell record of that class (the cells do not change in here) */
            const uint32_t n = X_M32(CM + 8u), cells = X_M32(CM + 4u); known = 1;
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t rec = cells + 0x1D0u * i, o = X_M32(rec + 4u);
                if (!o || X_M16(o + 0x1Cu) != 0xFFFDu || X_M16(o + 0x20u) != 0xFFFDu) continue;
                if (nf == 16u) { known = 2; break; }
                far_cell(c, rec, o, &far[nf]); ++nf;
            }
        }
        if (known == 2) {                                    /* (over 16 such cells: the game's own loop) */
            CORNERS(); T32(E - 0x30u, 7u); T32(E - 0x34u, P2); T32(E - 0x38u, P1); T32(E - 0x3Cu, 0x1B664u);
            c->r[0] = P1; c->r[1] = 0u; c->r[2] = P2; c->r[3] = body; c->r[4] = E - 0x3Cu; c->r[5] = keep[1]; c->r[6] = px; c->r[7] = CM; f_0001CFF0(c);
            continue;
        }
        for (uint32_t m = 0; m < nf; ++m) {
            const uint32_t rec = far[m].rec;
            if (IN1(rec + 0x19Cu, 0x28u) && !(rec & 3u)) { bu *const h = (bu *)X_GWN(rec + 0x19Cu, 0x28u); h[0] = body; memcpy(h + 1, b, 32); h[9] = 7u; }
            else { X_W32(rec + 0x19Cu) = body; for (uint32_t q = 0; q < 8u; ++q) X_W32(rec + 0x1A0u + 4u * q) = ((bu *)b)[q]; X_W32(rec + 0x1C0u) = 7u; }
            if (far_miss(&far[m], b)) continue;       /* 0x319F0's first test: the box misses the root */
            T32(E - 0x50u, far[m].word); T32(E - 0x54u, 0x1D0B8u); c->r[0] = far[m].tree; c->r[1] = rec; c->r[2] = far[m].word; c->r[3] = body; c->r[4] = E - 0x54u; c->r[5] = 0u; c->r[6] = 0u; c->r[7] = CM; f_000319F0(c);
        }
    }
    sweep(c, E - 0x2Cu, CM + 0xCu);
    c->r[0] = 0u; c->r[3] = keep[0]; c->r[4] = E + 4u; c->r[5] = keep[1]; c->r[6] = keep[2]; c->r[7] = keep[3];
    return 1;
}
