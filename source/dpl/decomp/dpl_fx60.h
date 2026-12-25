/* dpl_fx60.h - EFFECTS AT FULL RATE (recchain 2026-12-12, RULINGS_1211_ADD49 DD3). The world effects (engine, exhaust and tyre
 * smoke, sparks, debris) advance by a fixed half step a game tick, so with 60 HZ GAME TICKS they run at half the Xbox's speed.
 * dpl_tick60_fx (menu EFFECTS AT FULL RATE, default 0 = today) with dpl_tick60 on: two single steps a tick.
 * Off, or at 120 Hz: every macro gives the lift's own value and every path is the lift's. */
#pragma once
extern int dpl_tick60;        /* src/dpl_tick60_hle.c; set at boot */
extern int dpl_tick60_fx;     /* src/dpl_recchain_fx60_hle.c */
extern int dpl_fx60_first;    /* 1 during the first of the two steps (the tick's own thread sets and reads it) */
#define DPL_FX60_ON (dpl_tick60 && dpl_tick60_fx)
/* a speed x the tick's length = what ONE step adds: the Xbox's 1/120, not 1/60. f 1/60 is exactly twice f 1/120, so x 0.5 gives
 * the Xbox's bits */
#define DPL_FX60_DT(v) (DPL_FX60_ON ? (v) * 0.5f : (v))
/* the drawer's look-ahead = the fraction of the tick gone x 0.5 steps a tick (0x129AA0, 0x1213C2); now 1 step a tick */
#define DPL_FX60_LOOK(v) (DPL_FX60_ON ? (v) * 2.0f : (v))
