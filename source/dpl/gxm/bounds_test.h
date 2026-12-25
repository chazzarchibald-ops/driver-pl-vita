/* bounds_test.h - option C's drop rule (GPU backend, 2026-11-22, v2 = v1 + gxm53's exact viewport halves). ONE copy, used
 * verbatim by the render thread (dpl_render_vgl.c) and by Material's raster gate, so the device and the host apply the
 * same rule.
 *
 * v1 (was v0's 8 / 16 corners x a composed 4x4): the same verdict from the box's centre and half extents. A plane's test
 * value is a LINEAR function of the position, f(p) = p . f, and over a box its largest / smallest value is exactly
 * c . f +- h . |f| (at a corner), so "every corner outside" == "the extreme outside". Only the three output columns the
 * planes use (X, Y, W) are composed, back from the target mapping through the chain: ~200 flops a draw instead of ~1000.
 *
 * Positions: the program's position input (x, y, z, w; w is usually 1 everywhere, then h[3] = 0). The box: centre c,
 *   half extents h >= 0.
 * The chain (Material's position map, option_c_posmap_1122): ops in program order on the row vector p, slots are
 *   HARDWARE constant slots (D3D c + 96), cr = the 192 constant rows the GPU gets:
 *     BT_SCALE s:   out_k = in_k * c[s][k]
 *     BT_ROWCOMB r: out_i = sum_k in_k * c[r + k][i]
 *   then the target mapping T (GXM's viewport as the render sets it: the translator strips the NV2A screen tail and GXM
 *   divides by w): window X = x * hx + w * (vx + hx), window Y = -y * hy + w * (vy + vh - hy), W = w, with the record's
 *   viewport vx, vy, vw, vh (target pixels, top-left origin), hx = vw / 2, hy = vh / 2 exactly (gxm53: GXM's viewport
 *   too, xgl_vp_exact 1; v1 had vw >> 1 / vh >> 1, vitaGL's rule).
 * ext: the target's extent in window pixels, widened by the caller's 1-pixel margin: x0, y0, x1, y1.
 * Returns 0: keep. 1..5: the whole box is outside that plane - 1 left (X < x0 W), 2 right, 3 top (Y < y0 W), 4 bottom,
 *   5 behind (W < 0). Every verdict carries a margin of BT_REL x the terms' magnitude (the chain composed from absolute
 *   values, so cancellation in the program's own sequential arithmetic is covered), and the side planes need the box's
 *   smallest W > BT_WMIN + its margin (the translator sends |w| < 1e-6 to (0, 0, 2, 1), which can pull a triangle on
 *   screen; a box straddling w = 0 is never dropped). The planes are half-spaces in homogeneous coordinates, so the whole
 *   box outside one means every vertex in the box - and every point of the draw's primitives - is outside it. */
#ifndef BOUNDS_TEST_H
#define BOUNDS_TEST_H
#include <math.h>

#define BT_REL  1.0e-4f    /* relative margin: ~1000x the float error of a 3-matrix chain */
#define BT_WMIN 1.0e-5f    /* side planes: the box's smallest w at least this (plus its margin) */
enum { BT_SCALE = 1, BT_ROWCOMB = 2 };

/* a[0..2] / ab[0..2]: the X, Y, W columns of chain x T, and of |chain| x |T|: output_i(p) = sum_j p_j a[i][j].
 * 0: an op or slot out of range (cr has n_rows rows): keep the draw. */
static inline int bounds_chain_cols(const float (*cr)[4], unsigned n_rows, const int *op, const int *slot, unsigned nops,
                                    int vx, int vy, int vw, int vh, float a[3][4], float ab[3][4])
{
    const float hx = (float)vw * 0.5f, hy = (float)vh * 0.5f;
    const float t[3][4] = { { hx, 0.0f, 0.0f, (float)vx + hx }, { 0.0f, -hy, 0.0f, (float)(vy + vh) - hy }, { 0.0f, 0.0f, 0.0f, 1.0f } };
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 4; ++k) { a[i][k] = t[i][k]; ab[i][k] = fabsf(t[i][k]); }
    for (int o = (int)nops - 1; o >= 0; --o) {          /* back from T: column' = M column (M the op as a row-vector matrix) */
        const int s = slot[o];
        if (s < 0 || (unsigned)s + (op[o] == BT_ROWCOMB ? 4u : 1u) > n_rows) return 0;
        for (int i = 0; i < 3; ++i) {
            float v[4], vb[4];
            if (op[o] == BT_SCALE) {
                for (int k = 0; k < 4; ++k) { v[k] = cr[s][k] * a[i][k]; vb[k] = fabsf(cr[s][k]) * ab[i][k]; }
            } else if (op[o] == BT_ROWCOMB) {
                for (int k = 0; k < 4; ++k) {
                    const float *r = cr[s + k];
                    v[k] = r[0] * a[i][0] + r[1] * a[i][1] + r[2] * a[i][2] + r[3] * a[i][3];
                    vb[k] = fabsf(r[0]) * ab[i][0] + fabsf(r[1]) * ab[i][1] + fabsf(r[2]) * ab[i][2] + fabsf(r[3]) * ab[i][3];
                }
            } else return 0;
            for (int k = 0; k < 4; ++k) { a[i][k] = v[k]; ab[i][k] = vb[k]; }
        }
    }
    return 1;
}

static inline float bt_dot(const float x[4], const float y[4]) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2] + x[3] * y[3]; }
static inline float bt_adot(const float h[4], const float y[4]) { return h[0] * fabsf(y[0]) + h[1] * fabsf(y[1]) + h[2] * fabsf(y[2]) + h[3] * fabsf(y[3]); }

static inline int bounds_drop_test(const float c[4], const float h[4], const float a[3][4], const float ab[3][4], const float ext[4])
{
    const float m[4] = { fabsf(c[0]) + h[0], fabsf(c[1]) + h[1], fabsf(c[2]) + h[2], fabsf(c[3]) + h[3] };   /* |p_j| <= m_j */
    const float w0 = bt_dot(c, a[2]), wr = bt_adot(h, a[2]), sw = bt_dot(m, ab[2]), mw = BT_REL * sw;
    if (w0 - wr > BT_WMIN + mw) {
        const float sx = bt_dot(m, ab[0]), sy = bt_dot(m, ab[1]);
        for (int pl = 0; pl < 4; ++pl) {
            const int ax = pl < 2 ? 0 : 1;               /* 0 1: X planes, 2 3: Y planes */
            const float e = ext[pl == 0 ? 0 : pl == 1 ? 2 : pl == 2 ? 1 : 3];
            const float f[4] = { a[ax][0] - e * a[2][0], a[ax][1] - e * a[2][1], a[ax][2] - e * a[2][2], a[ax][3] - e * a[2][3] };
            const float v = bt_dot(c, f), r = bt_adot(h, f), mg = BT_REL * ((ax ? sy : sx) + fabsf(e) * sw);
            if ((pl & 1) == 0 ? v + r < -mg : v - r > mg) return pl + 1;   /* even: below x0 / y0; odd: above x1 / y1 */
        }
    } else if (w0 + wr < -BT_WMIN - mw) return 5;
    return 0;
}
#endif
