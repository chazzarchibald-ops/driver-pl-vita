/* BOX REJECT (P2, A11, 2026-11-12; menu row "boxreject", default 1 = on since 11-13 (the R440 prologue A/B);
 * switch int dpl_boxreject).
 *
 * The world step's pair pass 0x178C0 -> 0x1E320 -> 0x18450 tests two bodies' box lists: first box 0 against box 0 (the
 * bound), then, on contact, every sub-box pair (nA - 1) x (nB - 1), one DplBox188F0 call each (0x186E7). In the prologue's
 * bunched-car spike the bounds overlap all the time and the sub-box tests miss 99.5-100 %: ~3,100-3,500 a frame, 37-44 % of
 * the world step (decomp/results/a11_step1_1112.txt, a11_step2_1112.txt). DplBox188F0 dispatches by shape pair; box-box
 * goes to 0x2EC50, which sets both boxes up and calls the separating-axis test 0x2F0E0: A's three face axes, then B's
 * (0x2F250), then the nine edge axes (0x2F6A0); any axis with a depth below 0 (no tolerance) returns 0, and 0x2EC50 then
 * writes [out+0x34] = 0 (0x2F0C2) and returns 0.
 *
 * With the switch on, this test runs first, on the call's own inputs (ecx = the A box, edx = the A world matrix; stack: the
 * B box, the B world matrix, the output): 0x2F0E0's six face axes in double, each gap |d . n| - (A's projected half
 * extents) - (B's), against a margin m = 0.01 (rA + rB) + 1e-5 max|t| + 1e-3 (0x2F250 subtracts world positions in float,
 * |t| up to ~6,000: ~4e-3 of error against m >= 0.06). A gap above m on any face axis means 0x2F250 computes a negative
 * depth on that axis too, so 0x2F0E0 would return 0. Guards (else the full call): both shapes boxes ([box+0x50] & 0xFF =
 * 0), half extents finite and > 0, both rotations orthonormal to 1e-3, |t| < 1e6.
 *
 * A separated pair's call then runs with dpl_boxrej_skip set (dpl_narrow_hle.c's post-edits): 0x188F0 and 0x2EC50 as ever
 * (the typed unit's own copies: every word of their frames, the box set-up, 0x2E770's copies, the miss's count
 * [out+0x34] = 0), and 0x2F0E0 returns as its miss on a face axis does - its entry stores in the result ([edi+70h] =
 * [0x2FCBD8], [edi+78h] = [edi+74h] = 0), eax 0, esp after its ret 4 - without its test. Why the set-up runs: later code
 * reads three of 0x2EC50's set-up words uninitialised (found by the gate's replay bisection on heavy120a and missedhit:
 * A - 0x18C, a word in A - 0x1A4..A - 0x188 and one in A - 0x144..A - 0x128; A = the caller's esp after the call, the call's
 * esp + 16); skipping the set-up as well changed the heap (mutant 6 keeps that form: it must fail).
 *
 * EXACT on any state the guards pass, apart from 0x2F0E0's own dead stack and the scratch registers:
 *  - a box-box miss writes nothing outside the stack but the count (77,039 misses on the four heavy prologue fixtures);
 *  - the caller after a miss (0x186EC -> 0x187AF) reloads eax / ecx / edx before use; ebx / esi / edi / ebp are restored by
 *    the copies' epilogues; ecx / edx and the xmm lanes 0x2F0E0 would leave are dead (gated: poisoned);
 *  - DEAD-STACK EXCEPTION (coordinator, as PIECES / 0x256345): a rejected pair leaves 0x2F0E0's frames (and the result
 *    words its axis tests would write before the separating one) as they were. EXACT RANGE (the gate's write set,
 *    harness/tests/t_lod_narrow.c XH_NARROW_WSET: what a box-box miss writes and the skipped call does not; the same on the
 *    six fixtures measured): A - 0xF4..A - 0xE8 and A - 0xD4..A - 0xC8 (0x2F0E0's best-axis record in its result struct,
 * (the game's instructions are left out here)
 *    memory, registers, HLE calls and the draw list against the switch-off run; a shadow run of the real DplBox188F0 for
 *    every reject (count 0, no write outside the stack); fuzzed inputs through the shadow; mutants that must fail.
 * Off: nothing changes (on the device the post-edit tests the switch first and never calls this).
 *
 * REJECT SKIPS THE CALL (P2, 2026-11-14; switch int dpl_boxrej_skipcall, menu row "boxskip", default 1 = on since 2026-11-16: R444
 * replay A/B, exact on the device, crossing -1.95 ms a frame; it acts only
 * under dpl_boxreject = 1). A pair the face test separates skips its 0x188F0 call entirely (no dispatch, no 0x2EC50 set-up)
 * when it is NOT the last sub-box call of its 0x18450 loop and the NEXT call in loop order is box-box
 * (dpl_boxrej_skip_ok). The skip (dpl_boxrej_skip_call) makes the call's lasting effects: the miss's count
 * [ebx+34h] = 0, esp after its ret 0Ch, and the registers a rejected call leaves (measured on every rejected call of the
 * gate's fixtures): eax 0, ecx = esp - 1F4h (an address in its frame), edx = ebx, xmm0 = ([B box + 8], 0, 0, 0); ebx /
 * esi / edi / ebp, the flags, x87 and mm as at the call (a rejected call leaves them so). Its dead stack is NOT written:
 * every rejected call's stack write set equals the loop's last call's (measured, results/precull_screen_1114b), and
 * the last call always runs, so each dead word's last writer is the same call. xmm1 is NOT reproduced (the set-up's
 * 0x2E770 copies leave a computed value): it is dead until the next call's 0x2E770, which writes it before any read
 * on the box-box path - hence "the next call box-box" (README: the proofs; the gate: t_lod_narrow.c XH_NARROW_SKIP). */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_boxreject.h"

