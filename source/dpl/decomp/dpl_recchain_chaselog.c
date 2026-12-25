/* CHASE LOG (recchain 2026-12-24, RC-30 A, ADD96 BA439): READ ONLY. One line a game second for each driver of the chase manager that is not a cop,
 * to see on the Vita where a mission's chased car is slow at 60 HZ. Nothing of the game is written.
 *
 * dpl_chaselog_frame(): once a frame from dpl_menu_frame_start (game thread, after the frame's ticks). It reads the manager M = [0x3399B0]
 * (0x5C7A0's this), active while byte [M+3CEh] is set, and its driver groups 1 and 2 (M+4 + 140h * k: list head +60h, sentinel +5Ch, node: next +4,
 * driver +0Ch); group 0 is the cops', counted only. That group 2 is the mission's chased car is known from one snapshot: hence the group in the line.
 *   driver D: record [D]; +8 = 1 / the speed asked for; +9Ch its target; +81DCh the bend of the route ahead; +8200h the speed of the point it aims at;
 *             the route searches pending: byte +2DCCh (0x661C0's) and byte +1EB1h (0x64CF0's)
 *   record:   the driver's character [rec], place +40h; +0Ch mode; +24h own top speed
 *   the player's character: [[[[0x339BA8]+1Ch]+564h]+58h], place +40h
 * Speeds in the line: the way gone, added up frame by frame, over the game time (ticks / 60 or 120).
 * Every address is checked against the page table before the read; a link that is empty gives no line. Lines are kept and written together, five
 * game seconds' worth or when the chase ends.
 * `int dpl_chaselog = 1;` (menu CHASE LOG, key chaselog, default 1 = this initializer). 0: one load a frame. */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"

void xk_os_log(const char *fmt, ...) __attribute__((weak));
/* the arena's trash page: what an unmapped guest page translates to. xv_trash_off names it only in the harness and the checked builds; the Vita's
 * build has these three (xk_mem.c), as dpl_tick2w_port.c's trash_off(). Strong references: a missing one stops the link, it never reads as 0. */
#if defined(XH_HARNESS)
extern uint32_t xv_trash_off;
static uint32_t trash_off(void) { return xv_trash_off; }
#else
uint32_t xk_mem_image_arena_offset(void);
uint32_t xk_mem_image_lo(void);
uint32_t xk_mem_image_hi(void);
static uint32_t trash_off(void) { return xk_mem_image_arena_offset() + (xk_mem_image_hi() - xk_mem_image_lo()); }
#endif
extern int dpl_tick60;                  /* 60 HZ GAME TICKS at the last boot (dpl_tick60_hle.c) */
int dpl_chaselog = 1;
void dpl_chaselog_frame(void);

#define CARS 4u
#define KEEP 24u
typedef struct { uint32_t d, seen; float x, z, way; uint32_t frames, pend; } car_t;
typedef struct { uint32_t t, group, mode, target, frames, pend, cops, d; float x, y, z, v, top, aim, ask, bend, px, pz, pv, away; } line_t;
static car_t g_car[CARS];
static line_t g_line[KEEP];
static uint32_t g_n, g_t0, g_on;
static float g_px, g_pz, g_pway;

static uint32_t g_trash;     /* trash_off(), read once a call of dpl_chaselog_frame */
/* a guest word, 0 and *bad = 1 where nothing is mapped */
static uint32_t rd(uint32_t a, int *bad)
{
    if (a < 0x10000u || a >= 0x84000000u || (a & 3u) || g_xpt[a >> 12] == g_trash) { *bad = 1; return 0u; }
    uint32_t v; memcpy(&v, g_xram + g_xpt[a >> 12] + (a & 0xFFFu), 4); return v;
}
static float rf(uint32_t a, int *bad) { const uint32_t v = rd(a, bad); float f; memcpy(&f, &v, 4); return f; }
static uint32_t rb(uint32_t a, int *bad) { return rd(a & ~3u, bad) >> ((a & 3u) * 8u) & 255u; }

