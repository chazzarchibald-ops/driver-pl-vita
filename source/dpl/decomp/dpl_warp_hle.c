/* dpl_warp_hle.c - the dev tools' player warp (the port's "PLAYER TO CAMERA", devtools_warp, 2026-10-26)
 *
 * dpl_player_warp(c, pos, heading): the player's car (driving) or the player's character (on foot) to pos, facing
 * heading (radians, atan2 of the forward row's x and z, as dpl_spawn_ahead), upright, at rest. The height: the
 * ground under pos (the world's collision ray, as the spawner's) plus the height the body has above the ground now
 * (it stands as it stands now); pos[1] itself when no ground is found under it.
 *   Driving: the car's physics body ([car+0x2C], vtable 0x2F6ED8) is the one source of the car's place - the car's
 *   parts and the camera read it every step: its matrix (rows +0x20 right, +0x30 up, +0x40 forward, +0x50 position)
 *   and the copy of the step before (+0x1F0..+0x22C) are written, its angular (+0x60) and linear (+0x70) velocity
 *   cleared. On foot: the character's matrix (rows +0x10 .. position +0x40).
 * Returns 1 moved; 0 when it cannot: no player (not in gameplay, a level loading), the player's vehicle not a car in
 *   the vehicle list or not the player's ([car+0x9C] != 1), a body of another kind, no ground under pos (with
 *   dpl_warp_ground: the place is not streamed in). dpl_warp_last says why.
 * (the game's instructions are left out here)
 * are left as found. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

void xv_call(xctx *c, uint32_t target);

int dpl_warp_ground = 1;       /* 1: the height from the ground under pos (+ the body's height above its ground now) */
uint32_t dpl_warps;            /* statistics: warps made */
int dpl_warp_last;             /* statistics: the last call: 1 car, 2 on foot, <= 0 refused (0 no player, -1 no car
                                * body, -2 not the player's car, -3 an unknown body, -4 no ground
                                * found under pos: not streamed in) */
float dpl_warp_y;              /* statistics: the last warp's height */

static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static uint32_t scratch(xctx *c, uint32_t bytes)
{
    const uint32_t a = (c->r[4] - bytes - 0x10u) & ~0xFu;
    c->r[4] = a;
    return a;
}

/* the ground under (x, z) from the height top: the world's collision ray 0x13880 (as dpl_spawn_hle.c's ground_below:
 */
static int ground_below(xctx *c, float x, float top, float z, float len, float *y)
{
    DPL_LOCAL_BASES(c);
    if (!X_IMG32(0x003268A0u)) return 0;
    const uint32_t sp = c->r[4], ray = scratch(c, 0x80u), res = ray + 0x30u;
    DPL_SW32(ray) = 0u;
    DPL_SW32(ray + 0x04u) = f2u(x); DPL_SW32(ray + 0x08u) = f2u(top); DPL_SW32(ray + 0x0Cu) = f2u(z);
    DPL_SW32(ray + 0x10u) = f2u(1.0f);
    DPL_SW32(ray + 0x14u) = 0u; DPL_SW32(ray + 0x18u) = f2u(-1.0f); DPL_SW32(ray + 0x1Cu) = 0u; DPL_SW32(ray + 0x20u) = 0u;
    DPL_SW32(ray + 0x24u) = f2u(len);
    DPL_SW32(ray + 0x28u) = 0x20u;
    for (uint32_t i = 0; i < 0x40u; i += 4u) DPL_SW32(res + i) = 0u;
    X_PUSH32(4u); X_PUSH32(0u); X_PUSH32(0u); X_PUSH32(0u); X_PUSH32(1u); X_PUSH32(res); X_PUSH32(0x0022A7A6u);
    c->r[1] = X_IMG32(0x003268A0u); c->r[2] = ray;
    xv_call(c, 0x00013880u);
    const int hit = DPL_SM32(res) == 2u;
    if (hit) *y = top - X_MF32(res + 4u);
    c->r[4] = sp;
    return hit;
}

/* the target height: the ground under (x, z) plus the body's height above the ground under it now (from 3 above the
 * body; ray 10 long at the body, 300 long from 200 above the target) */
static int target_y(xctx *c, const float now[3], const float pos[3], float *y)
{
    if (!dpl_warp_ground) { *y = pos[1]; return 1; }
    float g0, g1;
    if (!ground_below(c, pos[0], pos[1] + 200.0f, pos[2], 400.0f, &g1)) return 0;   /* no ground there (not streamed in) */
    const float above = ground_below(c, now[0], now[1] + 3.0f, now[2], 10.0f, &g0) ? now[1] - g0 : 1.0f;
    *y = g1 + (above > 0.0f && above < 5.0f ? above : 1.0f);
    return 1;
}

