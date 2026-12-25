/* dpl_physics_hoist.c - P2 (physics area), hand-written: the lane-point hoist of the clearance test 0x447A0 (batch 13).
 *
 * (the game's instructions are left out here)
 * (~30% of 0x51370's time on xemu's real call). For each agent of W's list (W+0xE00C) it calls 0x234180 (ecx = the road
 * node, (out = its [ebp-0x34], t); the call at 0x447D9 returns to 0x447DE) for the node's point at t, then the agent's
 * position (0x426B0 at 0x447E7: ecx = node+8, (out = [ebp-0x44])) and rejects when the agent is within the radius.
 * The 0x234180 call has the same inputs in every iteration. Why its effects are the same every time (P2 batch 13,
 * results/physics13_checks.txt; the analysis tools in the batch's scratch):
 *  - 0x234180's call tree (22 functions with the curve callbacks) writes no global and no heap: only its out vector
 *    (16 bytes at its first argument) and its own frames, and of the machine eax, ecx, edx, xmm0..xmm4 and the x87
 *    stack (balanced); ebx / ebp / esi / edi restored (xclosure.py);
 *  - it reads no register of its caller but ecx (xrbw.py), no frame slot before its own or a callee's write (one byte
 *    merge at its [esp+0x13] reads the other three bytes only to write them back; frame_rbw2.py), its two stack
 *    arguments, the node (14 bytes), the road tables at [0x39BEE8] / [0x39BEEC] / [0x39C0F0] / [0x39C928], the globals
 *    0x39C904..0x39C90C and constants;
 *  - between two of its calls the loop runs 0x426B0 -> 0x402C0 -> the agent's position getter: 0x409E0 (the agent's
 *    +0x10 object, vtable +4) or 0x20FEF0 (its parent's +4 object) -> 0x1FA0A0 / 0x15E20 / 0x20E2F0 - every agent of
 *    every snapshot is one of the two - which write only their out vector and their own frames and read no caller
 *    register before writing it; and 0x447A0's own compare, which writes only its locals. So between two calls
 *    nothing writes what 0x234180 reads - when the node and the four tables lie outside the stack around this call
 *    (checked once per 0x447A0 call: always so for the game's road data) and every agent met since the last real call
 *    has one of the two getters (checked for each agent, from what the loop itself reads; a page that is not mapped
 *    counts as unknown and is not read).
 * So, with dpl_spawn_hoist set, within one 0x447A0 call:
 *  - the first call of 0x234180 (and any after an unknown getter or a failed check) runs and is recorded: its out
 * (the game's instructions are left out here)
 *  - a later call writes the recorded out vector, sets eax and pops like the callee. eax is the only register live
 *    after the call: from 0x447DE the loop and 0x426B0's tree read no other register before writing it (xrbw.py:
 * (the game's instructions are left out here)
 *    they read) - so what else 0x234180 writes (ecx, edx, xmm0..4, x87, flags) is dead there, and at 0x447A0's return
 *    each such register holds what the original leaves: the compare's last write, or, where nothing after 0x234180
 *    writes it, the value of the first (real) call, which every call of the loop writes alike;
 *  - when 0x447A0 returns after such a replay, the last iteration's two calls run again in order from that iteration's
 *    register state (0x234180, then 0x447DE..0x447E7 and 0x426B0, both pure), so the dead stack below 0x447A0 - which
 *    holds what 0x234180 saved there, among it the agent in edi - is the original's; the registers are put back.
 *    So 0x447A0 makes at most two 0x234180 calls instead of one per agent.
 * One 0x447A0 at a time (global state; the game / tick thread; 0x447A0 does not nest); a 0x234180 call on another
 * context than the 0x447A0 call's runs.
 * A loop of no agent makes no 0x234180 call and one of one agent a single, real one: both take the plain path (no
 * replay, no re-run).
 * dpl_spawn_hoist = 0 (the default until the device confirms it): every call runs, as the typed code alone (the A / B
 * switch; the port's in-game menu toggle "SPAWN HOIST"). */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(XH_HARNESS)
#include <stdio.h>
#define DPL_OWN_CALL(addr, fn) do { uint32_t xvfn_ = xv_cur_fn; xv_cur_fn = 0x80000000u | (uint32_t)(addr); fn(c); xv_cur_fn = xvfn_; } while (0)
#else
#define DPL_OWN_CALL(addr, fn) XV_HLE_CALL(addr, fn)
#endif

