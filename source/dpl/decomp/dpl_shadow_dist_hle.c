/* dpl_shadow_dist_hle.c - material 11-22: SHADOW DISTANCE (NOT EXACT; a user option, default FULL). See dpl_shadow_dist.h.
 *
 * The rule (decomp/results/shadow_distance_1122). A volume record (bin 20h) has its world matrix in component 3 (rec +
 * 58h, 0x25CE70's copy - the matrix the volume is drawn with) and its model's box (the first and last corner, model + 24h
 * / + 94h, as 0x25B340 reads them). Its caster's sphere: the box centre through the matrix, radius = half the diagonal x
 * the matrix's largest row length. Cut when |centre - camera|^2 > (S + radius)^2 (the camera: view + 190h, the point the
 * game's LOD distance 0x25CB30 uses) - unless the caster holds the player's car: the player's position,
 * [[[[0x339BA8]+1Ch]+564h]+58h] + 40h (src/dpl_physics_tprobe.c's "player"), read only for a cut candidate, every link
 * checked; |centre - player|^2 <= (radius + 3)^2 keeps it, and an unreadable link keeps it too (never cut when unsure).
 * A non-finite value anywhere keeps the caster (the comparisons fail).
 * v2 (cost, the coordinator 11-22): each object - component 3 [c3, c3 + 3Ch), the box [model + 24h, model + A0h), the
 * camera [view + 190h, view + 19Ch) - through one host pointer when it lies on one guest page (fx_one_page's rules,
 * src/dpl_effect_core.h), else per load through the page table (counted: dpl_shadow_dist_n[5]); a caster within S is
 * kept before its radius is worked out (radius >= 0, so (S + radius)^2 >= S^2: the same decision as v1, NaN included);
 * the typed entry's bin test before any other work. Cost (compiled, Vita): README.
 * The harness (XH_HARNESS): xh_sd_cam_on / xh_sd_cam replace the camera (the far-camera gate), xh_sd_obs sees every
 * decision (centre, radius - negative when not worked out - cut), xh_sd_path counts the paths - stand-ins only. */
#include <stdint.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_shadow_dist.h"
int dpl_shadow_dist = 0;                       /* exported: the menu row SHADOW DISTANCE (the Port), default FULL */
uint32_t dpl_shadow_dist_n[6];
int dpl_shadow_buildings = 1;                  /* exported: the menu row BUILDING SHADOWS (11-26), default ON */
int dpl_vehicle_shadow_mode = -1;              /* exported: CAR SHADOWS (11-26), -1 ALL (the game's [0x30B904], the row default), 0 OFF;
                                                * read by the getter row DplVehicleShadowFlag (src/dpl_material_shadow_hle.c, not in
                                                * every build) - defined here, in every build, so the drivers' test links everywhere */
uint32_t dpl_shadow_class_n[3];
#if defined(XH_HARNESS)
int xh_sd_cam_on; float xh_sd_cam[3];          /* the camera replaced (tests) */
void (*xh_sd_obs)(xctx *c, const float w[3], float radius, int cut);   /* every decision (tests) */
uint32_t xh_sd_path[4];                        /* (tests) typed entries, objects through a host pointer, objects per load, typed volume records */
#define SD_PATH(i) (++xh_sd_path[i])
int xh_shc_census;                             /* (tests) count every typed add: xh_shc_bins[caller][bin] */
uint32_t xh_shc_bins[8][64];                   /* caller: 0x25E670 (ret 0x25E75F) for 0 a world caster (its [esp+60h] 0x25F9F0), 3 a
                                                * car (0x25EEAD), 4 0x25E770's (0x25EAAB), 5 other; 1 0x25EEC0 (0x25EFFB), 2 0x25E770's own add (0x25EA65), 7 other */
#else
#define SD_PATH(i) ((void)0)
#endif
static const float k_sd_s[4] = { 0.0f, 60.0f, 45.0f, 30.0f };