int dpl_boxreject = 1;                                     /* menu "boxreject": 0 the call as ever, 1 reject first (default since 11-13) */
uint32_t dpl_boxreject_calls, dpl_boxreject_rejected;      /* switch on: box-box sub-box tests seen / rejected (cumulative) */
int dpl_boxrej_skip;                                       /* set around a rejected pair's call (dpl_narrow_hle.c's post-edits) */
int dpl_boxrej_skipcall = 1;                               /* menu "boxskip": 1 a rejected pair's call skipped (not the loop's last); default since 11-16 */
uint32_t dpl_boxrej_skipped;                               /* skipped calls (cumulative) */
#if defined(XH_HARNESS)
int dpl_boxreject_mut;                                     /* harness mutants (t_lod_narrow.c), each must FAIL: 1 every box-box
                                                            * pair rejected, 2 margin 0, 3 margin -m, 4 the skipped test returned
                                                            * as a hit, 5 the extents halved, 6 the call skipped whole (no
                                                            * set-up: the count written, eax 0, esp) */
void (*dpl_boxreject_pre_hook)(xctx *c, uint32_t abox, uint32_t amat, uint32_t bbox, uint32_t bmat, uint32_t buf);   /* every call, on or off */
void (*dpl_boxreject_shadow_hook)(xctx *c, uint32_t buf);  /* a reject, before its call (the gate's shadow call) */
void (*dpl_boxreject_post_hook)(xctx *c, uint32_t after);  /* after a rejected pair's call (dpl_narrow_hle.c); after = esp then */
void (*dpl_boxreject_after_hook)(xctx *c);                 /* after every other sub-box call (the write set), dpl_narrow_hle.c */
int dpl_boxrej_skip_mut;                                   /* the skip gate's mutants (t_lod_narrow.c XH_NARROW_SKIPMUT), each must
                                                            * FAIL: 1 the last call skipped too, 2 no count stored, 3 a kept call
                                                            * skipped, 4 skipped with the reject off, 5 the second-to-last taken
                                                            * for the last, 6 eax left as garbage */
void (*dpl_boxrej_skip_pre_hook)(xctx *c, uint32_t esp, int rejected);   /* a skip, before it (the gate's shadow) */
void (*dpl_boxrej_skip_post_hook)(xctx *c, uint32_t esp);               /* after it */
#endif

static inline double bf_(uint32_t u) { float f; memcpy(&f, &u, 4); return (double)f; }