void xv_hle_DplPhys447A0(xctx *c);
void xv_hle_DplPhys234180(xctx *c);
void xv_hle_DplPhys426B0(xctx *c);

int dpl_spawn_hoist = 0;                /* the switch (exported; the port's menu toggle writes it through a weak extern) */
uint32_t dpl_spawn_hoist_n[4];          /* 0x447A0 calls through the hoist, 0x234180 calls replayed, exit re-runs,
                                           0x234180 calls run because a check failed (an unknown getter, inputs on the
                                           stack, another context) */
#if defined(XH_HARNESS)
/* harness only: 1 = verify mode - every would-be replay runs the call and compares what the replay would give - the
 * out vector, eax, esp and the callee-saved registers - with what the call gives, and every guest store made during
 * a 0x447A0 call (by it, 0x234180, the getters - any checked store) is checked against the stack window the proof
 * relies on. dpl_spawn_hoist_vn: replays compared, mismatches, stores outside the window, and (for information) calls
 * whose dead registers differ from the recorded call's - a call whose path leaves a register unwritten (an unmapped
 * node in a fuzzed state); the first of each printed. dpl_spawn_hoist_watch = 1 checks the stores against the window
 * with the hoist acting (the 0x447A0 call and its exit re-run), into vn[2] too. dpl_spawn_hoist_it: 0x447A0 calls by
 * their loop's 0x234180 calls - 0, 1, 2 or more - and the calls of 0 or 1 that replayed or re-ran (must stay 0).
 * Self-test mutants in dpl_spawn_hoist_mut: 1 no exit re-run, 2 a replay writes a stale out vector (its first word
 * off by one bit), 3 the exit re-run leaves out 0x426B0 */
uint32_t dpl_spawn_hoist_verify, dpl_spawn_hoist_watch, dpl_spawn_hoist_mut, dpl_spawn_hoist_vn[4], dpl_spawn_hoist_it[4];
static uint32_t it_calls_, it_hoisted_;
#define MUT(k) (dpl_spawn_hoist_mut == (k))
#else
#define MUT(k) 0
#endif

#define SITE_RET 0x000447DEu            /* 0x447D9 call 0x234180, the agent loop's */

#if defined(XH_HARNESS)
/* verify mode's information: the registers 0x234180 writes (eax ecx edx, the lazy flags and df, the x87 stack and
 * status, xmm0..xmm4) after a call */
typedef struct {
    uint32_t r[3], df, fl[9];
    double st[8];
    uint32_t fsp;
    uint16_t fsw, fcw;
    float xmm[5][4];
} regs_t;
static void regs_get(const xctx *c, regs_t *s)
{
    memset(s, 0, sizeof *s);
    memcpy(s->r, c->r, sizeof s->r);
    s->df = c->df;
    memcpy(s->fl, &c->f_kind, sizeof s->fl);
    memcpy(s->st, c->st, sizeof s->st);
    s->fsp = c->fsp; s->fsw = c->fsw; s->fcw = c->fcw;
    memcpy(s->xmm, c->xmm, sizeof s->xmm);
}
#endif

static struct {
    xctx *ctx;                          /* the context of the 0x447A0 call in progress (0: none) */
    uint32_t e;                         /* its entry esp */
    uint32_t valid;                     /* a record usable for the next call */
    uint32_t node, t, out, esp, ebp;    /* the recorded call's inputs */
    uint32_t vec[4], eax;                
    uint32_t last_replayed;             /* the last call of this 0x447A0 call was a replay: re-run at exit */
    xctx last;                          /* the register state at that call's entry */
#if defined(XH_HARNESS)
    regs_t after;                       /* verify mode: the registers after the recorded call */
#endif
} h_;

/* a word of guest memory when its page is mapped (a checked build would note an unmapped read as the
 * replacement's: such a page makes the getter unknown and is not read) */
static int rd(xctx *restrict c, uint32_t a, uint32_t *v)
{
    DPL_LOCAL_BASES(c);
#if defined(XV_CHECK_GUEST_ADDRESS)
    if (a >= 0xFD000000u || XV_HOST_XPT()[a >> 12] == xv_trash_off || XV_HOST_XPT()[(a + 3u) >> 12] == xv_trash_off)
        return 0;
#endif
    *v = X_M32(a);
    return 1;
}

