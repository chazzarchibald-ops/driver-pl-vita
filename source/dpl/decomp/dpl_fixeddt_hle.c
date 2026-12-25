/* dpl_fixeddt_hle.c - E5 FIXED DT for pad-replay benches (recchain, 2026-11-15; menu row "fixdt" FIXED DT (REPLAY), PG_DBG,
 * default OFF, never saved). The screen and the design: decomp/results/recchain_fixeddt_screen_2026-11-15.txt.
 * v2 (11-16, results/staged_fixdt_v2): the REPLAY CHECK line only (below); the clock is unchanged.
 * v3 (P2 11-21, results/staged_l645_1121): w also leaves out 0x31B874..0x31B877, the render-state cache's last-set word (the
 *   draw passes', 0x258387 / 0x269566; results/fixdt_owners_1121); the label says so (31B877), so v2 and v3 w never compare.
 *
 * (the game's instructions are left out here)
 * guest cycle-clock read is a call of 0x23F99F (20 callers): the main loop's dt (0x1DBBA0), the render timer's rate (0x1E5310:
 * clamp(1/F + 1, 10, 30) Hz, F = QPC between its fires), 10 clock-seeded RNGs (0x625D0 0x62B20 0x69DC0 0x7C9C0 0x884F0 0x82070
 * 0xD6960 0xDD690 0xED640 0xDB930), the CRT's srand (0xFC900: a state's duration), stamps, the CRT cookie.
 *
 * (the game's instructions are left out here)
 *   OFF (dpl_fixdt_hz 0) and never ON in this run: the lift, verbatim (test/frozen_seed.c: code_071.c 9a8dc813ab1177d4), the
 *     rdtsc being x_rdtsc() as there.
 *   ON: the value is V, a virtual clock in the same 733,333,333 Hz ticks; each call then adds FX_STEP (1 us: no caller sees a
 *     zero-length interval). At the main loop's two call sites, known by the return address at [esp]:
 *       0x1DBBB7 (before the loop, its `last`): Vloop = V;
 *       0x1DBBE8 (each timed iteration, its `now`): V = max(V, Vloop + fixed); Vloop = V.
 *     So the main loop's own arithmetic gives dt = fixed = 733333333 / hz exactly (unless an iteration made more than
 *     fixed / FX_STEP calls: then V stays, dt is larger, and dpl_fixdt_late counts it); paused iterations make no call and add
 *     nothing. The render timer, the seeds, srand and the stamps read V too, so a run is a function of its inputs.
 *     ON at the first call of the run (a replay sets the switch before the guest starts): V starts at FX_BASE (10 s), a
 *     constant. Turned ON later: V = max(V, the clock OFF would return), Vloop = 0 (one dt of real time, then fixed).
 *   OFF after ON: the clock OFF returns is x_rdtsc() + an offset, raised at the switch so that time never goes back (a
 *     negative dt becomes the cap; a negative F drops the render rate to 10 Hz). The offset is 0 until the switch has been ON.
 *   The game's context is the one seen at the two main-loop sites; an ON call from another xctx counts in
 *   dpl_fixdt_offthread (a [fail] item): V's order would then depend on timing.
 * Every FX_CHECK_EVERY (150) main-loop advances, ON only, the REPLAY CHECK line goes to dpl_fixdt_log (the port's logger):
 *   "[fixdt] frame N: V s, Hz, QPC calls, late, off-thread | data h0 .. h15 | h1 by 4 KB s0 .. s15 | h1 without 31B85C..31B877 w" (v3; v2: ..31B873)
 * h0..h15 = a hash of each 64 KB of .data/.bss (0x2FCFC0..0x3F5E70) at the start of that iteration, so two replays diff to the
 * first divergent frame and block. Every field is a function of the run's inputs: v2 dropped "(iterations I)", the main loop's
 * pass count (dpl_main_frames + dpl_main_paused), which counts the idle passes too and so differs in every replay.
 * s0..s15 = block 1 (0x30CFC0..0x31CFC0) by 4 KB (s14 = 0x31AFC0..0x31BFC0), and w = block 1 without the draw-state words
 * 0x31B85C..0x31B873, which the draw passes write (src/dpl_drawrun_hle.c 0x31B85C, dpl_drawconst_hle.c 0x31B864,
 * dpl_material_native_hle.c 0x31B868..0x31B870). R443 t2's three replays differed in h1 only, at 3 of 37 checks, and agreed
 * again at the next: s names the 4 KB, and w equal with h1 different means only those words differed (the overlapped draw
 * region still drawing when the check reads, the Port's first candidate).
 * The port's half (kernel clocks, audio, movies) reads V through dpl_fixdt_now() / dpl_fixdt_frame_now(): a seqlock-published
 * copy, safe from any thread (below). One writer: the game thread.
 * Host-only state; no weak references; nothing here is guest state except the two dwords QPC itself writes. */
