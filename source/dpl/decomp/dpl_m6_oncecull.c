/* dpl_m6_oncecull.c (M6, 2026-11-11) - LITTER VIEW CULL: the litter the view cannot see adds no draw records.
 * Pixel-exact, NOT memory-identical; default ON since R436 (device A/B 11-12; results/staged_m6_oncecull/README.txt,
 * results/staged_m6_oncecull_on/README.txt).
 *
 * The batch cull lists an instance whose flags (+60h) have bit 0x100 ("once") without any frustum test, and its flush
 * then adds the instance's records (0x260060) whatever the view. The litter slot 0x1AA2D0 lists its items that way
 * (flags 0x104) after its own cull, which tests one direction only (behind the camera: 0x1AA43D / 0x1AA670), so the
 * items in the cells beside the camera are drawn too: ~48 % of the litter's draws rasterise nothing (B6b,
 * experiments/m6_dswp/b6/B6b_empty_draws.txt).
 *
 * With dpl_m6_once_cull set, the flush asks dpl_m6_once_skip about each listed pair before its record add: a litter
 * pair (flags & 0xFFFF == 0x104) whose box - the model's 8 corners (model + 24h) times the instance matrix (+0, row
 * vectors), as the cull computes them - lies wholly outside one plane of the view's frustum is skipped (no records).
 * The frustum is 0x1E0F20's: the cull view [view + 5Ch], its 4 side planes the columns of its matrix (+0) and the near
 * plane at +80h, a corner outside where the plane's value is negative. Culled only past a margin (every corner below
 * -1e-4 of its own magnitude), so a box touching the frustum is never dropped; never skipped when the view's frustum
 * flag (+12D4h) is clear or the model's corner 0 w is not [0x2FCB3C] (the cull's own skip). Car parts (flags 0x102)
 * and every other once instance are left as the game lists them.
 *
 * What changes (B6c, experiments/m6_dswp/b6/B6c_writeset.txt): the record arena, the draw list, the arena's used
 * offset 0x3E5088, the record serial 0x3E50A0, the renderer queue's record pointers 0x3E3A08..0x3E3AAC, the draw run's
 * span end 0x3F0EE0 and the dead stack - nothing else. The unstable draw sort 0x255D3C can order exact ties
 * differently with fewer entries.
 *
 * Callers: the flush's typed per-pair loop (src/dpl_cull_hle.c) and dpl_radd_flush_native (src/dpl_radd_native_hle.c),
 * both `if (dpl_m6_once_cull && dpl_m6_once_skip(c, pair, [S + 14h]))`. Switch 0: one load a pair, nothing else.
 *   dpl_m6_once_cull     0 off, 1 on (default since R436; menu LITTER VIEW CULL, default 1 = this initializer)
 *   dpl_m6_once_tested   litter pairs tested (cumulative; the port's 5 s line)
 *   dpl_m6_once_culled   of them skipped
 *
 * M6-22 (12-15, ADD96 BA55): the same test, cheaper, decisions unchanged. (1) The instance matrix, the view matrix, the
 * near plane and each of the model's corners are read as one block when it lies in one guest page (one translation, not
 * one a word; per word as before across a page end, and always under XV_CHECK_GUEST_ADDRESS). (2) After corner 0 only
 * the planes still in `all` are evaluated: each value is computed by the same expression in the same order as before,
 * and a plane outside `all` can no longer change the result. Checked on 21 states: every call's decision as before,
 * 190-270 ARM instructions less a test (results/oncecull_cheap_m622_1215). A bounding-sphere pre-test was priced and
 * NOT taken: a kept item is decided at its first corner (1.0-1.1 corners a kept test), so where the cull loses a sphere
 * would cost more than it saves; the cost there is the reads. */
#include <stdint.h>
#include "xv_x86rt.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_m6_once_cull = 1;
/* n words from guest a into d: one translation when the block is in one page (M6-22) */
#ifndef XV_CHECK_GUEST_ADDRESS
#define M6_RDF(d, a, n) do { const uint32_t a_ = (uint32_t)(a); \
    if ((a_ & 0xFFFu) <= 0x1000u - 4u * (n)) { const xf32_u *const g_ = (const xf32_u *)X_G(a_); for (uint32_t i_ = 0; i_ < (n); ++i_) (d)[i_] = g_[i_]; } \
    else for (uint32_t i_ = 0; i_ < (n); ++i_) (d)[i_] = X_MF32(a_ + 4u * i_); } while (0)
#else
#define M6_RDF(d, a, n) do { const uint32_t a_ = (uint32_t)(a); for (uint32_t i_ = 0; i_ < (n); ++i_) (d)[i_] = X_MF32(a_ + 4u * i_); } while (0)
#endif
uint32_t dpl_m6_once_tested, dpl_m6_once_culled;

int dpl_m6_once_skip(xctx *restrict c, uint32_t pair, uint32_t view);
int dpl_m6_once_skip(xctx *restrict c, uint32_t pair, uint32_t view)
{
    DPL_LOCAL_BASES(c);
    const uint32_t inst = X_M32(pair), model = X_M32(pair + 4u);
    if (!inst || !model || (X_M32(inst + 0x60u) & 0xFFFFu) != 0x104u) return 0;
    const uint32_t V = view ? X_M32(view + 0x5Cu) : 0u;
    if (!V || !X_M8(V + 0x12D4u) || X_M32(model + 0x24u + 12u) != X_IMG32(0x002FCB3Cu)) return 0;
    ++dpl_m6_once_tested;
    float M[16], F[16], pl[4];
    M6_RDF(M, inst, 16u);
    M6_RDF(F, V, 16u);
    M6_RDF(pl, V + 0x80u, 4u);
    unsigned all = 0x1Fu;                           /* the planes every corner so far lies past */
    for (uint32_t k = 0; k < 8u && all; ++k) {
        float p[4], w[4], q[5];
        M6_RDF(p, model + 0x24u + 0x10u * k, 4u);
        for (uint32_t j = 0; j < 4u; ++j) {         /* the corner in the world: p . M */
            float s = p[0] * M[j];
            s = s + p[1] * M[4u + j];
            s = s + p[2] * M[8u + j];
            w[j] = s + p[3] * M[12u + j];
        }
        for (uint32_t j = 0; j < 4u; ++j) {         /* its side-plane values: w . F (the columns of the cull matrix) */
            if (!(all & (1u << j))) { q[j] = 0.0f; continue; }   /* (M6-22: a plane already left out cannot matter) */
            float s = w[0] * F[j];
            s = s + w[1] * F[4u + j];
            s = s + w[2] * F[8u + j];
            q[j] = s + w[3] * F[12u + j];
        }
        if (all & 0x10u) {
            float s = pl[0] * w[0];
            s = s + pl[1] * w[1];
            s = s + pl[2] * w[2];
            q[4] = s + pl[3] * w[3];
        } else q[4] = 0.0f;
        const float mag = (w[0] < 0.0f ? -w[0] : w[0]) + (w[1] < 0.0f ? -w[1] : w[1]) + (w[2] < 0.0f ? -w[2] : w[2])
                        + (w[3] < 0.0f ? -w[3] : w[3]);
        const float margin = -1e-4f * (mag > 1.0f ? mag : 1.0f);
        unsigned code = 0;
        for (uint32_t j = 0; j < 5u; ++j) if (q[j] < margin) code |= 1u << j;   /* NaN: not past: kept */
        all &= code;
    }
    if (!all) return 0;
    ++dpl_m6_once_culled;
    return 1;
}