int dpl_box_reject(xctx *restrict c, uint32_t abox, uint32_t amat, uint32_t bbox, uint32_t bmat, uint32_t buf)
{
#if defined(XH_HARNESS)
    if (dpl_boxreject_pre_hook) dpl_boxreject_pre_hook(c, abox, amat, bbox, bmat, buf);
    const int mut = dpl_boxreject_mut;
#else
    const int mut = 0;
#endif
    if (!dpl_boxreject) return 0;
    DPL_LOCAL_BASES(c);
    if ((X_M32(abox + 0x50u) & 0xFFu) != 0u || (X_M32(bbox + 0x50u) & 0xFFu) != 0u) return 0;   /* box-box only */
    ++dpl_boxreject_calls;
    double ea[3], eb[3], ra[3][3], rb[3][3], d[3], tmax = 0.0;
    for (unsigned k = 0; k < 3u; ++k) {
        ea[k] = bf_(X_M32(abox + 4u * k)); eb[k] = bf_(X_M32(bbox + 4u * k));
        for (unsigned j = 0; j < 3u; ++j) { ra[k][j] = bf_(X_M32(amat + 16u * k + 4u * j)); rb[k][j] = bf_(X_M32(bmat + 16u * k + 4u * j)); }
        const double ta = bf_(X_M32(amat + 0x30u + 4u * k)), tb = bf_(X_M32(bmat + 0x30u + 4u * k));
        d[k] = tb - ta;
        if (fabs(ta) > tmax) tmax = fabs(ta);
        if (fabs(tb) > tmax) tmax = fabs(tb);
        if (!(fabs(ta) < 1e6 && fabs(tb) < 1e6)) tmax = INFINITY;
    }
    if (mut == 5) for (unsigned k = 0; k < 3u; ++k) { ea[k] *= 0.5; eb[k] *= 0.5; }
    {   /* the guards: defensive only. The face formula below is 0x2F250's own (raw rows, unscaled e_k), so it agrees with the
         * game even for non-orthonormal rows (the gate's fuzz case 8: a no-guard mutant matched the game there) */
        if (!(tmax < 1e6)) return 0;
        for (unsigned k = 0; k < 3u; ++k) {
            if (!(ea[k] > 0.0 && ea[k] < 1e6 && eb[k] > 0.0 && eb[k] < 1e6)) return 0;
            for (unsigned j = k; j < 3u; ++j) {
                const double da = ra[k][0] * ra[j][0] + ra[k][1] * ra[j][1] + ra[k][2] * ra[j][2];
                const double db = rb[k][0] * rb[j][0] + rb[k][1] * rb[j][1] + rb[k][2] * rb[j][2];
                const double want = k == j ? 1.0 : 0.0;
                if (!(fabs(da - want) < 1e-3 && fabs(db - want) < 1e-3)) return 0;
            }
        }
    }
    int rej = mut == 1;
    if (!rej) {
        const double rA = fabs(ea[0]) + fabs(ea[1]) + fabs(ea[2]), rB = fabs(eb[0]) + fabs(eb[1]) + fabs(eb[2]);
        const double m0 = 1e-2 * (rA + rB) + 1e-5 * tmax + 1e-3;
        const double m = mut == 2 ? 0.0 : mut == 3 ? -m0 : m0;   /* mutants: 2 margin 0, 3 margin -m (slight overlaps rejected) */
        double ab[3][3];   /* |a_k . b_j| */
        for (unsigned k = 0; k < 3u; ++k)
            for (unsigned j = 0; j < 3u; ++j) ab[k][j] = fabs(ra[k][0] * rb[j][0] + ra[k][1] * rb[j][1] + ra[k][2] * rb[j][2]);
        for (unsigned k = 0; k < 3u && !rej; ++k) {
            const double ga = fabs(ra[k][0] * d[0] + ra[k][1] * d[1] + ra[k][2] * d[2]) - fabs(ea[k])
                            - (fabs(eb[0]) * ab[k][0] + fabs(eb[1]) * ab[k][1] + fabs(eb[2]) * ab[k][2]);
            const double gb = fabs(rb[k][0] * d[0] + rb[k][1] * d[1] + rb[k][2] * d[2]) - fabs(eb[k])
                            - (fabs(ea[0]) * ab[0][k] + fabs(ea[1]) * ab[1][k] + fabs(ea[2]) * ab[2][k]);
            rej = ga > m || gb > m;
        }
    }
    if (!rej) return 0;
#if defined(XH_HARNESS)
    if (dpl_boxreject_shadow_hook) dpl_boxreject_shadow_hook(c, buf);
#else
    (void)buf;
#endif
    ++dpl_boxreject_rejected;
    return 1;
}

/* ---- REJECT SKIPS THE CALL ------------------------------------------------------------------------------------------------
 * 0x18450's sub-box loops (esp = the call's esp at 0x186E7; L = esp + 10h, the loops' esp): [L+18h] A's box list, [L+28h] B's,
 * [L+34h] nA, [L+30h] nB, [L+20h] i, [L+24h] j; a list is { count, boxes }, a box 60h bytes. i runs from (nA > 1) to nA - 1, j
 * from (nB > 1) to nB - 1, a box with bit 31 of [box+50h] set is passed over (0x1861F / 0x18695), and neither loop has any other
 * exit (every inner branch goes to 0x187AF; the outer to 0x187D7 / 0x187CF): the calls are exactly the (i, j) with both bits
 * clear, in that order. Nothing in the loop writes the box lists (0 writes measured), so the next call is known here. */
