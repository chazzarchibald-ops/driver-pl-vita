/* dpl_lod_pedfar.c (P2, 2026-10-30) - D7 FAR PEDS THINK LESS (NOT EXACT; results/d7_screen.txt, results/d7.txt).
 *
 * `int dpl_ped_far_rate = 0;` menu FAR PEDS THINK LESS (NOT EXACT): 0 OFF, 1 RATE 2, 2 RATE 2+4.
 * The row of the pedestrian update 0x14C200 (a virtual method, vtable 0x2F3D50; called once per ped per working tick -
 * the pedestrian tick works 1 sim tick in 4 - from 0x7AB10, the 0x8FE00 loop and 0x151B20):
 *   - OFF, a near ped (under D7_MID units), and the special ped [ped+0x760] == 0 (its update also copies into the
 *     0x331890.. globals and counts 0x331814): the lift's verbatim copy (src/dpl_lod_pedfarc_hle.c) - exact.
 *   - a far ped: rate 2 (beyond D7_MID), 4 beyond D7_FAR with RATE 2+4. On its off ticks the call returns at once (it
 *     pops its return address, as the update's `ret`; its callers reload eax). On its run tick the typed tree
 *     (src/dpl_lod_pedfar_hle.c) runs with the rate folded in, so the ped covers the same ground as before:
 *       - the 1/30 s step the update pushes to 0x1660C0 / 0x1445F0 / 0x1470D0 / 0x167570 becomes rate x 1/30
 *         (dpl_d7_own_pre, before each of those own calls: the slot is rewritten only while it holds 1/30);
 *       - the animation steps (the update calls [ped+0xD0]'s +3Ch four times when +34h is not -1) are NOT scaled: a far
 *         ped's animation steps at its update rate (plain skip). The scaling hook (4 x (rate - 1) more steps at 0x14C36A)
 *         is behind DPL_D7_ANIM_STEPS, off: no fixture ever ran that block.
 *     Everything else per ped (its body / collision object 0x140730, a separate call) runs every working tick.
 * Distance: the ped's position [ped+0x40..0x48] to the camera point D1 uses ([[0x339804]+0x70..0x78]). Each ped keeps
 * a phase in a small table (64 entries, keyed by the ped's address), staggered by its slot so the far peds' run ticks
 * spread out. A ped that comes within D7_MID runs on its very next call.
 *
 * `int dpl_ped_typed = 0;` menu PEDESTRIANS TYPED (EXACT; P2 10-30, results/pedtyped.txt): every call that would run
 * the verbatim copy above (OFF, near, the special ped, a full phase table) runs the typed tree at the normal step
 * instead - the same tree, d7_scale 0, so dpl_d7_own_pre changes nothing (tests/t_lod_pedfar.c PedTyped: exact).
 * Both switches off = the verbatim copy. With FAR PEDS TIMING on, the row times every call it takes (both paths):
 * dpl_ped_row_us / dpl_ped_row_n, the menu's 5 s "[peds]" line. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_guest.h"   /* (no DPL_GUEST_LOCALS: the ped and the camera as guest memory) */

int dpl_ped_far_rate = 0;   /* 0 off; 1 RATE 2 (far peds every 2nd working tick); 2 RATE 2+4 (every 4th beyond D7_FAR) */
/* counters (the menu's 5 s line): calls by band (near / mid / far), far runs, far skips, special-ped calls */
uint32_t dpl_ped_far_calls[3], dpl_ped_far_runs, dpl_ped_far_skips, dpl_ped_far_special;
#if defined(XH_HARNESS)
int dpl_ped_typed = 0;      /* (the harness: its tests switch it, t_lod_pedfar.c) */
#else
int dpl_ped_typed = 1;      /* 1: the normal-rate calls run the typed tree (exact), the menu's default; 0: the verbatim copy */
#endif
uint64_t dpl_ped_row_us;    /* with dpl_pedfar_timing: the row's calls (every path), inclusive us and count */
uint32_t dpl_ped_row_n;
extern uint32_t dpl_pedfar_timing;   /* (src/dpl_lod_pedfarc_hle.c: menu FAR PEDS TIMING) */
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
static inline uint64_t d7_now(void) { return sceKernelGetProcessTimeWide(); }
#else
static inline uint64_t d7_now(void) { return 0; }
#endif

#define D7_MID 100.0f    /* the screen's two clusters: near peds 4-25 units, the rest of the pool 180-330 */
#define D7_FAR 200.0f
#define D7_DT_BITS 0x3D088889u   /* the update's 1/30 s step */

void xv_hle_DplT0014C200Timed(xctx *restrict c);   /* the verbatim copy */
void xv_hle_DplPedFarT14C200(xctx *restrict c);    /* the typed tree */
extern void (*dpl_d7_anim_hook)(xctx *c, uint32_t ea);

static uint32_t d7_r32(uint32_t a) { return *(const xu32_u *)X_G(a); }
static void d7_w32(uint32_t a, uint32_t v) { *(xu32_u *)X_GW(a) = v; }
static float d7_f(uint32_t a) { const uint32_t w = d7_r32(a); float f; memcpy(&f, &w, 4); return f; }

static unsigned d7_scale;    /* the far ped's rate while its typed update runs (0 outside) */
static uint32_t d7_ped;      /* that ped */

/* before each own call of the typed tree: the step slot of the four sub-steps that take one (at the call, the return
 * address at esp: 0x1660C0 (ped, ped + 10h, dt) and 0x167570 (a, b, dt): esp + 0Ch; 0x1445F0 (dt), 0x1470D0 (dt):
 * esp + 4) */