static void flush(void)
{
    for (uint32_t i = 0; i < g_n; ++i) {
        const line_t *l = &g_line[i];
        if (xk_os_log)
            xk_os_log("[chaselog] %u s group %u driver %08X at %.0f %.0f %.0f: %.1f a second (own top %.1f, route %.1f, asked %.1f), mode %u, target %d, bend %.2f, "
                      "route search pending %u of %u frames; you at %.0f %.0f: %.1f a second, %.1f away; cops %u; 60 HZ %d\n",
                      (unsigned)l->t, (unsigned)l->group, (unsigned)l->d, (double)l->x, (double)l->y, (double)l->z, (double)l->v, (double)l->top, (double)l->aim,
                      (double)l->ask, (unsigned)l->mode, l->target != 0u, (double)l->bend, (unsigned)l->pend, (unsigned)l->frames, (double)l->px, (double)l->pz,
                      (double)l->pv, (double)l->away, (unsigned)l->cops, dpl_tick60);
    }
    g_n = 0;
}
static void stop(void)
{
    if (g_n) flush();
    if (g_on) { memset(g_car, 0, sizeof g_car); g_on = 0; }
}
static float step(float x, float z, float ox, float oz)
{
    const float w = sqrtf((x - ox) * (x - ox) + (z - oz) * (z - oz));
    return w < 60.0f ? w : 0.0f;                 /* a jump (put somewhere else) is not driving */
}
void dpl_chaselog_frame(void)
{
    if (!dpl_chaselog) { if (g_on || g_n) stop(); return; }
    int bad = 0;
    g_trash = trash_off();
    const uint32_t m = rd(0x3399B0u, &bad), clock = rd(0x33999Cu, &bad);
    if (bad || !rb(m + 0x3CEu, &bad) || bad) { stop(); return; }
    const uint32_t t = rd(clock + 4u, &bad);
    const uint32_t pc = rd(rd(rd(rd(0x339BA8u, &bad) + 0x1Cu, &bad) + 0x564u, &bad) + 0x58u, &bad);
    const float px = rf(pc + 0x40u, &bad), pz = rf(pc + 0x48u, &bad);
    if (bad) { stop(); return; }
    const uint32_t rate = dpl_tick60 ? 60u : 120u;
    const int first = !g_on || t < g_t0 || t - g_t0 > 20u * rate;      /* the chase began, or the clock jumped (a load) */
    if (first) { stop(); g_on = 1; g_t0 = t; g_pway = 0.0f; } else g_pway += step(px, pz, g_px, g_pz);
    g_px = px; g_pz = pz;
    const int due = !first && t - g_t0 >= rate;
    const float sec = (float)(t - g_t0) / (float)rate;
    uint32_t cops = 0;
    for (uint32_t x = rd(m + 4u + 0x60u, &bad); !bad && x != m + 4u + 0x5Cu && cops < 32u; x = rd(x + 4u, &bad)) ++cops;
    for (uint32_t i = 0; i < CARS; ++i) g_car[i].seen = 0;
    for (uint32_t k = 1; k < 3u; ++k) {
        const uint32_t gr = m + 4u + 0x140u * k; int lost = 0; uint32_t n = 0;
        for (uint32_t x = rd(gr + 0x60u, &lost); !lost && x != gr + 0x5Cu && n < 16u; x = rd(x + 4u, &lost), ++n) {
            int no = 0;
            const uint32_t d = rd(x + 0xCu, &no), rec = rd(d, &no), ch = rd(rec, &no);
            const float cx = rf(ch + 0x40u, &no), cz = rf(ch + 0x48u, &no);
            const uint32_t pend = rb(d + 0x2DCCu, &no) | rb(d + 0x1EB1u, &no);
            if (no) continue;
            car_t *c = NULL, *spare = NULL;
            for (uint32_t i = 0; i < CARS; ++i) { if (g_car[i].d == d) c = &g_car[i]; else if (!g_car[i].d && !spare) spare = &g_car[i]; }
            if (!c) { if (!spare) continue; c = spare; memset(c, 0, sizeof *c); c->d = d; } else c->way += step(cx, cz, c->x, c->z);
            c->x = cx; c->z = cz; c->seen = 1; ++c->frames; c->pend += pend != 0u;
            if (!due) continue;
            line_t l; memset(&l, 0, sizeof l);
            const float inv = rf(d + 8u, &no);
            l.t = t / rate; l.group = k; l.d = d; l.x = cx; l.y = rf(ch + 0x44u, &no); l.z = cz; l.v = c->way / sec; l.top = rf(rec + 0x24u, &no);
            l.aim = rf(d + 0x8200u, &no); l.ask = inv > 0.0001f ? 1.0f / inv : 0.0f; l.bend = rf(d + 0x81DCu, &no); l.mode = rd(rec + 0xCu, &no);
            l.target = rd(d + 0x9Cu, &no); l.frames = c->frames; l.pend = c->pend; l.cops = cops; l.px = px; l.pz = pz; l.pv = g_pway / sec;
            l.away = sqrtf((cx - px) * (cx - px) + (cz - pz) * (cz - pz));
            if (!no && g_n < KEEP) g_line[g_n++] = l;
            c->way = 0.0f; c->frames = 0; c->pend = 0;
        }
    }
    for (uint32_t i = 0; i < CARS; ++i) if (!g_car[i].seen) g_car[i].d = 0;       /* its driver left the list */
    if (due) {
        static uint32_t secs;
        g_t0 = t; g_pway = 0.0f;
        if (++secs >= 5u || g_n + CARS > KEEP) { secs = 0; flush(); }
    }
}