static int next_call(DPL_BASES_PARAMS, uint32_t L, int32_t i, int32_t j)   /* 0 none, 1 box-box, 2 another shape */
{
    DPL_BASES_USED();
    const uint32_t ba = X_M32(X_M32(L + 0x18u) + 4u), bb = X_M32(X_M32(L + 0x28u) + 4u);
    const int32_t na = (int32_t)X_M32(L + 0x34u), nb = (int32_t)X_M32(L + 0x30u), j0 = nb > 1;
    int32_t ni = -1, nj = -1;
    for (int32_t k = j + 1; k < nb && nj < 0; ++k) if (!(X_M32(bb + 0x60u * (uint32_t)k + 0x50u) & 0x80000000u)) { ni = i; nj = k; }
    if (nj < 0) {
        int32_t jf = -1;
        for (int32_t k = j0; k < nb && jf < 0; ++k) if (!(X_M32(bb + 0x60u * (uint32_t)k + 0x50u) & 0x80000000u)) jf = k;
        if (jf < 0) return 0;
        for (int32_t k = i + 1; k < na && ni < 0; ++k) if (!(X_M32(ba + 0x60u * (uint32_t)k + 0x50u) & 0x80000000u)) { ni = k; nj = jf; }
        if (ni < 0) return 0;
    }
    return (X_M32(ba + 0x60u * (uint32_t)ni + 0x50u) & 0xFFu) == 0u && (X_M32(bb + 0x60u * (uint32_t)nj + 0x50u) & 0xFFu) == 0u ? 1 : 2;
}
int dpl_boxrej_next(xctx *restrict c, uint32_t esp)
{
    DPL_LOCAL_BASES(c);
    const uint32_t L = esp + 0x10u;
    return next_call(DPL_BASES, L, (int32_t)X_M32(L + 0x20u), (int32_t)X_M32(L + 0x24u));
}
int dpl_boxrej_skip_ok(xctx *restrict c, uint32_t esp)
{
    const int n = dpl_boxrej_next(c, esp);
#if defined(XH_HARNESS)
    if (dpl_boxrej_skip_mut == 1) return n != 2;                 /* mutant 1: the last call skipped too */
    if (dpl_boxrej_skip_mut == 5) {                              /* mutant 5: the second-to-last taken for the last */
        if (n == 0) return 1;
        DPL_LOCAL_BASES(c);
        const uint32_t L = esp + 0x10u;
        const int32_t i = (int32_t)X_M32(L + 0x20u), j = (int32_t)X_M32(L + 0x24u), nb = (int32_t)X_M32(L + 0x30u);
        const uint32_t bb = X_M32(X_M32(L + 0x28u) + 4u);
        int32_t ni = i, nj = -1;                                 /* the next call's (i, j), then whether it is the last */
        for (int32_t k = j + 1; k < nb && nj < 0; ++k) if (!(X_M32(bb + 0x60u * (uint32_t)k + 0x50u) & 0x80000000u)) nj = k;
        if (nj < 0) {
            const int32_t na = (int32_t)X_M32(L + 0x34u), j0 = nb > 1;
            const uint32_t ba = X_M32(X_M32(L + 0x18u) + 4u);
            for (int32_t k = j0; k < nb && nj < 0; ++k) if (!(X_M32(bb + 0x60u * (uint32_t)k + 0x50u) & 0x80000000u)) nj = k;
            ni = -1;
            for (int32_t k = i + 1; k < na && ni < 0; ++k) if (!(X_M32(ba + 0x60u * (uint32_t)k + 0x50u) & 0x80000000u)) ni = k;
        }
        if (ni >= 0 && nj >= 0 && next_call(DPL_BASES, L, ni, nj) == 0) return 0;
        return n == 1;
    }
#endif
    return n == 1;
}
/* the skip: the call's lasting effects without the call (rejected = 0 only for the gate's mutants 3 / 4) */
void dpl_boxrej_skip_call(xctx *restrict c, uint32_t esp, uint32_t ebx, uint32_t bbox, int rejected)
{
    DPL_LOCAL_BASES(c);
#if defined(XH_HARNESS)
    if (dpl_boxrej_skip_pre_hook) dpl_boxrej_skip_pre_hook(c, esp, rejected);
    const int mut = dpl_boxrej_skip_mut;
#else
    (void)rejected;
    const int mut = 0;
#endif
    if (mut != 2) X_W32(ebx + 0x34u) = 0u;                       /* the miss's count (mutant 2: not stored) */
    c->r[0] = mut == 6 ? 0xDEADBEEFu : 0u;                       /* eax (mutant 6: garbage) */
    c->r[1] = esp + 0x10u - 0x1F4u;                              /* ecx: as the rejected call leaves it */
    c->r[2] = ebx;                                               /* edx = ebx */
    {   const uint32_t e2 = X_M32(bbox + 8u);                    /* xmm0 = ([B box + 8], 0, 0, 0) */
        memcpy(&c->xmm[0][0], &e2, 4); memset(&c->xmm[0][1], 0, 12); }
    c->r[4] = esp + 0x10u;                                       /* after its ret 0Ch */
    ++dpl_boxrej_skipped;
#if defined(XH_HARNESS)
    if (dpl_boxrej_skip_post_hook) dpl_boxrej_skip_post_hook(c, esp);
#endif
}