/* the decision from the loaded values */
static inline __attribute__((always_inline)) int sd_cut(xctx *c, const float lo[3], const float hi[3], const float m[12], const float cam_in[3])
{
    const float S = k_sd_s[dpl_shadow_dist & 3];
    const float cx = 0.5f * (lo[0] + hi[0]), cy = 0.5f * (lo[1] + hi[1]), cz = 0.5f * (lo[2] + hi[2]);
    float w[3];                                              /* (unrolled: the values stay in registers) */
    w[0] = cx * m[0] + cy * m[3] + cz * m[6] + m[9];
    w[1] = cx * m[1] + cy * m[4] + cz * m[7] + m[10];
    w[2] = cx * m[2] + cy * m[5] + cz * m[8] + m[11];
    const float *cam = cam_in;
#if defined(XH_HARNESS)
    if (xh_sd_cam_on) cam = xh_sd_cam;
#endif
    const float dx = w[0] - cam[0], dy = w[1] - cam[1], dz = w[2] - cam[2], d2 = dx * dx + dy * dy + dz * dz;
    ++dpl_shadow_dist_n[0];
    int cut = 0;
    float rad = -1.0f;
    if (S > 0.0f && !(d2 <= S * S)) {                        /* within S: kept whatever its radius */
        const float hx = 0.5f * (hi[0] - lo[0]), hy = 0.5f * (hi[1] - lo[1]), hz = 0.5f * (hi[2] - lo[2]);
        const float l0 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2], l1 = m[3] * m[3] + m[4] * m[4] + m[5] * m[5];
        const float l2 = m[6] * m[6] + m[7] * m[7] + m[8] * m[8];
        float sc = 0.0f;                                     /* the largest row length (squared), rows in order */
        if (l0 > sc) sc = l0;
        if (l1 > sc) sc = l1;
        if (l2 > sc) sc = l2;
        rad = sqrtf((hx * hx + hy * hy + hz * hz) * sc);
        if (d2 > (S + rad) * (S + rad)) {                    /* a cut candidate (NaN: no) - the player's car first */
            DPL_LOCAL_BASES(c);
            const uint32_t p1 = X_M32(0x00339BA8u);
            const uint32_t p2 = p1 >= 0x10000u ? X_M32(p1 + 0x1Cu) : 0u;
            const uint32_t p3 = p2 >= 0x10000u ? X_M32(p2 + 0x564u) : 0u;
            const uint32_t p4 = p3 >= 0x10000u ? X_M32(p3 + 0x58u) : 0u;
            if (p4 < 0x10000u) ++dpl_shadow_dist_n[3];      /* unreadable: kept */
            else {
                const float ex = w[0] - X_MF32(p4 + 0x40u), ey = w[1] - X_MF32(p4 + 0x44u), ez = w[2] - X_MF32(p4 + 0x48u);
                if (ex * ex + ey * ey + ez * ez <= (rad + 3.0f) * (rad + 3.0f)) ++dpl_shadow_dist_n[2];   /* the player's car: kept */
                else { ++dpl_shadow_dist_n[1]; cut = 1; }
            }
        }
    }
#if defined(XH_HARNESS)
    if (xh_sd_obs) xh_sd_obs(c, w, rad, cut);
#endif
    (void)rad;
    return cut;
}
int dpl_shadow_dist_cut(xctx *c, const float lo[3], const float hi[3], const float m[12], const float cam[3])
{
    return sd_cut(c, lo, hi, m, cam);
}

/* 1: [a, a + n) can go through one host pointer (X_G(a)), 0: the per-load path - fx_one_page's rules: one guest page;
 * in checked builds no address policy on it and no write watch; never while the harness's read observers are on (they
 * see every dword on the per-load path) nor in a worker build (its read sets). A page crossing is counted. Reads only:
 * nothing stores between the translation and the loads. */
#if defined(DPL_WORKER)
#define SD_ONE_PAGE(a, n) 0
#else
#if defined(XV_CHECK_GUEST_ADDRESS)
#define SD_PAGE_POLICY(a) (XV_ADDRESS_NEEDS_POLICY((a), xpt_[(a) >> 12]) || xv_watch_len)
#else
#define SD_PAGE_POLICY(a) 0
#endif
#if defined(XH_HARNESS)
#define SD_PAGE_OBS xh_rd_on
#else
#define SD_PAGE_OBS 0
#endif
#define SD_ONE_PAGE(a, n) (((a) & 0xFFFu) + (n) > 0x1000u ? (++dpl_shadow_dist_n[5], 0) : !(SD_PAGE_POLICY(a) || SD_PAGE_OBS))
#endif
/* the loads, unrolled with constant offsets (RD(o): the float at the object's base + o, by either path) */
#define SD_M12(RD) (m[0] = RD(0x00u), m[1] = RD(0x04u), m[2] = RD(0x08u), m[3] = RD(0x10u), m[4] = RD(0x14u), m[5] = RD(0x18u), \
                    m[6] = RD(0x20u), m[7] = RD(0x24u), m[8] = RD(0x28u), m[9] = RD(0x30u), m[10] = RD(0x34u), m[11] = RD(0x38u))
