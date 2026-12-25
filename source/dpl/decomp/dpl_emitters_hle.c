/* dpl_emitters_hle.c - the particle emitters' pending-time floats that tick mode 2 must merge additively: the guest
 * addresses of every emitter+0x98 the tick adds 0.5 to per 120 Hz step (results/tick_on_lag_review.txt section 1).
 *
 * The emitters (static RE, retail addresses):
 *   - The world effects manager M = [0x339AB8] (vtable 0x2F38BC; second registry type 0x6C, made by 0xBD590; ctor
 *     0x11D4A0). Its tick update 0xBD7C3 -> 0x11DAB0 (jmp) -> 0x11D600 walks sixteen fixed arrays. Each is
 *     { entries..., end pointer } with the end pointer at base + K (an empty list has end = base); the count is
 *     (end - base) / stride, re-read every iteration. Stride-8 lists keep the entry's pointer at base + 4 + 8 i,
 *     stride-4 lists at base + 4 i. X below is the object the step function gets (ecx).
 *       list   K     stride  X          step      emitters (+0x98 each)            condition in the step
 *       0x2130 0x30  8       [[e]]      0x12E800  [X], [X+4], [X+8]                 -
 *       0x2180 0x30  8       [[e]]      0x127DB0  [X+0x24]                          -
 *       0x21D0 0x18  8       [[e]]      0x1236F0  [X], [X+4]                        -
 *       0x21FC 0x30  8       [[e]]      0x124160  [X]                               -
 *       0x2284 0x30  8       [[e]]      inline    [X]  (0x11D780)                   -
 *       0x22D4 0x40  4       [e]        0x12D060  [X+0x10]                          byte [X] == 1
 *       0x235C 0x10  4       [e]        0x12D710  [X]                               byte [X+4] == 1
 *       0x2384 0x40  4       [e]        0x121F50  [X], [X+4]                        byte [X+0xC] == 1
 *       0x240C 0x18  4       [e]        0x126A90  [X+0x1C] .. [X+0x60] (18)         byte [X+0x10] == 1, and per
 *                                                 group the globals [0x30E9D0..0x30E9D4], [0x330F1C/D]
 *       0x2444 0x40  4       [e]        0x127610  [X+8]                             byte [X] == 1
 *       0x24CC 0x10  4       [e]        0x122840  [X], [X+4], [X+8]                 byte [X+0xC] == 1
 *       0x24F4 0x04  4       [e]        0x1233C0  [X]                               byte [X+4] == 1
 *       0x2504 0x20  4       [e]        0x123020  [X]                               byte [X+4] == 1
 *       0x254C 0x08  8       [[e]]      inline    [X]  (0x11D9D5)                   -
 *       0x2574 0x40  4       [e]        inline    [X]  (0x11DA23)                   -
 *       0x2560 0x08  8       [[e]]      0x127850  [X+4]                             byte [X] == 1
 *   - Each step adds [0x2FCB54] = 0.5 to emitter+0x98 (the time pending, in 1/60 s); the frame consumes it in whole
 *     steps when it draws the effect (0x128920: +0x94 += 1, +0x98 -= 1 while +0x98 >= 1).
 *   - Other fields those steps write are assignments, not accumulators: emitter+0x9C (the emitting flag), +0x110 /
 *     +0x115 / +0x119 / +0x11E / +0x11F..+0x122 (colour bytes), 0x127DB0's +0xB4..+0x130 parameters, 0x126A90's
 *     +0x8C *= constant; the controllers' own counters and flags. 0x120530 (on M+0x30, also called by 0x11D600)
 *     accumulates 0.5 into M+0x30 but consumes it itself in the tick: not part of this set.
 *
 * dpl_emitter_clocks(c, addrs, max): writes the guest address of emitter+0x98 for every emitter the lists reference
 * (each once, in walk order) and returns how many there are (which may exceed max: only max are written). It reads
 * the emitters whatever the step's condition: an effect can be triggered during a batch, and an address whose float
 * the batch did not change merges to the live value anyway (live + batch - pristine). Pure guest reads, no game calls;
 * 0 when M is not set up (or not the manager this file knows). Call it on core 0 with the live state. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

#define EM_VTABLE 0x002F38BCu

typedef struct {
    uint16_t base, endk;     /* the list at M+base, its end pointer at M+base+endk */
    uint8_t stride, deref;    
    uint8_t n;               /* emitter slots */
    uint8_t off[3];          /* their offsets in X (for n <= 3) */
} em_list;

