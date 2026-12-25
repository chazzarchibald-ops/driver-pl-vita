/* dpl_recchain_animlod_hle.c - D4 ANIM LOD (material, 2026-10-26; the coordinator's plan_drawmerge_doless.txt, track 2): an
 * object's skeletal update at distance every second time. NOT EXACT; dpl_anim_lod = 0 (the default) changes nothing.
 *
 * The bone pass 0x154D80 (recchain's typed row DplBone154D80) calls the animation controller's update 0x1DC640 at
 * 0x154FEE: thiscall ecx = the controller ([edi+0B8h]), one stack argument (the frame's clock phase [ebx+1Ch]), ret 4.
 * The update writes no memory of the controller: it computes the pose into the static scratch 0x33D258..0x33D517
 * (0x2C0 bytes), which the bone loop right after it reads, and leaves 0x39FC18 / 0x39FC1C (a per-controller pointer,
 * (the game's instructions are left out here)
 * With the switch on, an object farther from the camera than the level's distance has every second update replaced
 * by that controller's last result: the scratch, the two dwords and the three registers as the last real update left
 * them (the pose one update old), the argument popped as ret 4 pops it. Nearer objects, a controller seen for the first
 * time, the first context that ran it being another one, or a dpl_par part: the real update.
 * The distance: the object's world matrix [[ebx+0Ch]+30h] (ebx: the bone pass's frame, written back before the call)
 * against the camera's position [[0x339804]+30h].
 * The bone pass calls this through DPL_OWN_CALL(0x1DC640u, xv_hle_DplAnimLod1DC640) (its ssa.py command with
 * --own 1DC640:DplAnimLod1DC640:4; results/d4_animlod_command.txt). */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

void xv_hle_DplBc1DC640(xctx *c);   /* 0x1DC640, src/dpl_recchain_bonerest_hle.c */

/* the switch (menu ANIM LOD): 0 off (the default); 1 / 2 / 3: objects beyond 25 / 15 / 8 units reuse every second
 * skeletal update */
int dpl_anim_lod = 0;
/* statistics: [0] real updates while the switch is on, [1] reused, [2] real because near */
uint32_t dpl_anim_lod_n[3];

enum { AL_SLOTS = 32, AL_LO = 0x0033D258u, AL_BYTES = 0x2C0u };
typedef struct {
    uint32_t ctrl, regs[3], fc18, fc1c;
    uint8_t valid, phase;
    uint8_t scratch[AL_BYTES];
} al_entry;
static al_entry g_al[AL_SLOTS];
static const xctx *g_al_owner;

static float al_f32(DPL_BASES_PARAMS, uint32_t a)
{
    DPL_BASES_USED();
    const uint32_t u = X_M32(a);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

void xv_hle_DplAnimLod1DC640(xctx *restrict c)
{
    if (!dpl_anim_lod) {
        xv_hle_DplBc1DC640(c);
        return;
    }
    DPL_LOCAL_BASES(c);
    if (c->par || (g_al_owner && g_al_owner != c)) {
        xv_hle_DplBc1DC640(c);
        return;
    }
    g_al_owner = c;
    static const float k_dist[4] = { 0.0f, 25.0f, 15.0f, 8.0f };
    const float lim = k_dist[dpl_anim_lod & 3];
    const uint32_t mat = X_M32(c->r[3] + 0x0Cu), cam = X_M32(0x00339804u);
    const float dx = al_f32(DPL_BASES, mat + 0x30u) - al_f32(DPL_BASES, cam + 0x30u);
    const float dy = al_f32(DPL_BASES, mat + 0x34u) - al_f32(DPL_BASES, cam + 0x34u);
    const float dz = al_f32(DPL_BASES, mat + 0x38u) - al_f32(DPL_BASES, cam + 0x38u);
    const int far_ = !(dx * dx + dy * dy + dz * dz <= lim * lim);   /* (a NaN distance counts as far) */
    const uint32_t ctrl = c->r[1];
    unsigned h = (ctrl >> 2) & (AL_SLOTS - 1u);
    for (unsigned k = 0; k < AL_SLOTS && g_al[h].valid && g_al[h].ctrl != ctrl; ++k) h = (h + 1u) & (AL_SLOTS - 1u);
    al_entry *e = &g_al[h];                                      /* (all taken: this slot is replaced) */
    if (e->valid && e->ctrl == ctrl && far_ && e->phase) {
        e->phase = 0;
        for (uint32_t i = 0; i < AL_BYTES; i += 4u) {
            uint32_t v;
            memcpy(&v, e->scratch + i, 4);
            X_W32(AL_LO + i) = v;
        }
        X_W32(0x0039FC18u) = e->fc18;
        X_W32(0x0039FC1Cu) = e->fc1c;
        c->r[0] = e->regs[0]; c->r[1] = e->regs[1]; c->r[2] = e->regs[2];
        c->r[4] += 8u;                                            
        ++dpl_anim_lod_n[1];
        return;
    }
    xv_hle_DplBc1DC640(c);
    ++dpl_anim_lod_n[far_ ? 0 : 2];
    e->ctrl = ctrl; e->valid = 1; e->phase = (uint8_t)far_;
    e->regs[0] = c->r[0]; e->regs[1] = c->r[1]; e->regs[2] = c->r[2];
    e->fc18 = X_M32(0x0039FC18u); e->fc1c = X_M32(0x0039FC1Cu);
    for (uint32_t i = 0; i < AL_BYTES; i += 4u) {
        const uint32_t v = X_M32(AL_LO + i);
        memcpy(e->scratch + i, &v, 4);
    }
}
