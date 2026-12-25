/* dpl_fast_shadows_hle.c - material 11-22: FAST SHADOWS (NOT EXACT; a user option, default OFF). See dpl_fast_shadows.h; the
 * design, pictures and the GPU's agreement: decomp/results/fast_shadows_1121 (README 552c879e30b8) and
 * xita_retail/research/gpu_fastshadow_1121/ANSWERS_GPU.txt; this build: decomp/results/fast_shadows_build_1122.
 *
 * At 24B2F4 (0x24AFCB, the region thread), with dpl_fast_shadows on, the mode-8 re-light walk is not made; the render's
 * shadow-quad record darkens every main-target pixel whose stencil is >= 1 (the volumes' result) by K, in the walk's
 * place in the ring. K per channel: 1 - (1 - K0) x S / S0, clamped to [0.4, 1] (a non-finite value: 1, no darkening),
 * K0 = (0.72, 0.67, 0.61) the ground-dominated median of FULL's own darkening (fast_shadows_1121 data/k_measured), S0 =
 * (0.95, 0.76, 0.57) the fixtures' sun, S = this frame's sun colour [ctx+410h] - read where 0x24AFCB saved it, its frame's
 * [ebp-40h] block's second vec4 = [ebp-30h] (0x24A965 has zeroed the context's own copy by 24B2F4; 0x24A99A restores it
 * after). So shadows fade with a weaker sun; nights have no volume records, so the block is not reached at all.
 *
 * The render's half (the GPU session's package): `void xd3d_r_shadow_quad(const float k[3]);` and the capability `int
 * dpl_render_shq = 1;` - strong references (shared src takes no weak ones): this file links only with a render that
 * has them, so both halves land in one build. dpl_render_shq read 0: one [fail] line (through dpl_fast_shadows_log, the
 * Port's logger) and the walk as today. The harness (no render): stand-ins under XH_HARNESS - xh_render_shq and the hook
 * xh_shadow_quad (NULL: nothing drawn), set by tests.
 * TWO ERAS (12-24, ADD96 BA403 / BA406): the numbers above are 1978's. 2006 has its own pair: K0 = (0.73, 0.73, 0.71), FULL's darkening of the sunlit ground on two
 * 2006 day snapshots (snap32 0.725 0.722 0.706, snap33 0.739 0.736 0.721: re-lit over lit colour of the same surface, results/staged_fastsh06_1224), S0 = (0.80, 0.83, 0.90)
 * their sun. The era: the dword P + 0x13BC, P = [0x339B8C] (0 = 2006, else 1978; no P: 1978).
 * Counters: dpl_fast_shadows_n[0] quads drawn (walks not made), [1] refused (no quad record: the walk made). */
#include <stdint.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_guest.h"
#include "dpl_fast_shadows.h"
int dpl_fast_shadows = 0;                        /* exported: the menu row FAST SHADOWS (the Port), default OFF */
void (*dpl_fast_shadows_log)(const char *line);  /* the Port's logger (as dpl_f4_log): the [fail] line, once a run */
uint32_t dpl_fast_shadows_n[2];
#if defined(XH_HARNESS)
int xh_render_shq;                             /* the harness's stand-in for the render's capability (tests set it) */
void (*xh_shadow_quad)(const float k[3]);      /* ... and for its record (NULL: nothing drawn) */
#define FS_SHQ() (xh_render_shq)
#define FS_QUAD(k) do { if (xh_shadow_quad) xh_shadow_quad(k); } while (0)
#else
extern int dpl_render_shq;
void xd3d_r_shadow_quad(const float k[3]);
#define FS_SHQ() (dpl_render_shq)
#define FS_QUAD(k) xd3d_r_shadow_quad(k)
#endif
static const float k_fs_k0[3] = { 0.72f, 0.67f, 0.61f }, k_fs_s0[3] = { 0.95f, 0.76f, 0.57f };
static const float k_fs_k06[3] = { 0.73f, 0.73f, 0.71f }, k_fs_s06[3] = { 0.80f, 0.83f, 0.90f };   /* 2006 */
/* K from the frame's sun colour s (exported for tests) */
static void fs_k(const float s[3], float k[3], const float k0[3], const float s0[3])
{
    for (int i = 0; i < 3; ++i) {
        const float v = 1.0f - (1.0f - k0[i]) * s[i] / s0[i];
        k[i] = v >= 0.4f ? (v <= 1.0f ? v : 1.0f) : (v < 0.4f ? 0.4f : 1.0f);   /* NaN: 1 */
    }
}
void dpl_fast_shadows_k(const float s[3], float k[3]) { fs_k(s, k, k_fs_k0, k_fs_s0); }          /* 1978 */
void dpl_fast_shadows_k06(const float s[3], float k[3]) { fs_k(s, k, k_fs_k06, k_fs_s06); }      /* 2006 */
int dpl_fast_shadows_walk(xctx *c)
{
    if (!FS_SHQ()) {
        ++dpl_fast_shadows_n[1];
        static int told;
        if (!told && dpl_fast_shadows_log) {
            told = 1;
            dpl_fast_shadows_log("[fail] [fastsh] FAST SHADOWS is on but the render has no shadow-quad record (dpl_render_shq 0): "
                               "the re-light walk runs as today");
        }
        return 1;
    }
    DPL_LOCAL_BASES(c);
    float s[3], k[3];
    for (uint32_t i = 0; i < 3u; ++i) s[i] = X_MF32(c->r[5] - 0x30u + 4u * i);   /* 0x24AFCB's [ebp-30h]: the saved sun */
    const uint32_t P = X_IMG32(0x00339B8Cu);                      /* the progress object: its era */
    if (P && X_M32(P + 0x13BCu) == 0u) dpl_fast_shadows_k06(s, k); else dpl_fast_shadows_k(s, k);
    FS_QUAD(k);
    ++dpl_fast_shadows_n[0];
    return 0;
}