#define SD_BOX(RD) (lo[0] = RD(0x00u), lo[1] = RD(0x04u), lo[2] = RD(0x08u), hi[0] = RD(0x70u), hi[1] = RD(0x74u), hi[2] = RD(0x78u))
#define SD_CAM(RD) (cam[0] = RD(0x00u), cam[1] = RD(0x04u), cam[2] = RD(0x08u))
static inline __attribute__((always_inline)) int sd_obj(xctx *c, uint32_t c3, uint32_t model, uint32_t view)
{
    DPL_LOCAL_BASES(c);
    const uint32_t b = model + 0x24u, v = view + 0x190u;
    float lo[3], hi[3], m[12], cam[3];
#define SD_HP(p, o) (*(const xf32_u *)((p) + (o)))          /* (x86 data: any alignment) */
#define SD_PM(o) SD_HP(pm, o)
#define SD_XM(o) X_MF32(c3 + (o))
    if (SD_ONE_PAGE(c3, 0x3Cu)) { const uint8_t *const pm = (const uint8_t *)X_G(c3); SD_PATH(1); SD_M12(SD_PM); }   /* component 3: [c3, c3 + 3Ch) */
    else { SD_PATH(2); SD_M12(SD_XM); }
#define SD_PB(o) SD_HP(pb, o)
#define SD_XB(o) X_MF32(b + (o))
    if (SD_ONE_PAGE(b, 0x7Cu)) { const uint8_t *const pb = (const uint8_t *)X_G(b); SD_PATH(1); SD_BOX(SD_PB); }      /* the box: [model + 24h, model + A0h) */
    else { SD_PATH(2); SD_BOX(SD_XB); }
#define SD_PC(o) SD_HP(pc, o)
#define SD_XC(o) X_MF32(v + (o))
    if (SD_ONE_PAGE(v, 12u)) { const uint8_t *const pc = (const uint8_t *)X_G(v); SD_PATH(1); SD_CAM(SD_PC); }        /* the camera: [view + 190h, view + 19Ch) */
    else { SD_PATH(2); SD_CAM(SD_XC); }
    return sd_cut(c, lo, hi, m, cam);
}
int dpl_shadow_dist_obj(xctx *c, uint32_t c3, uint32_t model, uint32_t view)
{
    return sd_obj(c, c3, model, view);
}
/* the typed entry: the bin test first (most 0x25E570 calls add other records), the rest out of line */
static int __attribute__((noinline)) sd_rec_vol(xctx *c, uint32_t rec, uint32_t model)
{
    DPL_LOCAL_BASES(c);
    SD_PATH(3);
    const uint32_t c3 = X_M32(rec + 0x58u);
    if (!c3 || !model) return 0;
    const uint32_t view = X_M32(0x0039FC78u + 4u * X_M32(rec + 4u));
    const int cut = sd_obj(c, c3, model, view);
    if (cut) ++dpl_shadow_dist_n[4];
    return cut;
}
int dpl_shadow_dist_rec(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t rec = DPL_SM32(c->r[4] + 4u);
    SD_PATH(0);
#if defined(XH_HARNESS)
    if (xh_shc_census) {
        const uint32_t r = DPL_SM32(c->r[4]), r60 = r == 0x0025E75Fu ? DPL_SM32(c->r[4] + 0x60u) : 0u;
        ++xh_shc_bins[r == 0x0025E75Fu ? (r60 == 0x0025F9F0u ? 0 : r60 == 0x0025EEADu ? 3 : r60 == 0x0025EAABu ? 4 : 5)
                      : r == 0x0025EFFBu ? 1 : r == 0x0025EA65u ? 2 : 7][X_M32(rec + 0x34u) & 63u];
    }
#endif
    if (X_M32(rec + 0x34u) != 0x20u) return 0;               /* not a volume record (0x25E670 set bin 20h) */
    if (!dpl_vehicle_shadow_mode && DPL_SM32(c->r[4]) == 0x0025EFFBu) { ++dpl_shadow_class_n[2]; return 1; }   /* CAR SHADOWS OFF: a driver's volume (0x25EEC0's add) */
    if (!dpl_shadow_dist) return 0;
    return sd_rec_vol(c, rec, DPL_SM32(c->r[4] + 8u));
}
/* BUILDING SHADOWS OFF at the typed row 0x25E670's entry (DPL_SHC_670): a world caster (return 0x25F9F0, 0x25F630's call)
 * (the game's instructions are left out here)
 * past the return address and the 12 argument bytes, every other register as it was. Its callers (0x25EAAB, 0x25EEAD,
 * 0x25F9F0) do not read eax after the call. */
int dpl_shadow_class_670(xctx *c)
{
    DPL_LOCAL_BASES(c);
    if (DPL_SM32(c->r[4]) != 0x0025F9F0u) return 0;
    c->r[0] = X_M32(0x003E0048u);
    c->r[4] += 16u;
    ++dpl_shadow_class_n[0];
    return 1;
}