/* the agent node's position getter one of the two pure ones (the loop reads the same words right after) */
static int known(xctx *restrict c, uint32_t nd)
{
    uint32_t a, p, vt, t, s, vt2;
    if (!rd(c, nd + 8u, &a) || !rd(c, a + 8u, &p))
        return 0;
    if (p == 0u)
        return rd(c, a + 0x10u, &vt) && rd(c, vt + 4u, &t) && t == 0x000409E0u;
    return rd(c, p + 4u, &vt) && rd(c, vt + 4u, &t) && t == 0x0020FEF0u && rd(c, p + 4u + 0x28u, &s) &&
           rd(c, s, &vt2) && rd(c, vt2 + 0xCu, &t) && t == 0x001FA0A0u;
}

/* [lo, lo + len) clear of what the loop writes: the stack around this 0x447A0 call (its frame, arguments and the
 * frames below it, all within [e - 0x1000, e + 0x400)) */
static int outside(uint32_t lo, uint32_t len, uint32_t e)
{
    const uint64_t a = lo, b = (uint64_t)lo + len;
    return !(a < (uint64_t)e + 0x400u && b + 0x1000u > (uint64_t)e);
}
static int inputs_clear(xctx *restrict c, uint32_t node, uint32_t e)
{
    uint32_t t40, t8, t20, t16;
    return outside(node, 16u, e) && rd(c, 0x0039BEECu, &t40) && rd(c, 0x0039BEE8u, &t8) && rd(c, 0x0039C0F0u, &t20) &&
           rd(c, 0x0039C928u, &t16) && outside(t40, 0x10000u * 40u + 40u, e) && outside(t8, 0x100u * 8u + 8u, e) &&
           outside(t20, 0x10100u * 20u + 20u, e) && outside(t16, 0x10100u * 16u + 16u, e) &&
           outside(0x0039C904u, 12u, e);
}

#if defined(XH_HARNESS)
/* verify mode: the call ran (c, from the state `before`); what the replay would give against what it gave - the out
 * vector, eax, esp and the callee-saved registers (a mismatch); the other registers it writes against the recorded
 * call's (dead after the call: counted for information) */
static void verify(xctx *restrict c, const xctx *before, uint32_t out)
{
    DPL_LOCAL_BASES(c);
    int bad = c->r[0] != h_.eax || c->r[4] != before->r[4] + 12u || c->r[3] != before->r[3] || c->r[5] != before->r[5] ||
              c->r[6] != before->r[6] || c->r[7] != before->r[7];
    for (unsigned k = 0; k < 4u; ++k) bad |= X_M32(out + 4u * k) != h_.vec[k];
    ++dpl_spawn_hoist_vn[0];
    if (bad && dpl_spawn_hoist_vn[1]++ < 20u) {
        printf("hoist verify mismatch: node %08X t %08X out %08X esp %08X edi %08X\n", h_.node, h_.t, out, c->r[4], c->r[7]);
        printf("  eax real %08X replay %08X; esp %08X / %08X\n", c->r[0], h_.eax, c->r[4], before->r[4] + 12u);
        for (unsigned k = 0; k < 4u; ++k)
            if (X_M32(out + 4u * k) != h_.vec[k]) printf("  out[%u] real %08X replay %08X\n", k, X_M32(out + 4u * k), h_.vec[k]);
    }
    regs_t now;
    regs_get(c, &now);
    if (memcmp(&now, &h_.after, sizeof now)) ++dpl_spawn_hoist_vn[3];
}
#endif

/* 0x234180 as the batch's code calls it: the agent loop's call (returning to 0x447DE) of the 0x447A0 call in progress
 * replays when it can; every other call runs */
void xv_hle_DplPhys234180h(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t esp = c->r[4];
    if (h_.ctx != c || DPL_SM32(esp) != SITE_RET) {
        DPL_OWN_CALL(0x234180u, xv_hle_DplPhys234180);
        return;
    }
    const uint32_t node = c->r[1], out = DPL_SM32(esp + 4u), t = DPL_SM32(esp + 8u), ebp = c->r[5];
#if defined(XH_HARNESS)
    ++it_calls_;
#endif
    const int pure = known(c, c->r[7]);   /* this iteration's agent: its getter runs after this call */
    if (h_.valid && pure && node == h_.node && t == h_.t && out == h_.out && esp == h_.esp && ebp == h_.ebp) {
#if defined(XH_HARNESS)
        if (dpl_spawn_hoist_verify) {
            const xctx before = *c;
            DPL_OWN_CALL(0x234180u, xv_hle_DplPhys234180);
            verify(c, &before, out);
            h_.last_replayed = 0u;
            return;
        }
#endif
        h_.last = *c;
        for (unsigned k = 0; k < 4u; ++k) X_W32(out + 4u * k) = h_.vec[k] ^ (MUT(2) && k == 0u ? 1u : 0u);
        c->r[0] = h_.eax;
        c->r[4] = esp + 12u;
        h_.last_replayed = 1u;
        ++dpl_spawn_hoist_n[1];
#if defined(XH_HARNESS)
        it_hoisted_ = 1u;
#endif
        return;
    }
    DPL_OWN_CALL(0x234180u, xv_hle_DplPhys234180);
    h_.last_replayed = 0u;
    h_.valid = 0u;
    if (pure && inputs_clear(c, node, h_.e)) {
        h_.valid = 1u;
        h_.node = node; h_.t = t; h_.out = out; h_.esp = esp; h_.ebp = ebp;
        for (unsigned k = 0; k < 4u; ++k) h_.vec[k] = X_M32(out + 4u * k);
        h_.eax = c->r[0];
#if defined(XH_HARNESS)
        regs_get(c, &h_.after);
#endif
    } else {
        ++dpl_spawn_hoist_n[3];
    }
}

