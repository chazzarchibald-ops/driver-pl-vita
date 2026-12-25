/* dpl_m6_partcull.c (M6, 2026-11-15) - PER-PART CAR CULL: a car part the view cannot see adds no draw records.
 * Pixel-exact, NOT memory-identical; default OFF (results/staged_m6_partcull/README.txt).
 *
 * (the game's instructions are left out here)
 * 0x100 ("once", set by 0x21ADA0 at 0x21C0F6) skips the 0x251760 cull and goes straight to the record add 0x25EAD0.
 * Its typed row (src/dpl_lod_view_hle.c) asks dpl_m6_part_skip at both of its once branches (0x2523EF, 0x252446)
 * when dpl_m6_part_cull is set: 1 = skip the record add. 0x251C80's once instances (flags 0x182 / 0x102, the
 * prologue's) are left alone: culling them changed a kept draw's inherited vertex constants on screen (B7 gate).
 *
 * Two traps the game's own cull would fall into (experiments/m6_dswp/b7/B7_screen.txt):
 *   the matrix: for an entry whose palette index (+80h) is not -1, the draw's transform is the palette matrix
 *     [batch + 8] + 40h x index (0x25CE70 sets it when the index changes); the local instance copy holds it only for
 *     the first part of each run. The callers pass that matrix (mat); for index -1 the instance's own (mat = inst).
 *   the shadow: a part with flag 20h draws a stencil shadow volume (vs 3191B0) that can be on screen while the part
 *     is not. Such a part is skipped only when the shadow volume 0x251760 tests (0x2508D0: the box's 8 corners along
 *     -light, view + 280h, at 25.0) is outside the frustum too.
 *
 * The test: the model's 8 corners (model + 24h) times mat (row vectors), each against the cull frustum of the view
 * ([view + 5Ch]: its 4 side planes the columns of its matrix (+0), the near plane at +80h); culled only when every
 * corner lies past ONE plane by -1e-4 of its own magnitude (a box touching the frustum is never dropped). The first
 * corner inside every plane ends the test (kept) - the common case, one transform. Not testable (kept): no frustum,
 * its +12D4h flag clear, or the model's corner 0 w not [0x2FCB3C]. No rooms / occluder tests (not provable).
 * The shadow volume is built on scratch guest stack below the caller's esp by the game's own 0x2508D0 (the port's row
 * DplShadowVolume, as dpl_cull_hle.c calls it), with the registers and that scratch put back afterwards: a kept part
 * leaves nothing different.
 *
 * What a skipped part changes besides pixels (B7_screen.txt (c)): the record arena and the draw list and their
 * counters (0x3E5088 / 0x3E50A0 / 0x3E3A08..AC / 0x3F0EE0), small-block pool data (0x385F0C, 0x38AB0C), the draw
 * run's record pointer 0x31B874 and 0x269CB0's cache 0x3F0EF4 / 0x3F0EF8, the dead stack. One kept draw a frame
 * sees a different inherited vertex constant: the full-screen pass (vs 31A318) reads c11 (uploaded by the draws before
 * it, from the shared block 0x38B8CC), passed through to a texcoord - the same as with LITTER VIEW CULL (B7 gate).
 *
 *   dpl_m6_part_cull     0 off (default; menu PER-PART CAR CULL), 1 on
 *   dpl_m6_part_tested   once parts tested (cumulative; the port's 5 s line)
 *   dpl_m6_part_culled   of them skipped
 *   dpl_m6_part_shadow   of the tested, how many needed the shadow volume (their box was outside) */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_m6_part_cull = 0;
uint32_t dpl_m6_part_tested, dpl_m6_part_culled, dpl_m6_part_shadow;

#ifndef DPL_M6_PC_TRACE
#define DPL_M6_PC_TRACE(c, view, model, inst, mat, flags, box, shadow, skip) ((void)0)
#endif

void xv_hle_DplShadowVolume(xctx *c);   /* 0x2508D0 (src/dpl_recchain_shadowvol_hle.c) */
#if defined(XH_HARNESS)
void f_002508D0(xctx *c);
#endif

/* one point's plane code: the planes it lies past by -1e-4 of its own magnitude (NaN: not past) */
static unsigned pc_code(const float w[4], const float F[16], const float pl[4])
{
    float q[5];
    for (uint32_t j = 0; j < 4u; ++j) {
        float s = w[0] * F[j];
        s = s + w[1] * F[4u + j];
        s = s + w[2] * F[8u + j];
        q[j] = s + w[3] * F[12u + j];
    }
    {
        float s = pl[0] * w[0];
        s = s + pl[1] * w[1];
        s = s + pl[2] * w[2];
        q[4] = s + pl[3] * w[3];
    }
    const float mag = (w[0] < 0.0f ? -w[0] : w[0]) + (w[1] < 0.0f ? -w[1] : w[1]) + (w[2] < 0.0f ? -w[2] : w[2])
                    + (w[3] < 0.0f ? -w[3] : w[3]);
    const float margin = -1e-4f * (mag > 1.0f ? mag : 1.0f);
    unsigned code = 0;
    for (uint32_t j = 0; j < 5u; ++j) if (q[j] < margin) code |= 1u << j;
    return code;
}