#if defined(XH_HARNESS)
void (*dpl_d7_own_probe)(uint32_t addr);   /* (harness only: tests/t_lod_pedfar.c's PedFarDiag counts the own calls) */
xv_fn_t (*dpl_d7_own_swap)(uint32_t addr);  /* (harness only: the typed tree's own-call mutants, tests/t_lod_pedfar.c) */
#endif
void dpl_d7_own_pre(xctx *c, uint32_t addr)
{
#if defined(XH_HARNESS)
    if (dpl_d7_own_probe) dpl_d7_own_probe(addr);
#endif
    if (d7_scale < 2u) return;
    uint32_t off;
    switch (addr) {
    case 0x1660C0u: case 0x167570u: off = 0x0Cu; break;
    case 0x1445F0u: case 0x1470D0u: off = 0x04u; break;
    default: return;
    }
    const uint32_t a = c->r[4] + off;
    if (d7_r32(a) != D7_DT_BITS) return;
    float dt; const uint32_t b = D7_DT_BITS; memcpy(&dt, &b, 4);
    dt *= (float)d7_scale;                       /* (2 / 4: an exact power-of-two scaling) */
    uint32_t w; memcpy(&w, &dt, 4);
    d7_w32(a, w);
}

#if defined(DPL_D7_ANIM_STEPS)
/* (OFF by default: the animation block "+34h != -1" never ran on any fixture, so this is untested - without it a far
 * ped's animation simply steps at its update rate, invisible at 100+ units. Define DPL_D7_ANIM_STEPS to bring it back
 * once a fixture exercises it.)
 * At 0x14C36A (the 4th animation step's vtable load, inside "+34h != -1"): 4 x (rate - 1) more steps of [ped+0xD0]'s
 * +3Ch, called below the update's frame (esp as the 3rd step's call left it) */
static void d7_anim(xctx *c, uint32_t ea)
{
    (void)ea;
    if (d7_scale < 2u) return;
    const uint32_t obj = d7_ped + 0xD0u, esp0 = c->r[4], ecx0 = c->r[1];
    for (unsigned i = 0; i < 4u * (d7_scale - 1u); ++i) {
        const uint32_t vt = d7_r32(obj), target = d7_r32(vt + 0x3Cu);
        c->r[4] = esp0 - 4u; d7_w32(c->r[4], 0x0014C36Au);   /* (a return address inside the update) */
        c->r[1] = obj;
        { const uint32_t s_ = xv_cur_fn; xv_call(c, target); xv_cur_fn = s_; }
    }
    c->r[4] = esp0; c->r[1] = ecx0;
}
#endif

static struct { uint32_t ped, n; } d7_tab[64];
static unsigned d7_slot(uint32_t ped)
{
    unsigned h = (ped >> 4) & 63u;
    for (unsigned i = 0; i < 64u; ++i, h = (h + 1u) & 63u) {
        if (d7_tab[h].ped == ped) return h;
        if (!d7_tab[h].ped) { d7_tab[h].ped = ped; d7_tab[h].n = h; return h; }   /* (staggered by the slot) */
    }
    return 64u;   /* full: the ped runs every tick */
}

/* a call at the normal rate: the typed tree (PEDESTRIANS TYPED) or the verbatim copy */
static void d7_full(xctx *restrict c)
{
    if (dpl_ped_typed) { const uint32_t s_ = xv_cur_fn; xv_hle_DplPedFarT14C200(c); xv_cur_fn = s_; }
    else xv_hle_DplT0014C200Timed(c);
}

static void d7_row(xctx *restrict c)
{
    const int mode = dpl_ped_far_rate;
    const uint32_t ped = c->r[1];
    if (mode <= 0) { d7_full(c); return; }
    if (!d7_r32(ped + 0x760u)) { ++dpl_ped_far_special; d7_full(c); return; }
    const uint32_t cam = d7_r32(0x00339804u);
    unsigned rate = 1u, band = 0u;
    if (cam) {
        const float dx = d7_f(ped + 0x40u) - d7_f(cam + 0x70u), dy = d7_f(ped + 0x44u) - d7_f(cam + 0x74u),
                    dz = d7_f(ped + 0x48u) - d7_f(cam + 0x78u);
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (!(d2 < D7_MID * D7_MID)) { band = 1u; rate = 2u; }                      /* (a NaN: far) */
        if (band && !(d2 < D7_FAR * D7_FAR)) { band = 2u; if (mode >= 2) rate = 4u; }
    }
    ++dpl_ped_far_calls[band];
    if (rate == 1u) { d7_full(c); return; }
    const unsigned s = d7_slot(ped);
    if (s >= 64u) { d7_full(c); return; }
    const uint32_t n = d7_tab[s].n++;
    if (n % rate) { ++dpl_ped_far_skips; c->r[4] += 4u; return; }   /* (the update's `ret`) */
    ++dpl_ped_far_runs;
#if defined(DPL_D7_ANIM_STEPS)
    dpl_d7_anim_hook = d7_anim;
#endif
    d7_scale = rate; d7_ped = ped;
    { const uint32_t s_ = xv_cur_fn; xv_hle_DplPedFarT14C200(c); xv_cur_fn = s_; }
    d7_scale = 0u; d7_ped = 0u;
}

void xv_hle_DplPedFar14C200(xctx *restrict c)
{
    if (!dpl_pedfar_timing) { d7_row(c); return; }
    const uint64_t t0 = d7_now();
    d7_row(c);
    dpl_ped_row_us += d7_now() - t0; ++dpl_ped_row_n;
}
