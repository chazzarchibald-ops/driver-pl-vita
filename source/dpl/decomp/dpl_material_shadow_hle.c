/* dpl_material_shadow_hle.c - the two vehicle-shadow getters, as Xita entry points with a forced-mode override for the
 * port's menu (SHADOWS: FULL / BLOB ONLY / OFF = [0x3E0048] 0 / 1 / 1 with the blob 1 / 1 / 0).
 *
 * The environment (time-of-day) settings carry two bools per keyframe, VEHICLE_SHADOW (+0x22D) and
 * VEHICLE_BLOB_SHADOW (+0x22E) (parser 0xF5710). Every frame the environment manager [0x339BC4] (0xB75A0, from the
 * world update 0xBD780) interpolates two keyframes into mgr+0x22D0 and 0xB70D0 republishes the bytes through the
 * setters 0x95770 / 0x95790 into [0x30B904] / [0x30B905] (defaults 1 / 1 from 0x95840). The game reads them only
 * through these getters:
 *   0x95780 [0x30B904] VEHICLE_SHADOW: 13 call sites (0x2191E5 .. 0x21C25D, 0x2318A5, 0x232321, 0x232330) - a car's
 *           own volume-shadow flag 0x20 (0x231E00 for the LOD flags 2 and 4);
 *   0x957A0 [0x30B905] VEHICLE_BLOB_SHADOW: 1 call site (0x2320A0, in 0x231E00) - the blob 0x231050 for every LOD
 *           flag but 1 (the farthest).
 * So the bytes cannot be held by writing them; the override is here instead.
 *
 * (the game's instructions are left out here)
 * lift; with the mode at 0 or above, al = the mode's low byte (0 or 1 in use) and the rest of eax is the lift's. */
#include <stdint.h>
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS /* the bases in locals (DPL_LOCAL_BASES): X_G here is not XV_HOST_XPT(), a call with XV_CTX_XPT */
#include "dpl_guest.h"

extern int dpl_vehicle_shadow_mode;   /* -1: the game's [0x30B904]; 0 / 1: forced; 2: PLAYER ONLY (below). Defined in src/dpl_shadow_dist_hle.c (every build; CAR SHADOWS 11-26) */
int dpl_blob_shadow_mode = -1;      /* -1: the game's [0x30B905]; 0 / 1: forced */

/* ---- 0x00095780: VEHICLE_SHADOW ---------------------------------------------------------------------------------- */
/* CAR SHADOWS PLAYER ONLY (material 11-27, decomp/results/player_only_build_1127; R460): dpl_vehicle_shadow_mode 2 = the
 * game's byte for the player's car, 0 for every other car. The getter decides itself, from the car it is asked about:
 * (the game's instructions are left out here)
 * code flushes r[] before DPL_OWN_CALL). The player's car is the car with BOTH links to the player's object p4 =
 * (the game's instructions are left out here)
 * player's current car, so a car the player just left (its 4E4h still p4) is not the player's. Every link is range
 * checked (>= 0x10000, else "not the player"); nothing past the compares is read. Stateless, reads only, no shared write:
 * race-free on any core (the car unit may run in the vehicle job); at worst the frame the player gets in / out decides
 * with the old or the new car. The 3 sites with no car (0x231760's 0x2318A5, 0x231E00's 0x232321 / 0x232330: `this` is
 * 0x4B070's local matrix, esi a part iterator) keep the game's byte (today's value). Mode 1 stays "forced on" (not a
 * row value; the suite's forced test). */
int dpl_vsh_is_player(xctx *c, uint32_t car)
{
    DPL_LOCAL_BASES(c);
    if (car < 0x10000u) return 0;
    const uint32_t p1 = X_M32(0x00339BA8u);       if (p1 < 0x10000u) return 0;
    const uint32_t p2 = X_M32(p1 + 0x1Cu);        if (p2 < 0x10000u) return 0;
    const uint32_t p3 = X_M32(p2 + 0x564u);       if (p3 < 0x10000u) return 0;
    const uint32_t p4 = X_M32(p3 + 0x58u);        if (p4 < 0x10000u) return 0;
    return X_M32(car + 0x4E4u) == p4 && X_M32(p4 + 0x688u) == car;
}
#if defined(XH_HARNESS)
int (*dpl_vsh_probe)(xctx *c, uint32_t ret, uint32_t car, int player);   /* (harness only: the gate's per-car census; returns the decision) */
#endif
void xv_hle_DplVehicleShadowFlag(xctx *c)
{
    DPL_LOCAL_BASES(c);
    uint32_t v = dpl_vehicle_shadow_mode < 0 || dpl_vehicle_shadow_mode == 2 ? (uint32_t)X_M8(0x0030B904u) : (uint32_t)dpl_vehicle_shadow_mode;
    if (dpl_vehicle_shadow_mode == 2) {           /* PLAYER ONLY */
        const uint32_t ret = X_M32(c->r[4]);
        if (ret != 0x002318AAu && ret != 0x00232326u && ret != 0x00232335u) {   /* (the no-car sites keep the game's byte) */
#if defined(XH_HARNESS)
            int pl = dpl_vsh_is_player(c, c->r[6]);
            if (dpl_vsh_probe) pl = dpl_vsh_probe(c, ret, c->r[6], pl);
#else
            const int pl = dpl_vsh_is_player(c, c->r[6]);
#endif
            if (!pl) v = 0;
        }
    }
    c->r[0] = (c->r[0] & ~0xFFu) | (v & 0xFFu);
    X_RET(0);
}

/* ---- 0x000957A0: VEHICLE_BLOB_SHADOW ----------------------------------------------------------------------------- */
void xv_hle_DplBlobShadowFlag(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t v = dpl_blob_shadow_mode < 0 ? (uint32_t)X_M8(0x0030B905u) : (uint32_t)dpl_blob_shadow_mode;
    c->r[0] = (c->r[0] & ~0xFFu) | (v & 0xFFu);
    X_RET(0);
}