#define PC_SCRATCH 0x280u     /* the shadow volume's scratch below the caller's esp: C, L, the call frame and 0x2508D0's (B7 gate: no write below it) */

/* view: the render view (the 0x251760 call's ecx); model; inst: the local instance copy; mat: the part's draw matrix
 * (the palette's, or inst); flags: the instance's flags (+60h); esp: the caller's esp at its 0x251760 call */
int dpl_m6_part_skip(xctx *restrict c, uint32_t view, uint32_t model, uint32_t inst, uint32_t mat, uint32_t flags,
                     uint32_t esp);
int dpl_m6_part_skip(xctx *restrict c, uint32_t view, uint32_t model, uint32_t inst, uint32_t mat, uint32_t flags,
                     uint32_t esp)
{
    DPL_LOCAL_BASES(c);
    (void)inst;
    if (!model) return 0;
    const uint32_t V = view ? X_M32(view + 0x5Cu) : 0u;
    if (!V || !X_M8(V + 0x12D4u) || X_M32(model + 0x24u + 12u) != X_IMG32(0x002FCB3Cu)) return 0;
    ++dpl_m6_part_tested;
    float M[16], F[16], pl[4], w[8][4];
    for (uint32_t j = 0; j < 16u; ++j) { M[j] = X_MF32(mat + 4u * j); F[j] = X_MF32(V + 4u * j); }
    for (uint32_t j = 0; j < 4u; ++j) pl[j] = X_MF32(V + 0x80u + 4u * j);
    unsigned box = 0x1Fu;
    for (uint32_t k = 0; k < 8u && box; ++k) {        /* the corners in the world: p . M (0x276DB1's order) */
        float p[4];
        for (uint32_t j = 0; j < 4u; ++j) p[j] = X_MF32(model + 0x24u + 0x10u * k + 4u * j);
        for (uint32_t j = 0; j < 4u; ++j) {
            float s = p[0] * M[j];
            s = s + p[1] * M[4u + j];
            s = s + p[2] * M[8u + j];
            w[k][j] = s + p[3] * M[12u + j];
        }
        box &= pc_code(w[k], F, pl);                   /* a corner inside every plane: kept, no more transforms */
    }
    unsigned shadow = 0x1Fu;
    int skip = box != 0u;
    if (skip && (flags & 0x20u)) {
        /* the shadow volume, as 0x251760 builds it: 0x2508D0(corners C in place, -light (4 lanes), 25.0), ecx = view */
        ++dpl_m6_part_shadow;
        static uint32_t keep_mem[PC_SCRATCH / 4u];
        xctx keep;
        memcpy(&keep, c, sizeof keep);
        const uint32_t lo = esp - PC_SCRATCH;
        for (uint32_t k = 0; k < PC_SCRATCH / 4u; ++k) keep_mem[k] = DPL_SM32(lo + 4u * k);
        const uint32_t C = esp - 0x100u, L = esp - 0x110u;   /* 8 x 16 bytes; 16 bytes */
        for (uint32_t k = 0; k < 8u; ++k)
            for (uint32_t j = 0; j < 4u; ++j) { uint32_t u; memcpy(&u, &w[k][j], 4); DPL_SW32(C + 0x10u * k + 4u * j) = u; }
        for (uint32_t j = 0; j < 4u; ++j) { float f = 0.0f - X_MF32(view + 0x280u + 4u * j); uint32_t u; memcpy(&u, &f, 4); DPL_SW32(L + 4u * j) = u; }
        c->r[4] = esp - 0x120u;
        X_PUSH32(0x41C80000u); X_PUSH32(L); X_PUSH32(C);
        c->r[1] = view;
        X_PUSH32(0x002518FCu);                           /* (the return 0x251760's call leaves) */
#if defined(XH_HARNESS)
        { uint32_t s_ = xv_cur_fn; f_002508D0(c); xv_cur_fn = s_; }
#else
        XV_HLE_CALL(0x2508D0u, xv_hle_DplShadowVolume);
#endif
        float sv[8][4];
        for (uint32_t k = 0; k < 8u; ++k)
            for (uint32_t j = 0; j < 4u; ++j) sv[k][j] = X_MF32(C + 0x10u * k + 4u * j);
        for (uint32_t k = 0; k < PC_SCRATCH / 4u; ++k) DPL_SW32(lo + 4u * k) = keep_mem[k];
        memcpy(c, &keep, sizeof keep);
        shadow = 0x1Fu;
        for (uint32_t k = 0; k < 8u && shadow; ++k) shadow &= pc_code(sv[k], F, pl);
        skip = shadow != 0u;
    }
    DPL_M6_PC_TRACE(c, view, model, inst, mat, flags, box, shadow, skip);
    if (skip) ++dpl_m6_part_culled;
    return skip;
}
