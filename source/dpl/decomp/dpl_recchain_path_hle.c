/* PATH SEARCH NATIVE (recchain RC-26, 2026-12-22, ADD96 BA347 4). The cops' path search over the road map, one call = up to N steps, by hand:
 *   0x65AF0  the steps' loop (0x66F90: the car list handed to the road map)
 *   0x63080  one step of the A* search: the best open node out of the heap, its new neighbours into the open heap / the closed list
 *   0x671A0  the neighbours: five cells round the node (0x66970, 0x67E20), how clear the road is there (0x66DD0 DplRoadAhead: the row, called), jump links
 *   0x665D0  the guess of the way left (0x550C0, 0x67D20, 0x551A0); 0x62800 / 0x627A0 / 0x62940 the heap; 0x62570 the node pool; 0x68260 / 0x68540 a node out of a list
 * `int dpl_pathnat_native = 0;` (menu PATH SEARCH NATIVE).
 * Exact: the same heap words written with the same values, the same RoadAhead calls in the same order with the same arguments at the same esp (SSE steps in
 * float in the original's operand order, x87 steps in double, rounded where the original stores). NOT written (rulings BA324 / BA326 3): the frames' scratch words
 * other than what RoadAhead is handed, ecx / edx, xmm, x87 slots popped, the arguments' slots.
 * The constants are the image's read-only words (tools/constchk.py). Reached from dpl_recchain_pathc_hle.c's copy of 0x661C0. Node fields: +0 parent, +4 child, +8 cost so far, +C guess, +10 their sum, +14 x, z,
 * +1C cell x, z, +24 map piece, +28 ways, +29 heading, +2A side, +2B; +2C / +30 pool links. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(XH_HARNESS)
int dpl_pathnat_native = 0;
#else
int dpl_pathnat_native = 1;   /* R477: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_pathnat_n[4];         /* with the switch on: searches, steps, neighbours made, calls left to the original */
#if defined(XH_HARNESS)
int xh_path_mut;                   /* (the tests' planted faults) */
#define PN_MUT(n) (xh_path_mut == (n))
void (*xh_path_ahead)(xctx *c);    /* (the tests' stand-in for RoadAhead) */
#define PN_AHEAD(c) do { if (xh_path_ahead) xh_path_ahead(c); else XV_HLE_CALL(0x66DD0u, xv_hle_DplRoadAhead); } while (0)
#else
#define PN_MUT(n) 0
#define PN_AHEAD(c) XV_HLE_CALL(0x66DD0u, xv_hle_DplRoadAhead)
#endif
#define PN_AI static inline __attribute__((always_inline))
#define PN_RARE(x) __builtin_expect(!!(x), 0)
void xv_hle_DplRoadAhead(xctx *c);
typedef uint32_t pn_u __attribute__((may_alias));
typedef float pn_f __attribute__((may_alias));
typedef struct { uint32_t w[6]; } pn_pt;      /* +14..+2B of a node: x, z, cell x, cell z, piece, bytes (ways, heading, side, FF) */
PN_AI float pn_flt(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
PN_AI uint32_t pn_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* S: the search's object (guest address, host pointer to its E7Ch bytes) */
#define S32(o) (*(pn_u *)(h + (o)))
#define S8(o)  (*(uint8_t *)(h + (o)))
enum { ON = 0x960, CL = 0x964, CN = 0xE14, NW = 0xE18, NN = 0xE40, STEPS = 0xE44, MAP = 0xE48, G1 = 0xE54, G2 = 0xE58, TWO = 0xE5D, ST = 0xE60, POOL = 0xE68, MADE = 0xE6C, FREED = 0xE70, BEST = 0xE74, ALL = 0xE78, LEN = 0xE79 };

/* 0x551A0: the same place (7 = any ways, 6 = any heading) */
PN_AI int pn_same(DPL_BASES_PARAMS, uint32_t a, const pn_pt *b)       /* a: guest address of a point */
{
    DPL_BASES_USED();
    if (X_M32(a + 0x10u) != b->w[4] || X_M32(a + 8u) != b->w[2] || X_M32(a + 0xCu) != b->w[3]) return 0;
    const uint32_t p = X_M32(a + 0x14u), q = b->w[5], p4 = p & 0xFFu, q4 = q & 0xFFu, p5 = p >> 8 & 0xFFu, q5 = q >> 8 & 0xFFu;
    return (p4 == q4 || p4 == 7u || q4 == 7u) && (p5 == q5 || p5 == 6u || (q5 == 6u && !PN_MUT(5)));
}
PN_AI void pn_get(DPL_BASES_PARAMS, pn_pt *d, uint32_t a)
{
    DPL_BASES_USED();
    if (__builtin_expect((a & 0xFFFu) <= 0x1000u - 24u, 1)) { const pn_u *s = (const pn_u *)X_G(a); for (int i = 0; i < 6; ++i) d->w[i] = s[i]; }
    else for (uint32_t i = 0; i < 6u; ++i) d->w[i] = X_M32(a + 4u * i);
}
/* 0x62570: the node back into the pool */
static void pn_free(DPL_BASES_PARAMS, uint8_t *restrict h, uint32_t n)
{
    DPL_BASES_USED();
    const uint32_t P = S32(POOL), pv = X_M32(n + 0x2Cu), nx = X_M32(n + 0x30u);
    S32(FREED) += 1u;
    if (pv) X_W32(pv + 0x30u) = nx; else X_W32(P + 4u) = nx;
    if (nx) X_W32(nx + 0x2Cu) = pv;
    X_W32(n + 0x2Cu) = 0;
    const uint32_t hd = X_M32(P);
    if (hd) X_W32(hd + 0x2Cu) = n;
    X_W32(n + 0x30u) = hd; X_W32(P) = n;
}
/* a node out of the pool, filled, at the end of the new list; returns it, 0: none left. (The pool hands out its oldest node again when no free one is left:
 * it can be the very node whose neighbours are made: PN_NEW reads p again then) */
static uint32_t pn_new(DPL_BASES_PARAMS, uint8_t *restrict h, const pn_pt *p, float g)
{
    DPL_BASES_USED();
    const uint32_t P = S32(POOL), n = X_M32(P);
    if (PN_RARE(!n)) return 0;
    const uint32_t nx = X_M32(n + 0x30u);
    X_W32(P) = nx;
    if (nx) X_W32(nx + 0x2Cu) = 0;
    X_W32(n + 0x2Cu) = 0;
    const uint32_t tl = X_M32(P + 4u);
    if (tl) X_W32(tl + 0x2Cu) = n;
    X_W32(n + 0x30u) = tl ? X_M32(P + 4u) : 0u;
    X_W32(P + 4u) = n;
    S32(MADE) += 1u;
    if (__builtin_expect((n & 0xFFFu) <= 0x1000u - 0x2Cu, 1)) {
        pn_u *d = (pn_u *)X_GW(n);
        d[0] = 0; d[1] = 0; d[2] = pn_bits(g); d[3] = 0; d[4] = 0;
        for (int i = 0; i < 6; ++i) d[5 + i] = p->w[i];
    } else {
        X_W32(n) = 0; X_W32(n + 4u) = 0; X_W32(n + 8u) = pn_bits(g); X_W32(n + 0xCu) = 0; X_W32(n + 0x10u) = 0;
        for (uint32_t i = 0; i < 6u; ++i) X_W32(n + 0x14u + 4u * i) = p->w[i];
    }
    const uint32_t k = S32(NN);
    S32(NW + 4u * k) = n; S32(NN) = k + 1u;
    return n;
}
/* 0x627A0: v up from the hole */
PN_AI void pn_up(DPL_BASES_PARAMS, uint8_t *restrict h, uint32_t hole, uint32_t top, uint32_t v)
{
    DPL_BASES_USED();
    if (top < hole) {
        const float f = X_MF32(v + 0x10u);
        do {
            const uint32_t up = (hole - 1u) >> 1, p = S32(4u * up);
            if (!(X_MF32(p + 0x10u) > f)) break;
            S32(4u * hole) = p; hole = up;
        } while (top < hole);
    }
    S32(4u * hole) = v;
}
/* 0x62800: the hole down to the bottom, then v up */
static void pn_down(DPL_BASES_PARAMS, uint8_t *restrict h, uint32_t hole, uint32_t len, uint32_t v)
{
    DPL_BASES_USED();
    const uint32_t top = hole; uint32_t k = 2u * hole + 2u;
    while (k < len) {
        uint32_t r = S32(4u * k); const uint32_t l = S32(4u * k - 4u);
        if (X_MF32(r + 0x10u) > X_MF32(l + 0x10u)) { --k; r = l; }
        S32(4u * hole) = r; hole = k; k = 2u * k + 2u;
    }
    if (k == len) { S32(4u * hole) = S32(4u * len - 4u); hole = len - 1u; }
    pn_up(DPL_BASES, h, hole, top, v);
}
/* 0x67D20: the way a heading points */
static const float pn_dir[6][2] = { { -0x1.bb67aep-1f, 0x1p-1f }, { -0x1.bb67aep-1f, -0x1p-1f }, { 0.0f, -1.0f }, { 0x1.bb67aep-1f, -0x1p-1f }, { 0x1.bb67aep-1f, 0x1p-1f }, { 0.0f, 1.0f } };
/* 0x665D0: how far it still is from a to b, turns counted. The caller stores the sum: rounded here */
static float pn_guess(uint32_t mode, const pn_pt *a, const pn_pt *b, int same)
{
    if (same) return 0.0f;
    const float ax = pn_flt(a->w[0]), az = pn_flt(a->w[1]), bx = pn_flt(b->w[0]), bz = pn_flt(b->w[1]), dx = bx - ax, dz = bz - az;
    const float len = (float)__builtin_sqrt((double)dx * (double)dx + (double)dz * (double)dz);
    float ux, uz, t1 = 0.0f, t2 = 0.0f, dd = dz * dz + dx * dx;
    if (len == 0.0f) ux = uz = 0.0f; else { const float inv = 1.0f / len; ux = dx * inv; uz = inv * dz; }
    const uint32_t ha = a->w[5] >> 8 & 0xFFu, hb = b->w[5] >> 8 & 0xFFu;
    if (ha < 6u) t1 = ((1.0f - (pn_dir[ha][1] * uz + pn_dir[ha][0] * ux)) * 0x1.921fb6p+0f) * 0x1.0f1bbcp+1f;
    if (hb < 6u) {
        const float vx = pn_dir[hb][0], vz = pn_dir[hb][1], Kn = -0x1.333334p+2f, Kp = 0x1.333334p+2f, T = 0x1.9eb852p+3f;
        t2 = ((1.0f - (vz * uz + vx * ux)) * 0x1.921fb6p+0f) * 0x1.0f1bbcp+1f;
        const float p0 = vz * Kn, p1 = vx * Kn, p2 = vx * Kp, p3 = vz * Kp;
        const float ex = (bx + p0) - ax, ez = (bz + p2) - az, fz = (bz + p1) - az, fx = (bx + p3) - ax, gx = (bx + p2) - ax, gz = (bz + p3) - az;
        if (PN_MUT(4) ? T > ez * ez + ex * ex : T > ez * ez + ex * ex || T > fz * fz + fx * fx || T > gz * gz + gx * gx) dd = 0x1.1a3d70p+7f - dd;
    }
    if (mode) {
        if (PN_RARE(mode != 1u)) return 0.0f;
        if (50.0f > dd) dd = dd * 0x1.21a186p-3f;
        else if (100.0f > dd) dd = dd * 0x1.dfe052p-5f + 0x1.0918cp+2f;
        else if (200.0f > dd) dd = dd * 0x1.5352ep-5f + 0x1.76e74p+2f;
        else if (400.0f > dd) dd = dd * 0x1.dfe052p-6f + 0x1.0918cp+3f;
        else if (800.0f > dd) dd = dd * 0x1.5352ep-6f + 0x1.76e74p+3f;
        else dd = dd * 0x1.dfe052p-7f + 0x1.0918cp+4f;
    }
    return (float)(((double)t2 + (double)t1) + (double)dd);
}
/* the ten steps to the cells round a node, for a cell column that is even / odd */
static const int8_t pn_step[2][20] = { { -1, 0, -1, -1, 0, -1, 1, -1, 1, 0, 0, 1, -1, 0, -1, -1, 0, -1, 1, -1 }, { -1, 1, -1, 0, 0, -1, 1, 0, 1, 1, 0, 1, -1, 1, -1, 0, 0, -1, 1, 0 } };

/* 0x671A0: the neighbours of the node whose point is p (guest address P) into the new list; e: its esp at the entry. 0: the pool is empty */
#define PN_NEW(g_) do { const uint32_t n_ = pn_new(DPL_BASES, h, &t, (g_)); if (PN_RARE(!n_)) return 0; if (PN_RARE(n_ + 0x14u == P)) pn_get(DPL_BASES, p, P); } while (0)
static int pn_near(xctx *restrict c, DPL_BASES_PARAMS, uint8_t *restrict h, uint32_t R, pn_pt *p, uint32_t P, float g, uint32_t e)
{
    DPL_BASES_USED();
    const uint32_t odd = p->w[2] & 1u, B = e - 4u; const int32_t cx = (int32_t)p->w[2], cz = (int32_t)p->w[3];
    const float px = pn_flt(p->w[0]), pz = pn_flt(p->w[1]);
    const uint32_t b0 = ((p->w[5] >> 8 & 0xFFu) + 4u) % 6u, ways = p->w[5] & 0xFFu, q0 = B - 0xC4u, e2 = e - 0xE4u;
    float cost[5];
    for (uint32_t k = 0; k < 5u; ++k) {
        const uint32_t b = b0 + k, q = q0 + 24u * k; const int32_t sx = pn_step[odd][2u * b], sz = pn_step[odd][2u * b + 1u];
        const float x = (float)(sx * 24) * 0x1.99999ap-4f + px;
        float z = sx ? (((float)sz + 0.5f) - (float)(int32_t)odd) * 0x1.333334p+1f : (float)(sz * 24) * 0x1.99999ap-4f;
        z = z + pz;
        int32_t ix = cx + sx, iz = cz + sz, a = 0, d = 0; uint32_t id = p->w[4];
        if (PN_RARE(ix < 0)) { a = -1; ix += 0x140; } else if (PN_RARE(ix >= 0x140)) { a = 1; ix -= 0x140; }
        if (PN_RARE(iz < 0)) { d = -1; iz += 0x140; } else if (PN_RARE(iz >= 0x140)) { d = 1; iz -= 0x140; }
        if (PN_RARE(a | d) && !PN_MUT(3)) id += (uint32_t)a - X_M32(R + 4u) * (uint32_t)d;
        DPL_SW32(q) = pn_bits(x); DPL_SW32(q + 4u) = pn_bits(z); DPL_SW32(q + 8u) = (uint32_t)ix; DPL_SW32(q + 0xCu) = (uint32_t)iz; DPL_SW32(q + 0x10u) = id;
        DPL_SW32(q + 0x14u) = 0xFF000007u | (b >= 6u ? b - 6u : b) << 8 | ((k - 2u) & 0xFFu) << 16;
        const uint32_t L = X_M32(R + 0xACu);
        const float ahead = (L ? X_MF32(L + 0x18u) * 0.5f : 0.0f) + g;
        const int own = ix == cx;
        c->r[4] = e2; c->r[1] = R; c->r[5] = B; c->r[7] = q;
        DPL_SW32(e2) = own ? 0x673B4u : 0x673C3u; DPL_SW32(e2 + 4u) = q; DPL_SW32(e2 + 8u) = ways; DPL_SW32(e2 + 0xCu) = pn_bits(ahead);
        PN_AHEAD(c);
        const double r = c->st[c->fsp & 7u]; c->fsp = (c->fsp + 1u) & 7u;
        cost[k] = own ? (float)r : (float)(r * (double)0x1.1e377ap+0f);
    }
    const uint32_t side = p->w[5] >> 16 & 0xFFu;
    uint32_t lo = 1u, hi = 3u, alt = 6u, any = 0;
    if (X_M8(R + 0x8CB8u)) { if (side & 0x80u) { lo = 2u; alt = 1u; } else if (side) { hi = 2u; alt = 3u; } }
    const float far = 0x1.e847cp+19f;
    pn_pt t;
    for (uint32_t k = lo; k <= hi; ++k) {
        if (!(far > cost[k])) continue;
        const float m = k == 2u ? 1.0f : (p->w[5] >> 16 & 0xFFu) ? 0x1.ba0e4p-1f : 0x1.99999ap-1f, gg = m * cost[k] + g;
        if (S32(NN) < 10u) { pn_get(DPL_BASES, &t, q0 + 24u * k); PN_NEW(gg); }
        any = 1u;
    }
    const uint32_t J = X_M32(R + 0xB0u);
    if (J) {
        const uint32_t end = J + 0x120Cu;                              /* the jump links */
        for (uint32_t it = X_M32(J + 0x1210u); it != end; it = X_M32(it + 4u)) {
            const uint32_t n = X_M32(it + 0x110u);
            if (n <= 1u || !pn_same(DPL_BASES, X_M32(it + 0x118u) + 8u, p)) continue;
            if (S32(NN) < 10u) {
                const uint32_t to = X_M32(it + 0x114u); const int32_t v = (int32_t)(n - 1u);
                double x = (double)v; if (v < 0) x = x + (double)0x1p+32f;
                pn_get(DPL_BASES, &t, to + 8u);
                PN_NEW((float)(x * (double)10.0f));
            }
            any = 1u;
        }
    }
    if (!any && alt != 6u && far > cost[alt] && S32(NN) < 10u) {
        const float gg = cost[alt] + g;
        pn_get(DPL_BASES, &t, q0 + 24u * alt); PN_NEW(gg);
    }
    return 1;
}
/* a list entry out: what lies behind it one down (0x68260 / 0x68540) */
PN_AI void pn_cut(uint8_t *restrict h, uint32_t a, uint32_t cnt, uint32_t i)
{
    const uint32_t n = S32(cnt);
    for (; i + 1u < n; ++i) { S32(a + 4u * i) = S32(a + 4u * i + 4u); __asm__ volatile("" ::: "memory"); }   /* (no library copy) */
    S32(cnt) = n - 1u;
}
/* 0x63080: one step; e: its esp at the entry; returns eax (2: go on) */
static uint32_t pn_one(xctx *restrict c, DPL_BASES_PARAMS, uint32_t S, uint8_t *restrict h, uint32_t e)
{
    DPL_BASES_USED();
    (void)S;
    if (S32(ST) != 2u) return S32(ST);
    uint32_t n = S32(ON);
    if (!n) { S32(ST) = 4u; return 4u; }
    const uint32_t top = S32(0), R = S32(MAP);
    ++dpl_pathnat_n[1];
    S32(STEPS) += 1u;
    if (n > 1u) { const uint32_t v = S32(4u * n - 4u); S32(4u * n - 4u) = top; pn_down(DPL_BASES, h, 0u, n - 1u, v); }
    S32(ON) = --n;
    pn_pt p; pn_get(DPL_BASES, &p, top + 0x14u);
    if (pn_same(DPL_BASES, S32(G1) + 0x14u, &p) || pn_same(DPL_BASES, S32(G2) + 0x14u, &p)) goto found;
    S32(NN) = 0;
    if (PN_RARE(!pn_near(c, DPL_BASES, h, R, &p, top + 0x14u, X_MF32(top + 8u), e - 0x3Cu))) {
        for (uint32_t i = 0; i != S32(NN); ++i) pn_free(DPL_BASES, h, S32(NW + 4u * i));
        S32(CL + 4u * S32(CN)) = top; S32(CN) += 1u; S32(NN) = 0; S32(ST) = 5u;
        return 5u;
    }
    const uint32_t made = S32(NN);
    dpl_pathnat_n[2] += made;
    if (made && X_MF32(S32(BEST) + 0xCu) - 0.5f > X_MF32(top + 0xCu)) S32(BEST) = top;
    if (made) {
        const uint32_t mode = X_M32(R + 0xA8u);
        pn_pt g1, g2; int two = S8(TWO) == 2u;
        pn_get(DPL_BASES, &g1, S32(G1) + 0x14u); if (two) pn_get(DPL_BASES, &g2, S32(G2) + 0x14u);
        for (uint32_t i = 0; i < made; ++i) {
            const uint32_t w = S32(NW + 4u * i), W = w + 0x14u; pn_pt t; pn_get(DPL_BASES, &t, W);
            const float g = X_MF32(w + 8u);
            if (S8(ALL)) {
                uint32_t k = 0; n = S32(ON);
                while (k < n && !pn_same(DPL_BASES, S32(4u * k) + 0x14u, &t)) ++k;
                if (k < n) {
                    const uint32_t o = S32(4u * k);
                    if (g >= X_MF32(o + 8u)) { pn_free(DPL_BASES, h, w); continue; }
                    pn_free(DPL_BASES, h, o); pn_cut(h, 0u, ON, k);
                    n = S32(ON);
                    if (n > 1u && !PN_MUT(2)) for (uint32_t j = n >> 1; j-- > 0u;) pn_down(DPL_BASES, h, j, n, S32(4u * j));
                } else {
                    const uint32_t m = S32(CN); k = 0;
                    while (k < m && !pn_same(DPL_BASES, S32(CL + 4u * k) + 0x14u, &t)) ++k;
                    if (k < m) {
                        const uint32_t o = S32(CL + 4u * k);
                        if (g + 0x1.47ae14p-8f >= X_MF32(o + 8u)) { pn_free(DPL_BASES, h, w); continue; }
                        pn_free(DPL_BASES, h, o); pn_cut(h, CL, CN, k);
                    }
                }
            }
            X_W32(w) = top;
            float est = 0x1.e847ep+19f; const float a1 = pn_guess(mode, &t, &g1, pn_same(DPL_BASES, W, &g1));
            if (two) est = pn_guess(mode, &t, &g2, pn_same(DPL_BASES, W, &g2));
            if (est > a1) est = a1;
            X_W32(w + 0xCu) = pn_bits(est);
            { const float f = est + X_MF32(w + 8u); X_W32(w + 0x10u) = pn_bits(PN_MUT(1) ? est : f); }
            n = S32(ON);
            if (PN_RARE(n >= 0x258u)) { S32(ST) = 5u; continue; }
            S32(4u * n) = w; S32(ON) = n + 1u;
            if (n) pn_up(DPL_BASES, h, n, 0u, w);
        }
    }
    S32(CL + 4u * S32(CN)) = top; S32(CN) += 1u;
    return S32(ST);
found:
    pn_free(DPL_BASES, h, S32(G1));
    S32(G1) = top; S8(LEN) = 1u;
    if (top == S32(0xE4Cu) || top == S32(0xE50u)) S32(0xE4Cu) = top;
    else {
        uint32_t a = X_M32(top), b = top, l = 1u;                        /* the way back: each parent told its child */
        do {
            X_W32(a + 4u) = b; b = a; a = X_M32(a); l = (l + 1u) & 0xFFu;
            if (l == 0xFFu) { S8(LEN) = (uint8_t)l; S32(ST) = 4u; return 4u; }
        } while (b != S32(0xE4Cu) && b != S32(0xE50u));
        S8(LEN) = (uint8_t)l;
        if (b != S32(0xE4Cu)) S32(0xE4Cu) = S32(0xE50u);
    }
    S32(ST) = 3u;
    return 3u;
}
 
int dpl_pathnat_65af0(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], F = c->r[1], S = F + 4u, max = DPL_SM32(e + 4u);
    const uint32_t r3 = c->r[3], r5 = c->r[5], r6 = c->r[6], r7 = c->r[7];
    uint8_t *const h = (uint8_t *)X_GW(S);
    if (PN_RARE((uint8_t *)X_GW(S + 0xE79u) != h + 0xE79u)) { ++dpl_pathnat_n[3]; return 0; }
    ++dpl_pathnat_n[0];
    {                                                                    /* 0x66F90(the car list) */
        const uint32_t R = X_M32(F), L = F + 0xED4u;
        X_W32(R + 0xACu) = L;
        if (L && X_M32(L + 0x580u)) {
            const float v = 1.0f / ((1.0f - X_MF32(R + 0x8CB4u) * 5.0f) * X_MF32(L + 0x18u) + 5.0f);
            X_W32(R + 0x8CBCu) = pn_bits(v > 0.0f ? v : 0.0f - v);
        }
    }
    uint32_t r = pn_one(c, DPL_BASES, S, h, e - 0x10u);
    for (uint32_t k = max; r == 2u && ((k = k - 1u) & 0xFFFFu);) r = pn_one(c, DPL_BASES, S, h, e - 0x14u);
    c->r[0] = S32(0xE60u);
    c->r[3] = r3; c->r[5] = r5; c->r[6] = r6; c->r[7] = r7; c->r[4] = e + 8u;
    return 1;
}
