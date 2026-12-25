/* dpl_era_hle.c - the era switch (Now 2006 / Then 1978) as one call for the port's menu: the game's own sequence.
 *
 * The era is the dword P + 0x13BC of the progress object P = [0x339B8C] (0 = Now, 1 = Then). The game switches it
 * in two places:
 *   - the pause menu (0xA3923 / 0xA3945 pm_enter_era_now / _then; on pm_yes 0xA39F5 / 0xA3A21): closes the menu
 *     (0x9FDA0), sends the event "levelswitch_0" / "levelswitch_1" and sets byte [0x3287B9]; when the menu resumes
 *     (0xA530D) it toggles P+0x13BC and calls [0x339C00]->0xFBE80(1);
 *   - the life-event action of type 3 (0xEB380, at 0xEB3F4): [P+0x142C] = 0 if the era is 0 (the player's money:
 *     the story's time jump), P+0x13BC = era, [0x339C00]->0xFBE80(1), then sprintf "levelswitch_%d" (0x2EFECC) and
 *     [0x339948]->vtbl[+0x10](that name, 0) - the event / flow system's send (thiscall, two stack arguments).
 * 0xFBE80(1) is the checkpoint and autosave: it copies the progress block into its checkpoint copy (0xAA110, then
 * P->0x115A80: P+8 -> P+0x9D70, 0x658 dwords; P->0x115FD0: P+0x1968 -> P+0xB6D0, 0x2101 dwords) and, when the save
 * system ([0x339C00]: [obj]->vtbl[+0xC] ready, obj+4 not busy) can, starts a memory-card save.
 *
 * dpl_era_switch(c, era) replays the action's sequence without the money reset: P+0x13BC = era; the checkpoint
 * copies (dpl_era_save = 0, the default: no save is started) or the game's whole 0xFBE80(1) (dpl_era_save = 1: it
 * may autosave, as the story's switch does); then the event "levelswitch_<era>". Call it on the game thread at a
 * frame boundary, outside the traversal (the port's frame start), with the context the frame runs on: it pushes its
 * frames below the current esp and leaves esp and every register as it found them (the guest stack below esp is
 * scratch there). era: 0 = Now, 1 = Then; anything else is ignored. Returns 1 if it ran, 0 if P / [0x339948] are not
 * set up yet. What the event then does (the world swap) happens in the following frames, as in the game. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

/* the game's functions through the dispatcher (no link dependency on their lifted bodies, no new roots: they are
 * lifted as the game's callees) */
void xv_call(xctx *c, uint32_t target);
#define ERA_CALL(addr) xv_call(c, (addr))

int dpl_era_save = 0;          /* the port's switch: 1 = the game's 0xFBE80(1), which may start an autosave */
uint32_t dpl_era_switches;     /* statistics: switches made */

int dpl_era_switch(xctx *c, int era)
{
    DPL_LOCAL_BASES(c);
    if (era != 0 && era != 1) return 0;
    const uint32_t P = X_IMG32(0x00339B8Cu), flow = X_IMG32(0x00339948u), save = X_IMG32(0x00339C00u);
    if (!P || !flow || (dpl_era_save && !save)) return 0;
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    X_W32(P + 0x13BCu) = (uint32_t)era;
    if (dpl_era_save) {
        c->r[1] = save; X_PUSH32(1u); X_PUSH32(0x000EB420u);                
        ERA_CALL(0x000FBE80u);
    } else {                                                                 /* its copies, without the save */
        X_PUSH32(0x000FBF0Au); ERA_CALL(0x000AA110u);
        c->r[1] = P; X_PUSH32(0x000FBF15u); ERA_CALL(0x00115A80u);
        c->r[1] = P; X_PUSH32(0x000FBF20u); ERA_CALL(0x00115FD0u);
    }
    /* the event: the name in a buffer on the stack (as the action's [ebp-0x7C]), then flow->vtbl[+0x10](name, 0) */
    const uint32_t buf = (c->r[4] - 0x80u) & ~3u;
    const char name[] = { 'l','e','v','e','l','s','w','i','t','c','h','_', (char)('0' + era), 0 };
    for (uint32_t i = 0; i < sizeof name; ++i) X_W8(buf + i) = (uint8_t)name[i];
    c->r[4] = buf;
    X_PUSH32(0u); X_PUSH32(buf); X_PUSH32(0x000EB44Cu);
    c->r[1] = flow;
    xv_call(c, X_M32(X_M32(flow) + 0x10u));
    memcpy(c->r, keep, sizeof keep);
    ++dpl_era_switches;
    return 1;
}
