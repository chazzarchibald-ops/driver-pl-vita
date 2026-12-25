/* dpl_fxlist.h - the car smoke switches, as read hooks in the effects render's timed copy (src/dpl_fxsplit_hle.c,
 * tools/timed_copy.py --hook; the row 0x11EAB0).
 *
 * The effects object E = [[0x339AB8] + 4] (0x26A0 bytes, constructor 0x11D4A0) keeps its emitters in category lists;
 * 0x11EAB0 (called once a frame from the slot traversal, 0x1C9D50) jumps to 0x11E0A0, which draws each list in turn.
 * A list at E + X is a fixed-capacity vector: entries of 8 bytes from E + X + 4, the end pointer at E + Y, count =
 * (end - (E + X)) >> 3; entry +4 -> P, [[P]] = the emitter. An emitter's capacity is at +8, its live count at +0x18,
 * its position at +0x20. Every smoke quad is in dynamic vertex slot 0x16 (texture 0x8310CF48, vs 0x3192F8, quad
 * lists), appended by the generic emitter draw 0x128920 (0x264490 -> 0x26A910 -> 0x255170).
 *
 * The three car lists (identified on vita_3 - burnout - and vita_4 - damaged car - by the emitters' positions and
 * capacities against the census draws):
 *   E + 0x2284 (end +0x22B4), drawn at 0x11E396 by 0x128920: TYRE SMOKE - two per car (the driven wheels: the
 *     emitters sit at the rear wheels' contact points), 60 particles each (the burnout's two 240-vertex draws).
 *   E + 0x21D0 (end +0x21E8), drawn at 0x11E222 by 0x123E20: ENGINE (damage) SMOKE - one per damaged car, in the
 *     engine bay, 25 particles (vita_4's 100-vertex draw).
 *   E + 0x21FC (end +0x222C), drawn at 0x11E286 by 0x128920: one per car, 30 particles, ~0.3 m above the wheel
 *     emitters and off the car's centre line at the back - most likely the EXHAUST (not confirmed on screen).
 * A switch at 0 makes that list read as empty in the draw only: the hooked load of its end pointer gives E + X, so
 * count = 0 and the loop is skipped - the original's own path for an empty list. The emitters keep running (spawning,
 * ageing) and reappear at once when the switch is set again. 1 = the lift exactly. Nothing else changes.
 * STEPS OWED (recchain 2026-12-12, RULINGS_1211_ADD49 DD5): the tick adds to each emitter's +98h and only the drawer takes whole steps
 * off, so a list kept off owed hundreds, all run in the first frame after it came back. Off, the drawer now drops the whole steps
 * itself each frame and keeps the fraction (below 1, as after a draw). */
#pragma once
#include <stdint.h>

extern int dpl_fx_tyre_smoke;      /* 1 (default): drawn; 0: list E + 0x2284 not drawn */
extern int dpl_fx_engine_smoke;    /* 1 (default): drawn; 0: list E + 0x21D0 not drawn */
extern int dpl_fx_exhaust_smoke;   /* 1 (default): drawn; 0: list E + 0x21FC not drawn */

 
#define DPL_FX_OFF(c, L, end, two) dpl_fx_owed((c), (L), X_M32((L) + (end)), (end), (two))
static inline uint32_t dpl_fx_owed(xctx *c, uint32_t L, uint32_t stop, uint32_t end, int two)
{
    uint8_t *const xram_ = g_xram; const uint32_t *const xpt_ = XV_XPT(c); (void)xram_; (void)xpt_; (void)c;   /* as every generated body */
    if (stop >= L && stop - L <= end)
        for (uint32_t p = L + 4u; p < stop; p += 8u) {
            const uint32_t q = X_M32(X_M32(p));
            for (int i = 0; i <= two; ++i) {
                const uint32_t em = X_M32(q + 4u * (uint32_t)i);
                const float f = em ? X_MF32(em + 0x98u) : 0.0f;
                if (f >= 1.0f && f < 8388608.0f) X_WF32(em + 0x98u) = f - (float)(int32_t)f;
            }
        }
    return L;
}

/* (the game's instructions are left out here)
 * [ebx+22B4h] (ebx = E) */
#define DPL_RT_FX_ENGINE(c, live)  (dpl_fx_engine_smoke ? (live) : DPL_FX_OFF(c, (c)->r[0] + 0x21D0u, 0x18u, 1))
#define DPL_RT_FX_EXHAUST(c, live) (dpl_fx_exhaust_smoke ? (live) : DPL_FX_OFF(c, (c)->r[3] + 0x21FCu, 0x30u, 0))
#define DPL_RT_FX_TYRE(c, live)    (dpl_fx_tyre_smoke ? (live) : DPL_FX_OFF(c, (c)->r[3] + 0x2284u, 0x30u, 0))
