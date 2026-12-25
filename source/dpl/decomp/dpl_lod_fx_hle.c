/* dpl_lod_fx_hle.c - the particle effects' spawns as rows, with the port's car-smoke switch and a spawn log.
 *
 * The particle system is the singleton [0x339AF0] (src/dpl_particles_hle.c has the draw side). Its effect definitions
 * (sfx\particleeffects.ppx; 42 in the fixtures) are entries of 0x210 bytes from +0x18, their count at +0x6738; an
 * entry's first word points at the definition's data D: D+4 the effect id (0x168D0A87.., hashes), D+8 flags (bit 0:
 * looping, bit 1: fades with distance). Every effect is started through one of two calls, thiscall ecx = the system,
 * (the game's instructions are left out here)
 *   0x134A40 - a one-shot effect: the definition (0x134390) must exist and NOT be looping, else out = {0, 0};
 *   0x1349F0 - a looping effect (kept by its owner, released with 0x134280): the definition must be looping.
 * then 0x1347E0 creates the instance. The vehicle code starts 0x168D0A97 (0x190860, twice) and 0x168D0A9C (0x18EDB0)
 * from the update 0x192E70 of the class with vtable 0x2F4A94, the looping 0x168D0AA9 (0x19D780, kept at +0xF4,
 * released by 0x19DC10) and 0x168D0AAB (0x19F923); 0x196140 / 0x19A900 take ids from data. Which of them are the
 * tyre / exhaust / damage smoke is not traced statically: the spawn log below shows it on the device.
 *
 * dpl_fx_car_smoke (the port's switch, default 1): 0 = a spawn of an id in dpl_fx_car_ids[0 .. dpl_fx_car_n) takes
 * the original's own "no such definition" path (the call runs with id 0, which no definition has: out = {0, 0},
 * eax = out - what every caller already handles); effects already running end as they would. 1 = the game's
 * functions exactly (dpl_lod_fx_gen.c, tools/ssa.py).
 * dpl_fx_spawn_ring: the last 64 spawns { id, return address }, entry i at (i mod 64) for i < dpl_fx_spawn_pos -
 * for the port's log (one burnout shows the tyre smoke's id and its spawn site). */
#include <stdint.h>
#include "xv_x86rt.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

void xv_hle_DplFxSpawnGen(xctx *c);          /* dpl_lod_fx_gen.c: 0x134A40 */
void xv_hle_DplFxSpawnLoopGen(xctx *c);      /* dpl_lod_fx_gen.c: 0x1349F0 */

int dpl_fx_car_smoke = 1;                    /* the port's switch: 0 = the ids below are not started */
uint32_t dpl_fx_car_ids[16] = { 0x168D0A97u, 0x168D0A9Cu, 0x168D0AA9u, 0x168D0AABu };   /* the vehicle code's */
uint32_t dpl_fx_car_n = 4u;                  /* (the port may change the list after the device log) */
uint32_t dpl_fx_spawn_ring[2u * 64u];        /* { id, return address } */
uint32_t dpl_fx_spawn_pos;                   /* spawns logged so far */
uint32_t dpl_fx_blocked;                     /* statistics: spawns the switch stopped */
/* the car smoke's draw switches (src/dpl_fxlist.h: read hooks in the effects render's timed copy dpl_fxsplit_hle.c;
 * the device showed that neither the tyre nor the engine smoke starts through the spawns above) */
int dpl_fx_tyre_smoke = 1;                   /* 0: the tyre smoke (effects list +0x2284) is not drawn */
int dpl_fx_engine_smoke = 1;                 /* 0: the engine damage smoke (list +0x21D0) is not drawn */
int dpl_fx_exhaust_smoke = 1;                /* 0: the per-car list +0x21FC (the exhaust, most likely) is not drawn */

static void fx_spawn(xctx *restrict c, void (*gen)(xctx *))
{
    DPL_LOCAL_BASES(c);
    const uint32_t esp = c->r[4], id = X_M32(esp + 8u);
    const uint32_t i = dpl_fx_spawn_pos++ & 63u;
    dpl_fx_spawn_ring[2u * i] = id;
    dpl_fx_spawn_ring[2u * i + 1u] = X_M32(esp);
    if (!dpl_fx_car_smoke)
        for (uint32_t k = 0; k < dpl_fx_car_n && k < 16u; ++k)
            if (dpl_fx_car_ids[k] == id) { X_W32(esp + 8u) = 0u; ++dpl_fx_blocked; break; }
    gen(c);
}

/* ---- 0x00134A40: start a one-shot effect -------------------------------------------------------------------------- */
void xv_hle_DplFxSpawn(xctx *restrict c) { fx_spawn(c, xv_hle_DplFxSpawnGen); }
/* ---- 0x001349F0: start a looping effect --------------------------------------------------------------------------- */
void xv_hle_DplFxSpawnLoop(xctx *restrict c) { fx_spawn(c, xv_hle_DplFxSpawnLoopGen); }
