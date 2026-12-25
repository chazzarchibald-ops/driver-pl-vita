/* dpl_sky.h - the sky's draw switches, as gated calls in the sky renderer's timed copy (src/dpl_skysplit_hle.c,
 * tools/timed_copy.py --gate; the row 0x1A3BB0). Switches defined in src/dpl_sky_hle.c.
 *
 * The time-of-day manager M = [0x339BC4] (vtable 0x2EB628; its clock at +0x104: hour / 6, hour, minute, seconds of
 * the day as a float at +0x110, a counter; the applied environment at +0x22D0) is drawn once a frame from the slot
 * (the game's instructions are left out here)
 * loaded (bytes M+0x24A8 / M+0x24A9) it makes five calls, each thiscall ecx = M with one argument and ret 4. What
 * each draws (harness, vita_3 at 13:55 and vita_5 at 00:00, the draws that go when the call is skipped; the census
 * entries are the device's):
 *   0x1A3C25  0x1A3150  THE SKY DOME: one DrawVerticesUP, a 216-vertex triangle strip (stride 0x18)
 *   0x1A3C30  0x1A1C50  nothing in either fixture
 *   0x1A3C38  0x1A3390  THE CLOUDS: one quad layer (DrawIndexedVerticesUP, texture 0x830D6224, 256x256; census
 *                       midnight draw 355). It also sets state other draws use: skipped, eight world draws in vita_3
 *                       (two in vita_5) keep their geometry and textures but get vertex-program variant 0x16, not 0x15
 *   0x1A3C40  0x1A1E90  the sun / moon's set-up (no draw of its own): reads DYNAMIC_SUN_ON (env +0x200),
 *                       SUN_MOON_COLOUR (+0x1C4, M+0x2494) and GLOW_COLOUR (+0x1D4, M+0x24A4)
 *   0x1A3C48  0x1A3570  THE SUN / MOON: one quad (DrawIndexedVerticesUP, quad list), texture 0x830D6244 by day
 *                       (census_burnout draw 480), 0x830D6284 at night (census_midnight draw 354)
 * The sprite's size and colour are computed at tick time, not here: the time-of-day blend (0xB75C4) writes the
 * applied environment from the keyframes and at once calls 0x1A30A0, which reads SUN_MOON_COLOUR, GLOW_COLOUR and
 * SUN_MOON_SIZE_MODIFIER (+0x1F4) from it - so a poke of those fields at the frame's start is overwritten before
 * anything reads it (poke the keyframes at M+0x154 + 0x264 k instead); DYNAMIC_SUN_ON is read here, at draw time.
 * (the game's instructions are left out here)
 * the caller uses none of the registers the callee would have left (it reloads ecx for the next call and only al
 * after the last). What the skipped call draws is not drawn that frame; nothing else changes. 1 = the lift. */
#pragma once
#include <stdint.h>

extern int dpl_sky_dome;      /* 0x1A3150 at 0x1A3C25: the sky dome */
extern int dpl_sky_a1c50;     /* 0x1A1C50 at 0x1A3C30: (draws nothing in the fixtures) */
extern int dpl_sky_clouds;    /* 0x1A3390 at 0x1A3C38: the clouds */
extern int dpl_sky_sunsetup;  /* 0x1A1E90 at 0x1A3C40: the sun / moon's set-up (debugging: 0 freezes it) */
extern int dpl_sky_sun;       /* 0x1A3570 at 0x1A3C48: the sun / moon sprite */

#define DPL_SKY_ON_DOME(c)     (dpl_sky_dome)
#define DPL_SKY_ON_A1C50(c)    (dpl_sky_a1c50)
#define DPL_SKY_ON_CLOUDS(c)   (dpl_sky_clouds)
#define DPL_SKY_ON_SUNSETUP(c) (dpl_sky_sunsetup)
#define DPL_SKY_ON_SUN(c)      (dpl_sky_sun)
