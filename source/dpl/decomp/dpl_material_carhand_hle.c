/* CARS HANDLING, SHORT FORM: the game's 0x22B850 (every car's and motorbike's tick: 0x222B90, 0x1FE6C0, 0x202300 and what they call) in one group of bodies that hand each other only what the callee reads.
 *
 * `int dpl_carhand` (menu CARS HANDLING BY HAND): 0 the bodies as before, 1 this. The game's memory comes out the same but for words the game itself copies from stack it never wrote (the fourth word of some vectors); the dead
 * stack, and the registers and lanes no caller reads, are not kept.
 *
 * The other files dpl_material_carhand_*.c are made from the typed bodies (results/staged_carhand_1224/tools): machine words are locals; before a call only the registers and lanes the callee reads go into the context; frame words
 * that no pointer and no callee can reach are locals; an object's address is worked out once.
 *
 * Only the game thread runs this, with no worker context; the root refuses (0: the caller goes on as before) unless the guest's pages lie as the short addresses need them: see ch_ok. */
#include <stdint.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_guest.h"
#include "dpl_material_carhand.h"
#if defined(XH_HARNESS)
int dpl_carhand = 0;
#else
int dpl_carhand = 1;
#endif
uint32_t dpl_carhand_n[3];   /* ticks taken here; ticks refused; addresses below 80000000h outside the stack and the image (expected 0) */

/* below 80000000h: a stack (its pages follow each other: ch_ok) or the image */
uint8_t *ch_h_low(uint32_t u) __attribute__((const, noinline));
uint8_t *ch_h_low(uint32_t u) { return g_xram + g_xpt[u >> 12] + (u & 0xFFFu); }

