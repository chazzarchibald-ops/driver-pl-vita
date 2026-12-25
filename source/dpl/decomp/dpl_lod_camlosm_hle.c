/* dpl_lod_camlosm_hle.c - LINE OF SIGHT EVERY N (material, 2026-11-05; menu row "camlosn": OFF, 2, 3, LAST; default off). NOT EXACT when on.
 *
 * The row DplCamLosBDAE0 (0x1BDAE0, dpl_lod_camlos_hle.c) is the camera's line-of-sight probe. A call does two things:
 *   the walk, 0x1BD5B0: 62-68 % of its time on the host. The game walks when [this+0x84] > 0 (for 120 ticks after a hit, every call) or when
 *     [this+0x80] counts down to 0 (reloaded to 4 after a walk, so every 4th call in the clear).
 *   the tail: this+0 = the look-at at this+0x40; this+0x70 = the hit, or the position row of arg1 if the walk did not hit or did not run; a new look-at at
 *     this+0x40; then *arg5 = the distance from this+0x70 to start = row3 - row2 * arg2.
 * At the one call this file touches (return address 0x1C0999, in 0x1BFDF0) arg6 and arg7 are 0 and the caller ignores al. The caller then calls the same
 * object's 0x1BD840 and, in some modes, 0x1BD9B0, which read and rewrite this+0, this+0x40 and this+0x70.
 *
 * On a skipped tick the row does not run. This file does the cheap part of the tail from this tick's arg1 and arg2: this+0, this+0x70 unless the last real
 * call hit, and *arg5, to the stored hit if the last real call hit, else to this tick's position. It leaves out the walk, the look-at and the small lift of
 * this+0x74 the tail makes when the target is almost at the start. So in the clear a skipped tick answers as a real call without a walk would. The only
 * staleness is a new wall seen late, or a wall that has gone, by at most the time to the next real call.
 *
 *   value 2, 3 (every Nth tick): a real call every N ticks; a walk at most every 4 x N ticks in the clear.
 *   LAST: a real call when a draw is near: render timer's due < the tick timer's period (read from its +0x18, so 60 Hz ticks work). That can fire on
 *     two ticks in a row and does not miss. A walk at most every 4 ticks. Paused or missing timers: every tick is real. Never more than 11 ticks apart.
 *   Inside the 120 ticks after a hit every real call walks, as in the game; [this+0x84] is taken down by the ticks skipped, so that stays 1 s.
 *
 * Any doubt runs the real call and forgets: another object or arg3 (a camera mode change), a tick not following the last (a load, or the first
 * call), a position more than 25 units from the last real call's or a heading over 60 degrees off or a distance over 2 units off (teleport, spawn,
 * mode change), a part's context. Other callers of 0x1BDAE0 are never skipped: only this site was tested. Nothing is held across the switch: value
 */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_camlos_every = 0;                 /* menu "camlosn": 0 off (default), 2, 3 every Nth tick, 4 LAST */
uint32_t dpl_camlos_every_real, dpl_camlos_every_skip, dpl_camlos_every_walks, dpl_camlos_every_other, dpl_camlos_every_part;   /* for the 5 s line */
uint32_t dpl_camlos_every_drop[4];        /* real calls forced: 0 a tick gap, 1 another object or arg3, 2 moved, 3 the age cap */

enum { EVERY_SITE = 0x001C0999u, EVERY_MAXAGE = 11u, RENDER_FIRE = 0x001E5310u, CLOCK_FIRE = 0x001B01B0u, TICK_FIRE = 0x000A4780u };
static struct {
    uint32_t valid, obj, arg3, tick, age, since_walk, hit, fresh, rows[2][3], dist;
} g_e;

static inline float e_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t e_u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* is a draw near? Form (b): the render timer's due is under one tick period. Up to two ticks a frame answer yes; none that matters answers no. */
static int e_draw_near(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t head = X_M32(0x00339940u);
    if (!head) return 1;
    uint32_t rt = 0u; int clock_first = 0;
    for (uint32_t n = X_M32(head), k = 0u; n && n != head && k < 64u; n = X_M32(n), ++k) {
        const uint32_t f = X_M32(X_M32(n - 4u) + 4u);
        if (f == RENDER_FIRE) { rt = n - 4u; break; }
        if (f == CLOCK_FIRE) clock_first = 1;
    }
    if (!rt || X_M8(rt + 0x20u)) return 1;
    const uint32_t mgr = X_M32(0x00339B54u);
    const uint32_t ih = mgr ? X_M32(mgr + 0x158u) : 0u;
    if (!ih) return 1;
    uint32_t it = 0u;
    for (uint32_t n = X_M32(ih), k = 0u; n && n != ih && k < 64u; n = X_M32(n), ++k)
        if (X_M32(X_M32(n - 4u) + 4u) == TICK_FIRE) { it = n - 4u; break; }
    if (!it) return 1;
    const int64_t per = (int64_t)(((uint64_t)X_M32(it + 0x1Cu) << 32) | X_M32(it + 0x18u));
    const int64_t due = (int64_t)(((uint64_t)X_M32(rt + 0x14u) << 32) | X_M32(rt + 0x10u));
    if (per <= 0) return 1;
    /* The scheduler takes the step off each timer in list order. With the render timer first, as on the host, its due is already past this step. With
     * the game clock first it is not, and a step is under one period, so allow one more. */
    return due < (clock_first ? 2 * per : per);
}

static void e_forget(void) { g_e.valid = 0u; }
void dpl_caml_every_reset(void) { e_forget(); }   /* the unit test */

