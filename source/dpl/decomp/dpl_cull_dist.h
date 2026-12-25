/* dpl_cull_dist.h - the port's draw-distance option of the instance cull (2026-10-18; not the game's), shared by the
 * serial cull (dpl_cull_hle.c) and the parallel batch's worker (dpl_cull_par_w.c). Include after dpl_guest.h.
 * dpl_cull_max_dist > 0: an instance whose bounding sphere lies entirely beyond that distance from the view's camera
 * counts as culled (the far plane, 0x2F7AFC, only clips on the GPU; the frustum test 0x1E0F20 has no far plane). The
 * camera: the view's camera matrix (view + 0x1E0) translation, view + 0x210..0x218. 0 (the default): nothing is read and
 * the cull is the game's, exact. Reads only (the corners in the frame, the view), so the worker mode runs it unchanged.
 * The sphere (material 11-25, cheaper: decomp/results/cull_far_fast_1125): the 8 transformed corners are the model box's
 * (model + 24h, corner k = bit pattern k), through the instance's rotation + scale, so the box's diagonals 0-7 and 1-6
 * meet at its centre; the centre is the midpoint of 0-7, the radius half the longer of the two diagonals. Before: the
 * mean of the 8 corners and the largest corner distance from it (24 loads, 8 distances, 2 square roots); the decisions
 * are the same up to rounding (the gate counts every disagreement on the fixtures at 400 / 300 / 200). The test
 * dist - r > D is made as dist^2 > (D + r)^2 (D > 0, r >= 0): one square root. */
#pragma once
#include <math.h>
#include <string.h>
extern float dpl_cull_max_dist;            /* dpl_cull_hle.c */
static inline int dpl_cull_far(xctx *restrict c, uint32_t view, uint32_t corners)
{
    DPL_LOCAL_BASES(c);
    const float D = dpl_cull_max_dist;
    if (!(D > 0.0f)) return 0;
    float p0[3], p7[3], p1[3], p6[3];
    for (uint32_t j = 0; j < 3u; ++j) {
        uint32_t u;
        u = DPL_SM32(corners + 4u * j); memcpy(&p0[j], &u, 4);
        u = DPL_SM32(corners + 0x70u + 4u * j); memcpy(&p7[j], &u, 4);
        u = DPL_SM32(corners + 0x10u + 4u * j); memcpy(&p1[j], &u, 4);
        u = DPL_SM32(corners + 0x60u + 4u * j); memcpy(&p6[j], &u, 4);
    }
    const float ax = p7[0] - p0[0], ay = p7[1] - p0[1], az = p7[2] - p0[2];
    const float bx = p6[0] - p1[0], by = p6[1] - p1[1], bz = p6[2] - p1[2];
    const float da = ax * ax + ay * ay + az * az, db = bx * bx + by * by + bz * bz;
    const float r = 0.5f * sqrtf(da > db ? da : db);
    const float cx = X_MF32(view + 0x210u) - 0.5f * (p0[0] + p7[0]), cy = X_MF32(view + 0x214u) - 0.5f * (p0[1] + p7[1]);
    const float cz = X_MF32(view + 0x218u) - 0.5f * (p0[2] + p7[2]);
    const float R = D + r;
    return cx * cx + cy * cy + cz * cz > R * R;                 /* NaN: not culled */
}