/* ---- the generated file prelude (decomp/tools/timed_copy.py's, from xita_retail/xita/recomp's code_*.c) ---- */
#include "xv_recomp_protos.h"
#include "xv_icall.h"   /* r298: a cache at each xv_call site (the bodies are unchanged) */
#ifndef XV_CHECK_GUEST_ADDRESS
#undef X_G
#define X_G(a) ((void *)(xram_ + xpt_[(uint32_t)(a) >> 12] + ((uint32_t)(a) & 0xFFFu)))
#endif
/* XV_COW_CHECK (experiments/m3_snapshot): every table store checks the context's copy-on-first-write
 * limit (xv_x86rt.h xv_cow_gw), read once per function: the prelude's `const uint32_t *const xpt_ =
 * XV_XPT(c);` declares cowl_ = c->cow after xpt_ (XV_XPT appears in this file only there). All of it
 * here in the header, so the function bodies stay as they are (decomp's lifted.py copies them verbatim) */
#if defined(XV_COW_CHECK) && !defined(XV_CHECK_GUEST_ADDRESS)
#undef XV_XPT
#if defined(XV_CTX_XPT)
#define XV_XPT(c) ((c)->xpt); const uint32_t cowl_ = (c)->cow; (void)cowl_
#else
#define XV_XPT(c) ((const uint32_t *)g_xpt); const uint32_t cowl_ = (c)->cow; (void)cowl_
#endif
#undef X_GW
#if defined(XV_STAMP_WRITES)
#define X_GW(a) x_guest_stamp(xv_cow_gw(cowl_, c, xram_, xpt_, (uint32_t)(a)))
#else
#define X_GW(a) xv_cow_gw(cowl_, c, xram_, xpt_, (uint32_t)(a))
#endif
#endif
#undef X_IMG8
#undef X_IMG16
#undef X_IMG32
#define X_IMG8(a)  (*(uint8_t *)(imgb_ + (uint32_t)(a)))
#define X_IMG16(a) (*(xu16_u  *)(imgb_ + (uint32_t)(a)))
#define X_IMG32(a) (*(xu32_u  *)(imgb_ + (uint32_t)(a)))
#include "dpl_img_live.h"   /* XV_CTX_XPT: the image_live pages through the context's table */
/* the profile's image_live_pages (--ctx-xpt): through the context's table where it has one of its own */
#if defined(XV_CTX_XPT)
#define X_LM8(a) X_M8(a)
#define X_LM16(a) X_M16(a)
#define X_LM32(a) X_M32(a)
#define X_LW8(a) X_W8(a)
#define X_LW16(a) X_W16(a)
#define X_LW32(a) X_W32(a)
#else
#define X_LM8(a) X_IMG8(a)
#define X_LM16(a) X_IMG16(a)
#define X_LM32(a) X_IMG32(a)
#define X_LW8(a) X_IMG8(a)
#define X_LW16(a) X_IMG16(a)
#define X_LW32(a) X_IMG32(a)
#endif