static int ch_ok(const xctx *c)
{
    static const uint32_t *xpt_ok; static uint32_t blk_ok = 1u;   /* what was found good: the table; the stack's 64 KB (never 1) */
    const uint32_t *const xpt = DPL_XPT(c); const uint32_t esp = c->r[4], blk = esp & 0xFFFF0000u;
#if defined(XV_CTX_XPT)
    if (xpt != (const uint32_t *)g_xpt) return 0;
#endif
    if (c->par || (esp & 0xFFFFu) < 0x8000u) return 0;            /* (the group goes less than 20 KB deep) */
    if (xpt_ok != xpt) {
        for (uint32_t i = 0; i < 0x4000u; i++) if (xpt[0x80000u + i] != i << 12 || xpt[0xF0000u + i] != i << 12) return 0;
        for (uint32_t p = 0x11u; p < 0x406u; p++) if (g_xram + xpt[p] != (uint8_t *)g_img_base + (p << 12)) return 0;
        xpt_ok = xpt;
    }
    if (blk_ok != blk) {
        for (uint32_t i = 0; i < 16u; i++) if (xpt[(blk >> 12) + i] != (uint32_t)(c->stk_bias + blk + (i << 12))) return 0;
        blk_ok = blk;
    }
    return 1;
}
void ch_L0022B850(xctx *c);
int dpl_carhand_tick(xctx *c);
/* the first line of the timed root (dpl_ticksplit_hle.c): 1 = done here */
int dpl_carhand_tick(xctx *c)
{
    if (!ch_ok(c)) { ++dpl_carhand_n[1]; return 0; }
    ++dpl_carhand_n[0]; ch_L0022B850(c); return 1;
}
/* the group bodies a virtual call can reach, by what the shipped program runs at the address */
void ch_Bike13880(xctx *c);
void ch_Bike1B970(xctx *c);
void ch_Bike1F9060(xctx *c);
void ch_BodyApplyImpulse(xctx *c);
void ch_Ent1EB180(xctx *c);
void ch_EntityUpdate(xctx *c);
void ch_Fn15800(xctx *c);
void ch_L00015D60(xctx *c);
void ch_L00015E60(xctx *c);
void ch_L00073D30(xctx *c);
void ch_L00093DC0(xctx *c);
void ch_L001EBF80(xctx *c);
void ch_L001EBF90(xctx *c);
void ch_L001EC0F0(xctx *c);
void ch_L001EC170(xctx *c);
void ch_L001EC1F0(xctx *c);
void ch_L001EC240(xctx *c);
void ch_L001EC260(xctx *c);
void ch_L001ED620(xctx *c);
void ch_L001ED660(xctx *c);
void ch_L001ED900(xctx *c);
void ch_L001FA150(xctx *c);
void ch_L001FA170(xctx *c);
void ch_L001FA270(xctx *c);
void ch_L001FA450(xctx *c);
void ch_L001FA700(xctx *c);
void ch_L001FA7E0(xctx *c);
void ch_L001FA870(xctx *c);
void ch_L001FAE00(xctx *c);
void ch_L001FAE90(xctx *c);
void ch_L001FAF00(xctx *c);
void ch_L001FC080(xctx *c);
void ch_L001FC0F0(xctx *c);
void ch_L001FC120(xctx *c);
void ch_L001FC130(xctx *c);
void ch_L0020D540(xctx *c);
void ch_L0020D780(xctx *c);
void ch_L0020D7A0(xctx *c);
void ch_L0020D7B0(xctx *c);
void ch_L0020F8A0(xctx *c);
void ch_L0020F8C0(xctx *c);
void ch_L0020F9F0(xctx *c);
void ch_L0020FD00(xctx *c);
void ch_L0020FF60(xctx *c);
void ch_L00214B20(xctx *c);
void ch_L00215DF0(xctx *c);
void ch_L00216090(xctx *c);
void ch_L002160B0(xctx *c);
void ch_L00216210(xctx *c);
void ch_L00216370(xctx *c);
void ch_L00216900(xctx *c);
void ch_L00216C20(xctx *c);
void ch_L00216EC0(xctx *c);
void ch_L00262000(xctx *c);
void ch_Lamps212E60(xctx *c);
void ch_PartnerTick(xctx *c);
void ch_Vec3MulMat33(xctx *c);
ch_fn ch_vfind(uint32_t t)
{
    switch (t) {
    case 0x11CB0u: return ch_Vec3MulMat33;
    case 0x13880u: return ch_Bike13880;
    case 0x15800u: return ch_Fn15800;
    case 0x15890u: return ch_BodyApplyImpulse;
    case 0x15D60u: return ch_L00015D60;
    case 0x15E60u: return ch_L00015E60;
    case 0x1B970u: return ch_Bike1B970;
    case 0x73D30u: return ch_L00073D30;
    case 0x93DC0u: return ch_L00093DC0;
    case 0x1EB180u: return ch_Ent1EB180;
    case 0x1EBF80u: return ch_L001EBF80;
    case 0x1EBF90u: return ch_L001EBF90;
    case 0x1EC0F0u: return ch_L001EC0F0;
    case 0x1EC170u: return ch_L001EC170;
    case 0x1EC1F0u: return ch_L001EC1F0;
    case 0x1EC240u: return ch_L001EC240;
    case 0x1EC260u: return ch_L001EC260;
    case 0x1ED620u: return ch_L001ED620;
    case 0x1ED660u: return ch_L001ED660;
    case 0x1ED900u: return ch_L001ED900;
    case 0x1F9060u: return ch_Bike1F9060;
    case 0x1FA150u: return ch_L001FA150;
    case 0x1FA170u: return ch_L001FA170;
    case 0x1FA270u: return ch_L001FA270;
    case 0x1FA450u: return ch_L001FA450;
    case 0x1FA700u: return ch_L001FA700;
    case 0x1FA7E0u: return ch_L001FA7E0;
    case 0x1FA870u: return ch_L001FA870;
    case 0x1FAE00u: return ch_L001FAE00;
    case 0x1FAE90u: return ch_L001FAE90;
    case 0x1FAF00u: return ch_L001FAF00;
    case 0x1FC080u: return ch_L001FC080;
    case 0x1FC0F0u: return ch_L001FC0F0;
    case 0x1FC120u: return ch_L001FC120;
    case 0x1FC130u: return ch_L001FC130;
    case 0x1FE6C0u: return ch_PartnerTick;
    case 0x20D540u: return ch_L0020D540;
    case 0x20D780u: return ch_L0020D780;
    case 0x20D7A0u: return ch_L0020D7A0;
    case 0x20D7B0u: return ch_L0020D7B0;
    case 0x20F8A0u: return ch_L0020F8A0;
    case 0x20F8C0u: return ch_L0020F8C0;
    case 0x20F9F0u: return ch_L0020F9F0;
    case 0x20FD00u: return ch_L0020FD00;
    case 0x20FF60u: return ch_L0020FF60;
    case 0x212E60u: return ch_Lamps212E60;
    case 0x214B20u: return ch_L00214B20;
    case 0x215DF0u: return ch_L00215DF0;
    case 0x216090u: return ch_L00216090;
    case 0x2160B0u: return ch_L002160B0;
    case 0x216210u: return ch_L00216210;
    case 0x216370u: return ch_L00216370;
    case 0x216900u: return ch_L00216900;
    case 0x216C20u: return ch_L00216C20;
    case 0x216EC0u: return ch_L00216EC0;
    case 0x222B90u: return ch_EntityUpdate;
    case 0x262000u: return ch_L00262000;
    default: return 0;
    }
}
