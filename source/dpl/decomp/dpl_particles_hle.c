/* dpl_particles_hle.c - the particle system's draw submission 0x131290 as a row, with the port's on / off switch.
 *
 * The particle system is the singleton [0x339AF0] (vtable 0x2F3B38; its effects from sfx\particleeffects.ppx). Each
 * frame the update 0x135000 calls its 0x134450(a, b) (b: the frame's render context, given to every subsystem): if
 * the system's byte +0x673C is set (the game sets it every other frame, 0x1343D0), for each particle group of the list
 * at +0x10 that passes the camera's sphere test (0x1342E0 -> 0x135B00, radius [0x30EB78] = 100), 0x133290 fades its
 * emitters by distance (0x133130: those whose definition has flag 2 get intensity 1 up to [0x330FC4] = 55, 0 from
 * [0x30EB6C] = 75 on, linear over [0x30EB68] = 20 between) and calls 0x131290 for each emitter - here:
 *
 * ---- 0x00131290: submit one emitter's particles -------------------------------------------------------------------
 * (the game's instructions are left out here)
 * the emitter's byte +0x1A0 is set and its intensity +0x19C is not 0. Otherwise t = 0x1E6590(n as float, ...,
 * [[0x33999C]]) and, for each particle of the emitter's list (+0x12C up to the sentinel +0x130), b->vtbl[+0x60](&d)
 * with the descriptor d = { t, particle +0x10, definition flags | 0x220000, intensity, 0 }. The only place particle
 * draws are submitted (its one caller is 0x133290): the simulation, the lifetimes and the spawning are elsewhere.
 *
 * dpl_particles_off (the port's switch, not the game's): not 0 = nothing is submitted - the function returns at once
 * (ret 8, registers as they came, no frame written); the particles keep living and reappear as they are when it goes
 * back to 0. 0 (the default): the game's function exactly (dpl_particles_gen.c, tools/ssa.py). */
#include <stdint.h>
#include "xv_x86rt.h"

uint32_t dpl_particles_off = 0;

void xv_hle_DplParticleSubmitGen(xctx *c);   /* dpl_particles_gen.c */

void xv_hle_DplParticleSubmit(xctx *restrict c)
{
    if (dpl_particles_off)
        X_RET(2);
    xv_hle_DplParticleSubmitGen(c);
}