/* --stack-fast: this thread's stack is one contiguous arena run (xk_thread_create checks), so a
 * stack address is xram_ + (stk_bias + address). XV_STACK_CHECK: every stack access compared with
 * the page-table walk (xv_stack_check logs a mismatch and returns the walked pointer). */
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_NO_STACK_FAST)
#define X_SG(a)  X_G(a)
#define X_SGW(a) X_GW(a)
#elif defined(XV_STACK_CHECK)
void *xv_stack_check(void *fast, void *walked, uint32_t address);
#define X_SG(a)  xv_stack_check(xram_ + (uint32_t)(stkb_ + (uint32_t)(a)), X_G(a), (uint32_t)(a))
#define X_SGW(a) X_SG(a)
#else
#define X_SG(a)  ((void *)(xram_ + (uint32_t)(stkb_ + (uint32_t)(a))))
#define X_SGW(a) X_SG(a)
#endif
#define X_SM8(a)   (*(uint8_t *)X_SG(a))
#define X_SM16(a)  (*(xu16_u  *)X_SG(a))
#define X_SM32(a)  (*(xu32_u  *)X_SG(a))
#define X_SM64(a)  (*(xu64_u  *)X_SG(a))
#define X_SMF32(a) (*(xf32_u  *)X_SG(a))
#define X_SW8(a)   (*(uint8_t *)X_SGW(a))
#define X_SW16(a)  (*(xu16_u  *)X_SGW(a))
#define X_SW32(a)  (*(xu32_u  *)X_SGW(a))
#define X_SW64(a)  (*(xu64_u  *)X_SGW(a))
#define X_SWF32(a) (*(xf32_u  *)X_SGW(a))
#undef X_PUSH32
#define X_PUSH32(v) do { uint32_t v__ = (uint32_t)(v); c->r[4] -= 4; X_SW32(c->r[4]) = v__; } while (0)
#undef X_POP32
#define X_POP32() ({ uint32_t v__ = X_SM32(c->r[4]); c->r[4] += 4; v__; })
/* ---- end of the generated prelude ---- */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef DPL_FIXDT_SLIP
#define DPL_FIXDT_SLIP 0                     /* the harness's --selftest mutants re-include this file with a slip (1..8) */
#endif

int dpl_fixdt_hz = 0;                        /* the switch (menu "fixdt"): 0 OFF (the default), else the fixed rate in Hz */
void (*dpl_fixdt_log)(const char *line);     /* the port's logger: the REPLAY CHECK lines */
uint32_t dpl_fixdt_calls;                    /* ON calls */
uint32_t dpl_fixdt_frames;                   /* main-loop advances (timed iterations) while ON */
uint32_t dpl_fixdt_late;                     /* advances where V was already past Vloop + fixed (dt > fixed) */
uint32_t dpl_fixdt_offthread;                /* ON calls from a context other than the game's: [fail] */
uint32_t dpl_fixdt_ons;                      /* OFF -> ON switches seen */

enum { FX_STEP = 733u, FX_CHECK_EVERY = 150u, FX_DATA_LO = 0x002FCFC0u, FX_DATA_HI = 0x003F5E70u, FX_BLOCK = 0x10000u };
enum { FX_SUB = 0x1000u, FX_SUB_BLOCK = 1u,             /* v2: the block the line shows by 4 KB (h1) */
       FX_DC_LO = 0x0031B85Cu, FX_DC_HI = 0x0031B878u,   /* v3: the draw-state words w leaves out (v2: to 0x31B874) */
       FX_LINE = 640u };                                 /* the line's buffer (~440 bytes, ~500 with the [fail] item) */
#define FX_BASE (10ull * 733333333ull)       /* V at a boot with the switch on: 10 s of ticks */
#define FX_RET_LAST 0x001DBBB7u               /* the main loop's call before the loop */
#define FX_RET_NOW  0x001DBBE8u               /* the main loop's call in each timed iteration */

/* the clock's state, one struct so the harness can set it per run (tests/t_fixeddt.c); host only */
struct dpl_fixdt_state {
    uint64_t v, vloop, ofs;                  /* V, its value at the main loop's last call, OFF's offset after ON */
    int on, seen, loop;                      /* ON at the last call; a call seen in this run; vloop is valid */
    xctx *game;                              /* the context of the main loop's calls */
    uint32_t off0;                           /* dpl_fixdt_offthread at the last check line */
};
struct dpl_fixdt_state dpl_fixdt_st;
const unsigned dpl_fixdt_st_bytes = (unsigned)sizeof(struct dpl_fixdt_state);
#define FX dpl_fixdt_st

/* V for the port's half, from any thread (the mixer on core 1, the kernel's clock paths): the game thread publishes V and Vloop
 * after every ON call behind a sequence counter (a seqlock: odd while it writes); a reader retries until it sees the same even
 * count before and after. Units: guest ticks at 733,333,333 Hz (us = V / 733.333...). 0 until the first ON call.
 *   dpl_fixdt_now()       V: the value the next ON QPC call returns (+733 a call, jumps at the main loop's advance)
 *   dpl_fixdt_frame_now() Vloop: V at the last main-loop advance (0x1DBBE8): exactly fixed more each timed iteration
 * A value read on ANOTHER thread depends on when it is read: use it for host pacing only. Anything the guest will see must be
 * derived on the game thread, at the guest's own call (then it is a function of the run's inputs). */