/* the row's first line while the switch is on (its --prologue). 1: answered, the row returns. 0: run the real call. */
int dpl_caml_every_gate(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t e = c->r[4], obj = c->r[1];
    if (c->par) { ++dpl_camlos_every_part; return 0; }
    if (X_M32(e) != EVERY_SITE || X_M32(e + 0x18u) || X_M32(e + 0x1Cu)) { ++dpl_camlos_every_other; return 0; }
    const int v = dpl_camlos_every;
    const uint32_t m = X_M32(e + 4u), arg3 = X_M32(e + 0xCu), arg5 = X_M32(e + 0x14u), bits2 = X_M32(e + 8u);
    const uint32_t tp = X_M32(0x0033999Cu), tick = tp ? X_M32(tp + 4u) : 0u;
    const float d = e_f(bits2);
    const float r3[4] = { e_f(X_M32(m + 0x30u)), e_f(X_M32(m + 0x34u)), e_f(X_M32(m + 0x38u)), e_f(X_M32(m + 0x3Cu)) };
    const float r2[4] = { e_f(X_M32(m + 0x20u)), e_f(X_M32(m + 0x24u)), e_f(X_M32(m + 0x28u)), e_f(X_M32(m + 0x2Cu)) };
    int skip = 0;
    if (g_e.valid && g_e.fresh) {
        /* what the last real call did, as it left it: a hit sets [+0x84] to 120 and nothing touches it until the next call; only a walk reloads [+0x80] to 4 */
        g_e.fresh = 0u;
        g_e.hit = X_M32(g_e.obj + 0x84u) == 0x78u;
        if (X_M32(g_e.obj + 0x80u) == 4u) { g_e.since_walk = 0u; ++dpl_camlos_every_walks; }
    }
    if (g_e.valid) {
        if (tick != g_e.tick + 1u) { ++dpl_camlos_every_drop[0]; e_forget(); }
        else if (obj != g_e.obj || arg3 != g_e.arg3) { ++dpl_camlos_every_drop[1]; e_forget(); }
    }
    if (g_e.valid) {
        const float dx = r3[0] - e_f(g_e.rows[0][0]), dy = r3[1] - e_f(g_e.rows[0][1]), dz = r3[2] - e_f(g_e.rows[0][2]);
        const float dot = r2[0] * e_f(g_e.rows[1][0]) + r2[1] * e_f(g_e.rows[1][1]) + r2[2] * e_f(g_e.rows[1][2]);
        const float dd = d - e_f(g_e.dist);
        if (dx * dx + dy * dy + dz * dz > 625.0f || dot < 0.5f || dd > 2.0f || dd < -2.0f) { ++dpl_camlos_every_drop[2]; e_forget(); }
        else if (g_e.age + 1u > EVERY_MAXAGE) ++dpl_camlos_every_drop[3];
        else if (v == 2 || v == 3) skip = g_e.age + 1u < (uint32_t)v;
        else if (v == 4) skip = !e_draw_near(c);
    }
    if (skip) {
        /* the tail without its matrix: start = row3 - row2 * d; the distance to the stored hit or to this tick's position */
        const float t[4] = { g_e.hit ? e_f(X_M32(obj + 0x70u)) : r3[0], g_e.hit ? e_f(X_M32(obj + 0x74u)) : r3[1],
                             g_e.hit ? e_f(X_M32(obj + 0x78u)) : r3[2], g_e.hit ? e_f(X_M32(obj + 0x7Cu)) : r3[3] };
        double s = 0.0;
        for (unsigned i = 0u; i < 4u; ++i) { const float a = r2[i] * d, st = r3[i] - a, w = t[i] - st; s += (double)w * (double)w; }
        if (arg5) X_W32(arg5) = e_u((float)sqrt(s));
        /* the cheap part of the tail, which 0x1BD840 and 0x1BD9B0 read right after: the matrix's copy, and the target. The look-at at this+0x40 stays. */
        for (unsigned i = 0u; i < 16u; ++i) X_W32(obj + 4u * i) = X_M32(obj + 0x40u + 4u * i);
        if (!g_e.hit) for (unsigned i = 0u; i < 4u; ++i) X_W32(obj + 0x70u + 4u * i) = e_u(r3[i]);
        c->r[0] = (c->r[0] & ~0xFFu) | (g_e.hit ? 1u : 0u);
        c->r[4] = e + 0x20u;              /* ret 1Ch */
        g_e.tick = tick; ++g_e.age; ++dpl_camlos_every_skip;
        return 1;
    }
    /* a real call: the ticks it missed come off the countdown; the walk is due by ticks, not by real calls */
    const uint32_t owed = g_e.valid ? g_e.age : 0u;
    if (owed) {
        const int32_t h = (int32_t)X_M32(obj + 0x84u);
        X_W32(obj + 0x84u) = (uint32_t)(h > (int32_t)owed ? h - (int32_t)owed : 0);
    }
    const uint32_t since = (g_e.valid ? g_e.since_walk : 0xFFFFu) + owed + 1u;
    const uint32_t every = v == 2 ? 8u : v == 3 ? 12u : 4u;
    if (X_M32(obj + 0x84u) == 0u || (int32_t)X_M32(obj + 0x84u) == 1) X_W32(obj + 0x80u) = since >= every ? 1u : 2u;
    g_e.since_walk = since; g_e.obj = obj; g_e.arg3 = arg3; g_e.tick = tick; g_e.age = 0u; g_e.valid = 1u;
    g_e.rows[0][0] = e_u(r3[0]); g_e.rows[0][1] = e_u(r3[1]); g_e.rows[0][2] = e_u(r3[2]);
    g_e.rows[1][0] = e_u(r2[0]); g_e.rows[1][1] = e_u(r2[1]); g_e.rows[1][2] = e_u(r2[2]);
    g_e.dist = bits2;
    g_e.fresh = 1u;
    ++dpl_camlos_every_real;
    return 0;
}
