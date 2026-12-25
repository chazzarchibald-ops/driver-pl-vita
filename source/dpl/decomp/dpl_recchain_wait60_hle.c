/* MISSION WAITS AT FULL RATE (recchain 2026-12-24, RC-30 D, BA454). NOT EXACT AGAINST THE LIFT when on at 60 Hz: it puts back what the original does at 120 Hz.
 * Exact when 60 HZ GAME TICKS is off.
 *
 * A mission is a net of nodes. The scheduler 0xD2F00 calls a live node's step 0xD54D0 every N ticks, N = what the node's own update (vtable +40h) returned last.
 * Many updates return a CONSTANT made for 120 ticks a second (0Ah, 14h, 1Eh, 3Ch, 78h): at 60 Hz they look half as often. Here such a constant is halved, for the updates
 * in the list below only and only when the number is that update's constant. NOT in the list because right already: AREA_WATCH / VOLUME_WATCH 0xE9EB0
 * (dpl_tick60_triggers), COUNTDOWN_INTRO 0xE8D40 (count60), the ones made from [2E88F8]; and 0xD8FF0 (computed, not followed).
 * Four things count ticks themselves:
 *   0xDECB0, the start of FAIL_MISSION: 600 ticks into +60h, one off each update; the number shown is int(+60h * tick length + 1): 5..1 at 120 Hz, 10..1 at 60. Here 300.
 *   0xDFA30, the after-step of CHARACTERWATCHTARGETEDBYPLAYER: +54h counts to 78h, then "was targeted" (+4Ch) goes off. Here two a tick.
 *   0xE3B30, AI_NEGOTIATOR (the mission of "Bishop lives", the film mission_11_3): [32CE08] counts to 78h between two looks for the target; 0xE31A0 turns the gun a part of the way
 *           each tick. Here the counter goes two a tick and 0xE31A0 runs twice. Its rate of fire and the time it gives a turn (+7Ch) come from [2E88F8]: right already, kept.
 *
 * All four are reached only through the function table, so the linker's --wrap catches every call: no regen.
 * `int dpl_wait60 = 1;` (menu MISSION WAITS AT FULL RATE, key wait60, default 1 = this initializer; read at every step). A wait that is running when either switch changes
 * ends as it began, at most a second; a failure countdown too, at most 10 s. */
#include "xv_recomp_protos.h"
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

#if !defined(XH_HARNESS)
void xk_os_log(const char *fmt, ...);
#endif
extern int dpl_tick60;                  /* 60 HZ GAME TICKS at the last boot (dpl_tick60_hle.c) */
int dpl_wait60 = 1;
unsigned dpl_wait60_n;      /* waits halved */
void __real_f_000D54D0(xctx *restrict c); void __wrap_f_000D54D0(xctx *restrict c);
void __real_f_000DECB0(xctx *restrict c); void __wrap_f_000DECB0(xctx *restrict c);
void __real_f_000DFA30(xctx *restrict c); void __wrap_f_000DFA30(xctx *restrict c);
void __real_f_000E3B30(xctx *restrict c); void __wrap_f_000E3B30(xctx *restrict c);
void f_000E31A0(xctx *restrict c);
#define ON (dpl_tick60 && dpl_wait60)

static uint32_t wait_of(uint32_t up)            /* the constant an update returns, 0 = not in the list */
{
    switch (up) {
    case 0x000DE310u:                           /* COUNTER_WATCH */
    case 0x000D5A70u:                           /* PROXIMITY_CHECK */
    case 0x000E94D0u: return 0x0Au;             /* CHARACTER_WATCH */
    case 0x000E8AD0u: return 0x14u;             /* PLAY_STREAMED_AUDIO; adds 1/6 s a look to its own limit */
    case 0x000ED460u:                           /* RANDOM_ACTOR_ENABLE */
    case 0x000EE730u: return 0x1Eu;             /* VEDIT_CONTROL */
    case 0x000E22E0u: return 0x3Cu;             /* AI_CHASE */
    case 0x000E0590u:                           /* CHARACTER_WATCH_IS_IN_VEHICLE */
    case 0x000EA300u:                           /* PROP_WATCH */
    case 0x000E6E50u:                           /* HUD_CLOCK_CONTROL */
    case 0x000ED020u:                           /* ANIMATION_CONTROL */
    case 0x000E2B90u:                           /* AI_RACETRACK */
    case 0x000EB9A0u:                           /* PLAYER_PROFILE_WATCH */
    case 0x000E3B30u: return 0x78u;             /* AI_NEGOTIATOR while it has no actor */
    }
    return 0u;
}

void __wrap_f_000D54D0(xctx *restrict c)
{
    if (!ON) { __real_f_000D54D0(c); return; }
    uint8_t *const xram_ = g_xram; const uint32_t *const xpt_ = XV_XPT(c); (void)xram_; (void)xpt_;
    const uint32_t vt = X_M32(c->r[1]);         /* before: the step may free the node */
    __real_f_000D54D0(c);
    const uint32_t w = c->r[0];
    if (w > 1u && w <= 0x78u && wait_of(X_M32(vt + 0x40u)) == w) { c->r[0] = w >> 1; ++dpl_wait60_n; }
}
void __wrap_f_000DECB0(xctx *restrict c)
{
    if (!ON) { __real_f_000DECB0(c); return; }
    uint8_t *const xram_ = g_xram; const uint32_t *const xpt_ = XV_XPT(c); (void)xram_; (void)xpt_;
    const uint32_t n = c->r[1];
    __real_f_000DECB0(c);
    const int set = X_M32(n + 0x60u) == 0x44160000u;                /* 600.0 */
    if (set) X_W32(n + 0x60u) = 0x43960000u;                        /* 300.0 */
#if !defined(XH_HARNESS)
    xk_os_log("[wait60] a mission failure starts: countdown %s, %u waits halved so far\n", set ? "300 ticks" : "as it was", dpl_wait60_n);
#endif
}
void __wrap_f_000DFA30(xctx *restrict c)
{
    if (!ON) { __real_f_000DFA30(c); return; }
    uint8_t *const xram_ = g_xram; const uint32_t *const xpt_ = XV_XPT(c); (void)xram_; (void)xpt_;
    const uint32_t n = c->r[1], k = X_M32(n + 0x54u);
    __real_f_000DFA30(c);
    if ((int32_t)k < 0x78 && X_M32(n + 0x54u) == k + 1u) X_W32(n + 0x54u) = k + 2u;
}
void __wrap_f_000E3B30(xctx *restrict c)
{
    if (!ON) { __real_f_000E3B30(c); return; }
    uint8_t *const xram_ = g_xram; const uint32_t *const xpt_ = XV_XPT(c); (void)xram_; (void)xpt_;
    const uint32_t n = c->r[1], k = X_M32(0x32CE08u);
    __real_f_000E3B30(c);
    const uint32_t a = X_M32(n + 0x40u);
    if (!a || c->r[0] != 1u || X_M32(0x32CE08u) == k) return;       /* no actor: only the wait */
    if (k + 1u < 0x78u) X_W32(0x32CE08u) = k + 2u >= 0x78u ? 0u : k + 2u;
    const uint32_t left = X_M32(n + 0x7Cu);                         /* the turn's time, 4 off each call: made from [2E88F8], right already; it must not go twice as fast */
    X_PUSH32(a); X_PUSH32(0x000E3C75u);                             /* the gun's second turn, as 0xE3C6D calls it; it keeps ebx, esi, edi, ebp and pops its argument */
    c->r[1] = n; f_000E31A0(c);
    X_W32(n + 0x7Cu) = left;
    c->r[0] = 1u;
}