static uint32_t fx_seq, fx_pub[4];           /* V lo, hi, Vloop lo, hi */
static void fx_publish(void)
{
    const uint32_t s = fx_seq;
    __atomic_store_n(&fx_seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&fx_pub[0], (uint32_t)FX.v, __ATOMIC_RELAXED);
    __atomic_store_n(&fx_pub[1], (uint32_t)(FX.v >> 32), __ATOMIC_RELAXED);
    __atomic_store_n(&fx_pub[2], (uint32_t)FX.vloop, __ATOMIC_RELAXED);
    __atomic_store_n(&fx_pub[3], (uint32_t)(FX.vloop >> 32), __ATOMIC_RELAXED);
    __atomic_store_n(&fx_seq, s + 2u, __ATOMIC_RELEASE);
}
static uint64_t fx_read(unsigned i)
{
    uint32_t s0, s1, lo, hi;
    do {
        s0 = __atomic_load_n(&fx_seq, __ATOMIC_ACQUIRE);
        lo = __atomic_load_n(&fx_pub[i], __ATOMIC_RELAXED);
        hi = __atomic_load_n(&fx_pub[i + 1u], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        s1 = __atomic_load_n(&fx_seq, __ATOMIC_RELAXED);
    } while ((s0 & 1u) || s0 != s1);
    return ((uint64_t)hi << 32) | lo;
}
uint64_t dpl_fixdt_now(void) { return fx_read(0); }
uint64_t dpl_fixdt_frame_now(void) { return fx_read(2); }

/* the REPLAY CHECK's hash of guest data: FNV-1a over the 32-bit words of [lo, hi) in address order, the words in [slo, shi)
 * left out (slo = shi: none); reads only */
static uint32_t fx_fnv(uint32_t lo, uint32_t hi, uint32_t slo, uint32_t shi)
{
    uint32_t h = 0x811C9DC5u, buf[1024];
    for (uint32_t a = lo; a < hi; a += sizeof buf) {
        const uint32_t k = hi - a < sizeof buf ? hi - a : (uint32_t)sizeof buf;
        x_guest_read(buf, a, k);
        for (uint32_t i = 0; i < k / 4u; ++i) {
            const uint32_t w = a + 4u * i;
            if (w < slo || w >= shi) h = (h ^ buf[i]) * 0x01000193u;
        }
    }
    return h;
}
/* one value per 64 KB block of [lo, hi) (the line's h0..h15: the same values as v1's) */
unsigned dpl_fixdt_hash(uint32_t lo, uint32_t hi, uint32_t *out, unsigned max)
{
    unsigned n = 0;
    for (uint32_t b = lo; b < hi && n < max; b += FX_BLOCK, ++n) out[n] = fx_fnv(b, hi - b < FX_BLOCK ? hi : b + FX_BLOCK, 0u, 0u);
    return n;
}
/* the line (also the harness's way in) */
int dpl_fixdt_check(char *out, unsigned cap)
{
    uint32_t h[16], sub[16];
    const unsigned nh = dpl_fixdt_hash(FX_DATA_LO, FX_DATA_HI, h, 16u);
    const uint32_t b1 = FX_DATA_LO + (DPL_FIXDT_SLIP == 8 ? 0u : FX_SUB_BLOCK) * FX_BLOCK;
    for (unsigned i = 0; i < 16u; ++i) sub[i] = fx_fnv(b1 + i * FX_SUB, b1 + (i + 1u) * FX_SUB, 0u, 0u);
    const uint32_t w = DPL_FIXDT_SLIP == 7 ? fx_fnv(b1, b1 + FX_BLOCK, 0u, 0u) : fx_fnv(b1, b1 + FX_BLOCK, FX_DC_LO, FX_DC_HI);
    const uint32_t off = dpl_fixdt_offthread;
    int n = snprintf(out, cap, "[fixdt] frame %u: V %.3f s, %d Hz, QPC %u calls, %u late, %u off the game thread | data",
                     dpl_fixdt_frames, (double)FX.v / 733333333.0, dpl_fixdt_hz, dpl_fixdt_calls, dpl_fixdt_late, off);
    for (unsigned i = 0; i < nh && n > 0 && (unsigned)n < cap; ++i) n += snprintf(out + n, cap - (unsigned)n, " %08X", h[i]);
    if (n > 0 && (unsigned)n < cap) n += snprintf(out + n, cap - (unsigned)n, " | h1 by 4 KB");
    for (unsigned i = 0; i < 16u && n > 0 && (unsigned)n < cap; ++i) n += snprintf(out + n, cap - (unsigned)n, " %08X", sub[i]);
    if (n > 0 && (unsigned)n < cap) n += snprintf(out + n, cap - (unsigned)n, " | h1 without 31B85C..31B877 %08X", w);
    if (off != FX.off0 && n > 0 && (unsigned)n < cap)
        n += snprintf(out + n, cap - (unsigned)n, " [fail] fixed dt: %u QPC calls off the game thread", off - FX.off0);
    FX.off0 = off;
    return n > 0 ? n : 0;
}

 
static uint64_t fx_clock(xctx *restrict c, int hz, uint32_t ret)
{
    if (hz <= 0) {                                    /* OFF after ON: never back */
        const uint64_t r = x_rdtsc();
        if (FX.on) { FX.on = 0; if (DPL_FIXDT_SLIP != 4 && FX.v > r + FX.ofs) FX.ofs = FX.v - r; }
        return r + FX.ofs;
    }
    if (hz > 1000) hz = 1000;
    const uint64_t fixed = 733333333ull / (uint64_t)hz;
    if (!FX.on) {                                     /* switched on: at the run's first call, or later */
        if (!FX.seen && DPL_FIXDT_SLIP != 6) FX.v = FX_BASE;
        else { const uint64_t r = x_rdtsc() + FX.ofs; if (r > FX.v) FX.v = r; }
        FX.loop = 0; FX.on = 1; ++dpl_fixdt_ons;
    }
    if (ret == FX_RET_NOW) {
        FX.game = c;
        if (FX.loop) { const uint64_t t = FX.vloop + fixed; if (DPL_FIXDT_SLIP == 1 || t > FX.v) FX.v = t; else ++dpl_fixdt_late; }
        if (DPL_FIXDT_SLIP != 3) FX.vloop = FX.v;
        FX.loop = 1;
        if (++dpl_fixdt_frames % FX_CHECK_EVERY == 0u && dpl_fixdt_log) {
            char line[FX_LINE];
            if (dpl_fixdt_check(line, sizeof line)) dpl_fixdt_log(line);
        }
    } else if (ret == FX_RET_LAST) {
        FX.game = c; FX.vloop = FX.v; FX.loop = 1;
    } else if (FX.game && c != FX.game) {
        if (DPL_FIXDT_SLIP != 5) ++dpl_fixdt_offthread;
    }
    ++dpl_fixdt_calls;
    const uint64_t t = FX.v;
    FX.v += DPL_FIXDT_SLIP == 2 ? 0u : FX_STEP;
    if (!FX.game || c == FX.game) fx_publish();      /* one writer: the game thread (an off-thread call is a [fail] already) */
    return t;
}

/* ---- 0x0023F99F QueryPerformanceCounter: the lift's body (test/frozen_seed.c), the rdtsc's value from fx_clock while the
 * switch is ON or has been ON in this run ---------------------------------------------------------------------------- */
void xv_hle_DplQpc(xctx *restrict c)
{
    uint8_t *const xram_ = g_xram; const uint32_t *const xpt_ = XV_XPT(c); (void)xram_; (void)xpt_;
    uint8_t *const imgb_ = g_img_base; (void)imgb_;
    const uint32_t stkb_ = c->stk_bias; (void)stkb_;
    uint32_t fk_a = 0, fk_b = 0, fk_r = 0; (void)fk_a; (void)fk_b; (void)fk_r;
    const int hz = dpl_fixdt_hz;
     
    c->r[1] = X_SM32((c->r[4]+0x4u));
    /* 0023F9A3  rdtsc */
    { uint64_t t_ = (hz == 0 && !FX.on && !FX.ofs) ? x_rdtsc() : fx_clock(c, hz, X_SM32(c->r[4])); c->r[0] = (uint32_t)t_; c->r[2] = (uint32_t)(t_ >> 32); }
    FX.seen = 1;
     
    X_W32((c->r[1])) = c->r[0];
     
    X_W32((c->r[1]+0x4u)) = c->r[2];
     
    { uint32_t a_ = c->r[0], b_ = c->r[0]; uint32_t r_ = (uint32_t)(a_ ^ b_); c->r[0] = r_; }
     
    { uint32_t cf_ = XF_C(c); uint32_t a_ = c->r[0]; uint32_t r_ = (uint32_t)(a_ + 1); c->f_cf_override = 1; c->f_cf = cf_; c->r[0] = r_; }
    /* 0023F9AD  ret 4 */
    c->r[4] += 8; return;
}