/* the last iteration again, from its register state: 0x234180 (0x447D4..0x447D9: its pushes), then 0x447DE..0x447E7
 * and 0x426B0, as the typed 0x447A0 makes them; the registers back as 0x447A0 left them */
static void rerun(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const xctx saved = *c;
    const uint32_t e = h_.e;
    *c = h_.last;
    DPL_SW32(e + 0xFFFFFFA0u) = SITE_RET;
    DPL_SW32(e + 0xFFFFFFA4u) = h_.out;
    DPL_SW32(e + 0xFFFFFFA8u) = h_.t;
    c->r[4] = e + 0xFFFFFFA0u;
    DPL_OWN_CALL(0x234180u, xv_hle_DplPhys234180);
     
    DPL_SW32(e + 0xFFFFFFA4u) = 0x000447ECu;
    DPL_SW32(e + 0xFFFFFFA8u) = e + 0xFFFFFFB8u;
    c->r[6] = c->r[0];
    c->r[1] = c->r[7] + 8u;
    c->r[4] = e + 0xFFFFFFA4u;
    if (!MUT(3))
        DPL_OWN_CALL(0x426B0u, xv_hle_DplPhys426B0);
    *c = saved;
}

#if defined(XH_HARNESS)
/* verify mode's store observer: a checked guest store outside [e - 0x1000, e + 0x400) during the 0x447A0 call */
static void win_store(uint32_t a)
{
    if (a - (h_.e - 0x1000u) >= 0x1400u && dpl_spawn_hoist_vn[2]++ < 20u)
        printf("hoist verify: a store at %08X outside the stack window (0x447A0's esp %08X)\n", a, h_.e);
}
#endif

#if defined(XH_HARNESS)
/* harness only: a case that stops inside 0x447A0 unwinds past its exit below and leaves the state set; the generators of
 * the tests that run the typed 0x447A0 directly drop it at each case's start */
void dpl_spawn_hoist_reset(void)
{
    h_.ctx = 0;
    h_.valid = 0u;
    h_.last_replayed = 0u;
}
#endif

/* 0x447A0 as the batch's code calls it (0x447A0 does not nest: each call starts from a fresh state) */
void xv_hle_DplPhys447A0h(xctx *restrict c)
{
    if (!dpl_spawn_hoist) {
        xv_hle_DplPhys447A0(c);
        return;
    }
    ++dpl_spawn_hoist_n[0];
    h_.ctx = c;
    h_.e = c->r[4];
    h_.valid = 0u;
    h_.last_replayed = 0u;
#if defined(XH_HARNESS)
    void (*const wr)(uint32_t) = xh_wr_fn;
    if (dpl_spawn_hoist_verify || dpl_spawn_hoist_watch) xh_wr_fn = win_store;
    it_calls_ = 0u;
    it_hoisted_ = 0u;
#endif
    xv_hle_DplPhys447A0(c);
    h_.ctx = 0;
    h_.valid = 0u;
    if (h_.last_replayed && !MUT(1)) {
        rerun(c);
        ++dpl_spawn_hoist_n[2];
#if defined(XH_HARNESS)
        it_hoisted_ = 1u;
#endif
    }
    h_.last_replayed = 0u;
#if defined(XH_HARNESS)
    xh_wr_fn = wr;
    ++dpl_spawn_hoist_it[it_calls_ < 2u ? it_calls_ : 2u];
    if (it_calls_ < 2u && it_hoisted_) ++dpl_spawn_hoist_it[3];
#endif
}