/* 0x11D600's lists in its order; 0x240C (0x126A90: 18 slots X+0x1C..X+0x60) is handled apart */
static const em_list em_lists[] = {
    { 0x2130, 0x30, 8, 2, 3, { 0x00, 0x04, 0x08 } },   /* 0x12E800 */
    { 0x2180, 0x30, 8, 2, 1, { 0x24 } },               /* 0x127DB0 */
    { 0x21D0, 0x18, 8, 2, 2, { 0x00, 0x04 } },         /* 0x1236F0 */
    { 0x21FC, 0x30, 8, 2, 1, { 0x00 } },               /* 0x124160 */
    { 0x2284, 0x30, 8, 2, 1, { 0x00 } },               /* inline 0x11D780 */
    { 0x22D4, 0x40, 4, 1, 1, { 0x10 } },               /* 0x12D060 */
    { 0x235C, 0x10, 4, 1, 1, { 0x00 } },               /* 0x12D710 */
    { 0x2384, 0x40, 4, 1, 2, { 0x00, 0x04 } },         /* 0x121F50 */
    { 0x240C, 0x18, 4, 1, 0, { 0 } },                  /* 0x126A90: X+0x1C..X+0x60 */
    { 0x2444, 0x40, 4, 1, 1, { 0x08 } },               /* 0x127610 */
    { 0x24CC, 0x10, 4, 1, 3, { 0x00, 0x04, 0x08 } },   /* 0x122840 */
    { 0x24F4, 0x04, 4, 1, 1, { 0x00 } },               /* 0x1233C0 */
    { 0x2504, 0x20, 4, 1, 1, { 0x00 } },               /* 0x123020 */
    { 0x254C, 0x08, 8, 2, 1, { 0x00 } },               /* inline 0x11D9D5 */
    { 0x2574, 0x40, 4, 1, 1, { 0x00 } },               /* inline 0x11DA23 */
    { 0x2560, 0x08, 8, 2, 1, { 0x04 } },               /* 0x127850 */
};

uint32_t dpl_emitters_bad_lists;   /* statistics: lists skipped because their end pointer was out of range */

static uint32_t em_add(uint32_t *addrs, uint32_t max, uint32_t n, uint32_t emitter)
{
    if (!emitter) return n;
    const uint32_t a = emitter + 0x98u;
    for (uint32_t i = 0; i < n && i < max; ++i) if (addrs[i] == a) return n;   /* (each once) */
    if (n < max) addrs[n] = a;
    return n + 1u;
}

uint32_t dpl_emitter_clocks(xctx *c, uint32_t *addrs, uint32_t max)
{
    if (!c) return 0;
    DPL_LOCAL_BASES(c);
    const uint32_t m = X_IMG32(0x00339AB8u);
    if (!m || X_M32(m) != EM_VTABLE) return 0;
    uint32_t n = 0;
    for (uint32_t l = 0; l < sizeof em_lists / sizeof em_lists[0]; ++l) {
        const em_list *L = &em_lists[l];
        const uint32_t base = m + L->base, end = X_M32(base + L->endk), cap = L->endk / L->stride;
        if (end < base || (end - base) / L->stride > cap) { ++dpl_emitters_bad_lists; continue; }
        const uint32_t cnt = (end - base) / L->stride;
        for (uint32_t i = 0; i < cnt; ++i) {
            const uint32_t e = L->stride == 8u ? base + 4u + 8u * i : base + 4u * i;
            uint32_t x = X_M32(e);
            if (!x) continue;
            if (L->deref == 2u) { x = X_M32(x); if (!x) continue; }
            if (L->n == 0u) {                                   /* 0x126A90: X+0x1C..X+0x60 */
                for (uint32_t o = 0x1Cu; o <= 0x60u; o += 4u) n = em_add(addrs, max, n, X_M32(x + o));
            } else {
                for (uint32_t k = 0; k < L->n; ++k) n = em_add(addrs, max, n, X_M32(x + L->off[k]));
            }
        }
    }
    return n;
}
