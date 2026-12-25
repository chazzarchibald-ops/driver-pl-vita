/* SOUND, SKIP THE IDLE VOICES (recchain 2026-12-12, RULINGS_1211_ADD55 A). The 3D sound pass 0x1D2DC0 (row DplSnd1D2DC0, 50 a second)
 * calls the voice update 0x1D2060 for each of its 150 voices; a voice whose flags [+28h] have bit 100h clear or bit 40h set returns after
 * two tests. `int dpl_snd_idle = 1;` (menu SOUND SKIP IDLE VOICES): 1 = the row's loop asks this first and steps over the idle ones.
 * Exact. An idle call only writes six words under the loop's frame (the return address, its copy, ebx, ebp, esi, edi), and EVERY call
 * writes the same six cells first: so the last voice is never skipped - its call leaves them as today. eax / ecx at a call are dead.
 * Each voice is tested at its turn, after the calls before it (a voice's callback may start another one), as the original does. */
#include <stdint.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(XH_HARNESS)
int xh_si_mut;                     /* (the tests' planted faults: 1 the last voice skipped too, 2 an active voice without a position taken for idle, 3 the playing mark lost) */
#define SI_MUT xh_si_mut
#else
#define SI_MUT 0
#endif
#if defined(XH_HARNESS)
int dpl_snd_idle = 0;
#else
int dpl_snd_idle = 1;   /* the Vita: = the menu row's default 1 (12-14); the PC tests keep theirs and set it themselves */
#endif
uint32_t dpl_sndidle_n[2];         /* stretches, voices stepped over; counted only with the switch on (rev b, RULINGS_1211_ADD65 UU5: the Port's [natives] line) */
#if defined(XH_HARNESS)
uint32_t xh_sndidle_n[2];          /* (statistics: passes' stretches, voices stepped over) */
#endif
/* at the loop's head: flags = the address of this voice's flag word, left = voices to go (1..150), e = the pass's entry esp.
 * Returns how many to step over, at most left - 1; a stepped-over voice with flag bit 2 sets [ebp - 1], as the loop does after its call */
uint32_t dpl_snd_skip(xctx *restrict c, uint32_t flags, uint32_t left, uint32_t e)
{
    DPL_LOCAL_BASES(c);
    uint32_t n = 0, any = 0;
    for (; n + (SI_MUT != 1) < left; ++n, flags += 0x68u) {
        const uint32_t f = X_M32(flags);
        if ((f & (SI_MUT == 2 ? 0x110u : 0x140u)) == (SI_MUT == 2 ? 0x110u : 0x100u)) break;
        any |= f;
    }
    if ((any & 2u) && SI_MUT != 3) DPL_SW32(e - 8u) = (DPL_SM32(e - 8u) & 0x00FFFFFFu) | 0x01000000u;
#if defined(XH_HARNESS)
    ++xh_sndidle_n[0]; xh_sndidle_n[1] += n;
#endif
    ++dpl_sndidle_n[0]; dpl_sndidle_n[1] += n;
    return n;
}