/* rows right, up, forward, position (4 floats each) at m */
static void put_matrix(xctx *c, uint32_t m, float heading, const float p[3])
{
    DPL_LOCAL_BASES(c);
    const float s = sinf(heading), co = cosf(heading);
    const float v[16] = { co, 0.0f, -s, 0.0f,  0.0f, 1.0f, 0.0f, 0.0f,  s, 0.0f, co, 0.0f,  p[0], p[1], p[2], 1.0f };
    for (uint32_t i = 0; i < 16u; ++i) X_W32(m + 4u * i) = f2u(v[i]);
}

int dpl_player_warp(xctx *c, const float pos[3], float heading)
{
    if (!c || !pos) return 0;
    DPL_LOCAL_BASES(c);
    const uint32_t pm = X_IMG32(0x00339BA8u), actor = pm ? X_M32(pm + 0x1Cu) : 0u;
    const uint32_t h = actor ? X_M32(actor + 0x564u) : 0u, ch = h ? X_M32(h + 0x58u) : 0u;
    if (!ch) { dpl_warp_last = 0; return 0; }
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    const uint32_t car = X_M32(ch + 0x688u);
    int ret = 0;
    if (car) {
        /* the player's car: in the vehicle list, the player's controller (1), its body of the car body's kind */
        const uint32_t vs = X_IMG32(0x00339C10u) ? X_IMG32(0x00339C10u) - 4u : 0u, n = vs ? X_M32(vs + 0x190u) : 0u;
        uint32_t listed = 0;
        for (uint32_t i = 0; i < n && i < 256u; ++i) if (X_M32(vs + 0x10u + 12u * i) == car) listed = 1;
        const uint32_t body = X_M32(car + 0x2Cu);
        if (!listed || !body) dpl_warp_last = -1;
        else if (X_M32(car + 0x9Cu) != 1u) dpl_warp_last = -2;
        else if (X_M32(body) != 0x002F6ED8u || X_M32(body + 0x244u) != car) dpl_warp_last = -3;
        else {
            const float now[3] = { X_MF32(body + 0x50u), X_MF32(body + 0x54u), X_MF32(body + 0x58u) };
            float p[3] = { pos[0], pos[1], pos[2] };
            if (!target_y(c, now, pos, &p[1])) { dpl_warp_last = -4; goto out; }
            put_matrix(c, body + 0x20u, heading, p);
            put_matrix(c, body + 0x1F0u, heading, p);
            for (uint32_t i = 0; i < 3u; ++i) X_W32(body + 0x34Cu + 4u * i) = f2u(p[i]);   /* the third copy */
            const uint32_t rb = X_M32(body + 0xA0u);   /* the physics engine's rigid body: the state the step integrates */
            if (rb) {
                const float o[3] = { X_MF32(rb + 0x40u), X_MF32(rb + 0x44u), X_MF32(rb + 0x48u) };
                float lo[3], hi[3];
                for (uint32_t k = 0; k < 3u; ++k) { lo[k] = X_MF32(rb + 0x50u + 4u * k); hi[k] = X_MF32(rb + 0x60u + 4u * k); }
                const float r = sqrtf((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[2] - lo[2]) * (hi[2] - lo[2])) * 0.5f;
                put_matrix(c, rb + 0x10u, heading, p);                              /* rows +0x10..+0x3C, position +0x40 */
                for (uint32_t k = 0; k < 3u; ++k) {
                    const float cen = 0.5f * (lo[k] + hi[k]) - o[k] + p[k], half = k == 1u ? 0.5f * (hi[k] - lo[k]) : r;
                    X_W32(rb + 0x50u + 4u * k) = f2u(cen - half);                   /* its bounds, around the new place */
                    X_W32(rb + 0x60u + 4u * k) = f2u(cen + half);
                    X_W32(rb + 0x80u + 4u * k) = f2u(p[k]);                         /* the position's second copy */
                    X_W32(rb + 0x90u + 4u * k) = 0u;                                /* linear velocity */
                    X_W32(rb + 0xA0u + 4u * k) = 0u;                                /* angular velocity */
                }
                for (uint32_t k = 0; k < 12u; ++k) X_W32(rb + 0xF0u + 4u * k) = X_M32(rb + 0x10u + 4u * k);   /* rotation copy */
            }
            for (uint32_t i = 0; i < 0x20u; i += 4u) X_W32(body + 0x60u + i) = 0u;   /* angular, linear velocity */
            dpl_warp_y = p[1]; dpl_warp_last = 1; ret = 1;
        }
    } else {
        const float now[3] = { X_MF32(ch + 0x40u), X_MF32(ch + 0x44u), X_MF32(ch + 0x48u) };
        float p[3] = { pos[0], pos[1], pos[2] };
        if (!target_y(c, now, pos, &p[1])) { dpl_warp_last = -4; goto out; }
        put_matrix(c, ch + 0x10u, heading, p);
        dpl_warp_y = p[1]; dpl_warp_last = 2; ret = 1;
    }
out:
    if (ret) ++dpl_warps;
    memcpy(c->r, keep, sizeof keep);
    return ret;
}
