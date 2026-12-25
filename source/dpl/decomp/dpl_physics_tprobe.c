/* TRAFFIC PROBE (P2, 2026-11-09; 60 HZ GAME TICKS revision d): the device's 5 s "traffic probe" line. Read only; the port's menu calls it
 * every 5 s (dpl_menu_switch_check_5s). No switch: it changes nothing in the game.
 *
 * The traffic tick 0x53CE0 (DplPhys53CE0, src/dpl_physics_traffic.c) runs the sweep 0x4DFF0 and the spawner 0x51370 every 30 traffic
 * ticks and a release pass every 121 (revision d: 15 and 61 with tick60 on, and its three 40-tick passes at 20; tick60_traffic.py).
 * The sweep relocates, drops and releases cars, and it is the only proximity
 * promotion of on-rails traffic cars (0x4D160 -> 0x40AE0 -> VS Create). A car that is never promoted has no rigid body: the player
 * drives through it (results/passthrough_1109.txt). The two counts below are added at those two calls, in both copies of the tick (core 0's,
 * and the port's M7 AI copy, which runs it with AI ONE TICK LATE).
 *
 * Line: "traffic probe: in S s: ticks +N, sweeps +N (R a game second), spawner +N, 1 s pass +N | entities N (beyond 100 m N),
 *        nearest X m (kind K) | player car C speed V"
 *   R: 4.00 at 120 Hz, and at 60 Hz with revision d (2.00 at 60 Hz without it). The 1 s pass: about 5 in 5 s of game time at both rates
 *   (2.5 at 60 Hz without revision d).
 *   Entities: the list VS = [0x339C10] - 4 (count +0x190, slots at +0x10 of 12 bytes {entity, partner, flags}, room for 32). "Beyond 100 m":
 *   cars that stay entities far away (the 10-22 damage bug's orphans). Nearest: the closest entity car other than the player's, measured from the
 *   player ([[[[0x339BA8]+0x1C]+0x564]+0x58] +0x40), with its kind [E+0x528] (4 / 8 crashed or promoted traffic, 9 parked type). "none": no other.
 *   Speed: the player's car body ([[car+0x2C]+0xA0]) +0x90, game units a second; 0 on foot.
 * Rails (tick60 rev h, 11-11): "| rails visits +N, dead stops +S, largest drop D": the wheel's visits of rails cars (no body), counted at
 *   0x46F96 in DplPhys44930 (tick60_revh.py) at both rates; a dead stop: in at 3 m/s or more, out at 0, the stop point 8 m or more ahead;
 *   D: the largest one-visit speed drop in the window. Rev f alone (R425) at 60 Hz: far above 120 Hz; with rev h: about the same.
 *
 * NEAR TRAFFIC FULL RATE (`int dpl_tick60_near_traffic = 0;`, menu row "nearfull", default 0 = off; tick60 rev h (c)): with 60 Hz ticks
 * on, a rails car within 100 m ([a+0x1C0] < 100^2) gets rev d2's halved wheel delay, so it re-plans, brakes and steers at the 120 Hz
 * cadence (exact). Off: the far-car form (two 120 Hz sub-visits a 60 Hz visit). It adds core-0 work (those cars' visits double), so it is
 * off until it is measured. No effect at 120 Hz. Read at each visit: a toggle takes effect at each car's next visit.
 *
 * IN-VEHICLE WALK FULL RATE (`int dpl_tick60_walk_gate = 0;`, menu row "walkgate", default 0 = off; tick60 rev h (e)): with 60 Hz ticks
 * on, the agent walk 0x427F0's gate for an agent in a car (0x4283A, dpl_physics_agent.c, tick60_revh_walk.py) is two 120 Hz ticks wide
 * instead of one, so promoted civilians and patrol / responding cops walk at every 25 Hz partner step (path checks 12.5 a second, as at
 * 120 Hz) instead of on 40-60 % of them. It adds core-0 work (+10-15 walks a game second per such agent), so it is off until it is
 * measured. No effect at 120 Hz. Read at each walk.
 *
 * NEAR CARS WALK FULL RATE (`int dpl_tick60_walk_near = 1;`, menu row "walknear", DEFAULT 1 = on; tick60 rev k, tick60_revk_walk.py):
 * rev h (e)'s doubled walk window for the in-vehicle agents whose car body is within 30 m of the player only (dpl_t60k_near below; not
 * the agent's [a+0x1C0], which is often stale). At 60 Hz a stopped or creeping car near the player otherwise rocks on its springs (its drive target holds 0.2 s
 * and jumps: M7's WOBBLE_1112.txt); doubling a car's own walk cures it exactly. Exact per walker (a near one runs rev h (e)'s walk,
 * any other the lift's); the extra work is ~15 walks a game second per near in-vehicle car only. walkgate (every car) still wins.
 * dpl_t60k_walks counts the walks it adds (the probe line's "walk near +N"). No effect at 120 Hz. Read at each walk.
 * Every read goes through x_guest_read; on the device every page-table entry is valid (unmapped pages point at the trash page), so a stale
 * pointer cannot fault, as with dpl_tick60_probe. No line outside a level (no entity list or no player). */
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"

uint32_t dpl_traffic_sweeps, dpl_traffic_spawns, dpl_traffic_passes;   /* added by DplPhys53CE0 at 0x4DFF0 / 0x51370 / the 1 s pass (tick60_traffic.py) */
static uint32_t tp_r32(uint32_t a) { uint32_t v = 0u; x_guest_read(&v, a, 4); return v; }
static float tp_rf(uint32_t a) { const uint32_t v = tp_r32(a); float f; memcpy(&f, &v, 4); return f; }
int dpl_tick60_near_traffic = 0;   /* NEAR TRAFFIC FULL RATE (above): 0 off (the default), 1 on */
int dpl_tick60_walk_gate = 0;      /* IN-VEHICLE WALK FULL RATE (above): 0 off (the default), 1 on */
int dpl_tick60_walk_near = 1;      /* NEAR CARS WALK FULL RATE (above, tick60 rev k): 1 on (the default), 0 off */
uint32_t dpl_t60k_walks;           /* (walks the near rule adds: tick60_revk_walk.py; a plain counter, a diagnostic) */
/* rev k's predicate, called at the walk gate 0x42836 for an in-vehicle walker W (both agent copies): its car body within 30 m of the
 * player. [W] = the rails agent, [a+8] = the car, [[car+0x2C]+0xA0] = its body (position +0x40); the player's character as the probe
 * line finds it. Every read is x_guest_read; any link 0 = not near. */
int dpl_t60k_near(uint32_t walk)
{
    const uint32_t a = tp_r32(walk), car = a ? tp_r32(a + 8u) : 0u, part = car ? tp_r32(car + 0x2Cu) : 0u, b = part ? tp_r32(part + 0xA0u) : 0u;
    if (!b) return 0;
    const uint32_t pm = tp_r32(0x00339BA8u), ac = pm ? tp_r32(pm + 0x1Cu) : 0u, h = ac ? tp_r32(ac + 0x564u) : 0u, ch = h ? tp_r32(h + 0x58u) : 0u;
    if (!ch) return 0;
    const float dx = tp_rf(b + 0x40u) - tp_rf(ch + 0x40u), dy = tp_rf(b + 0x44u) - tp_rf(ch + 0x44u), dz = tp_rf(b + 0x48u) - tp_rf(ch + 0x48u);
    return dx * dx + dy * dy + dz * dz < 900.0f;   /* (NaN: not near) */
}
uint32_t dpl_traffic_rails_visits, dpl_traffic_rails_stops, dpl_traffic_rails_drop;   /* (added by DplPhys44930 at 0x46F96, tick60_revh.py; _drop: float bits) */
#if defined(XH_HARNESS)
int dpl_t60h_test_f = 0;   /* (tests only: 1 = rev f's x 2 for rails cars instead of rev h's sub-visits) */
#endif
/* tick60 rev h: the share r of a rails car's travel that its gap lost over the car's previous visit (host only; called from DplPhys44930's
 * 0x46F96 block in both copies, tick60 on): r = (gap before - gap now) / (v_in x the visit's time), clamped to [0, 1].
 * - A fixed point (a light, a stopped car): the gap fell by the distance moved, r 1; it fell by more (a new, nearer stop point: a light
 *   turned red): 1.
 * - A point that moves with the car (its path end, a lane point, a leader the game reports no speed for): the gap stayed, r 0 (cop425's
 *   2.801 m, light426's 18.17 m, missedhit's 0.75 m at every 120 Hz visit, while the car speeds up or slows).
 * - No history (the car's first such visit, or this visit not N ticks after the last), or the car moved under 2 cm: 0, the gap kept.
 * The second 120 Hz sub-visit then sees gap - r x v1 x its time. Table: 512 agents, 8 probes, the oldest overwritten. */
float dpl_t60h_gap_share(uint32_t a, uint32_t tick, uint32_t n, float gap, float span, float vin)
{
    static struct { uint32_t a, tick, n; float gap, span; } h[512];
    const unsigned i0 = (a >> 4) & 511u;
    unsigned i = i0, k = 0;
    while (k < 8u && h[i].a && h[i].a != a) { i = (i + 1u) & 511u; ++k; }
    if (k == 8u) i = i0;
    float r = 0.0f;
    if (h[i].a == a && h[i].span > 0.0f && tick - h[i].tick + 2u <= h[i].n + 4u && tick - h[i].tick + 2u >= h[i].n) {
        const float moved = vin * h[i].span;
        if (moved >= 0.02f) { r = (h[i].gap - gap) / moved; r = r < 0.0f ? 0.0f : r > 1.0f ? 1.0f : r; }
    }
    h[i].a = a; h[i].tick = tick; h[i].n = n; h[i].gap = gap; h[i].span = span;
    return r;
}
/* tick60 rev h (b): a just-promoted car's first in-vehicle wheel visit at the 120 Hz time (called by DplPhys4DFF0 right after 0x4D160, in
 * both copies, tick60 on; tick60_revh_promote.py). V = the call's ecx ([ebp-4Ch]; the wheel T = [V+5Ch]), A = its pushed esi, the agent
 * ([A] its vtable, [A+8] the new car). The agent's wheel node (the ring entry with [node+8] = A) waits at its old rails slot: its remaining
 * ticks are halved (at least 1: the next tick), the same game time as at 120 Hz, so its first brake decision comes no later than there. The
 * ring: [T+E014h + 4 s] for 1920 slots (16 a tick), cursor [T+FE14h], empty = T+E00Ch (0x44930). Nothing if the promotion failed ([A+8] 0),
 * the node is not in the ring, or no free slot is within 16 of the target. dpl_traffic_promote_moves counts the moves. */
uint32_t dpl_traffic_promote_moves;
#if defined(XH_HARNESS)
int dpl_t60h_test_nob = 0;   /* (tests only: 1 = no move, R426's form) */
#endif
static void tp_w32(uint32_t a, uint32_t v) { x_guest_write(a, &v, 4); }
void dpl_t60h_promoted(uint32_t V, uint32_t A)
{
#if defined(XH_HARNESS)
    if (dpl_t60h_test_nob) return;
#endif
    if (!V || !A || !tp_r32(A + 8u)) return;
    const uint32_t T = tp_r32(V + 0x5Cu);
    if (!T) return;
    const uint32_t sent = T + 0xE00Cu, cur = tp_r32(T + 0xFE14u);
    if (cur >= 0x780u) return;
    uint32_t j, node = 0u;
    for (j = 0; j < 0x780u; ++j) {
        node = tp_r32(T + 0xE014u + 4u * j);
        if (node && node != sent && tp_r32(node + 8u) == A) break;
    }
    if (j == 0x780u) return;
    const uint32_t rt = ((j + 0x780u - cur) % 0x780u) >> 4;
    uint32_t nt = (rt + 1u) >> 1;
    if (nt < 1u) nt = 1u;
    if (nt >= rt) return;
    uint32_t t = (cur + nt * 16u + (j & 15u)) % 0x780u;
    for (unsigned k = 0; k < 16u; ++k, t = (t + 1u) % 0x780u)
        if (tp_r32(T + 0xE014u + 4u * t) == sent) {
            tp_w32(T + 0xE014u + 4u * t, node); tp_w32(T + 0xE014u + 4u * j, sent);
            ++dpl_traffic_promote_moves;
            return;
        }
}


int dpl_traffic_probe(char *out, unsigned cap, uint64_t now_us)
{
    static uint64_t t0; static uint32_t sw0, sp0, ps0, tk0, rv0, rs0, pm0, wk0; static int have;
    if (!out || cap < 64u) return 0;
    const uint32_t vsp = tp_r32(0x00339C10u);
    const uint32_t pm = tp_r32(0x00339BA8u), ac = pm ? tp_r32(pm + 0x1Cu) : 0u, h = ac ? tp_r32(ac + 0x564u) : 0u, ch = h ? tp_r32(h + 0x58u) : 0u;
    if (!vsp || !ch) { have = 0; return 0; }
    const uint32_t car = tp_r32(ch + 0x688u);
    const uint32_t tp = tp_r32(0x0033999Cu), ticks = tp ? tp_r32(tp + 4u) : 0u;
    const float dt = tp_rf(0x002E88A0u);
    const uint32_t sw = dpl_traffic_sweeps, sp = dpl_traffic_spawns, ps = dpl_traffic_passes;
    const uint32_t vs = vsp - 4u, n = tp_r32(vs + 0x190u);
    const double px = tp_rf(ch + 0x40u), py = tp_rf(ch + 0x44u), pz = tp_rf(ch + 0x48u);
    unsigned far = 0u, kind = 0u;
    double best = -1.0;
    for (uint32_t k = 0; k < n && k < 32u; ++k) {
        const uint32_t e = tp_r32(vs + 0x10u + 12u * k);
        if (!e || e == car) continue;
        const uint32_t part = tp_r32(e + 0x2Cu), b = part ? tp_r32(part + 0xA0u) : 0u;
        if (!b) continue;
        const double dx = tp_rf(b + 0x40u) - px, dy = tp_rf(b + 0x44u) - py, dz = tp_rf(b + 0x48u) - pz;
        const double d = sqrt(dx * dx + dy * dy + dz * dz);
        if (d > 100.0) ++far;
        if (best < 0.0 || d < best) { best = d; kind = tp_r32(e + 0x528u); }
    }
    double speed = 0.0;
    if (car) {
        const uint32_t part = tp_r32(car + 0x2Cu), b = part ? tp_r32(part + 0xA0u) : 0u;
        if (b) { const double vx = tp_rf(b + 0x90u), vy = tp_rf(b + 0x94u), vz = tp_rf(b + 0x98u); speed = sqrt(vx * vx + vy * vy + vz * vz); }
    }
    const double s = have ? (double)(now_us - t0) * 1e-6 : 0.0;
    const uint32_t dtk = have ? ticks - tk0 : 0u, dsw = have ? sw - sw0 : 0u, dsp = have ? sp - sp0 : 0u, dps = have ? ps - ps0 : 0u;
    const double gs = (double)dtk * (double)dt;
    char nb[48];
    if (best >= 0.0) snprintf(nb, sizeof nb, "%.1f m (kind %u)", best, kind); else snprintf(nb, sizeof nb, "none");
    const uint32_t rv = dpl_traffic_rails_visits, rs = dpl_traffic_rails_stops, rdb = dpl_traffic_rails_drop;
    float rd; memcpy(&rd, &rdb, 4);
    dpl_traffic_rails_drop = 0u;   /* (the window's largest drop: a benign race with the tick, a diagnostic) */
    const uint32_t pmv = dpl_traffic_promote_moves;
    const uint32_t wk = dpl_t60k_walks;   /* rev k */
    const int r = snprintf(out, cap, "traffic probe: in %.2f s: ticks +%u, sweeps +%u (%.2f a game second), spawner +%u, 1 s pass +%u | entities %u (beyond 100 m %u), nearest %s | player car %08X speed %.1f | rails visits +%u, dead stops +%u, largest drop %.1f, promotions moved +%u%s%s, walk near +%u",
                           s, dtk, dsw, gs > 0.0 ? (double)dsw / gs : 0.0, dsp, dps, n, far, nb, car, speed, have ? rv - rv0 : 0u, have ? rs - rs0 : 0u,
                           (double)rd, have ? pmv - pm0 : 0u, dpl_tick60_near_traffic ? " (near full rate)" : "", dpl_tick60_walk_gate ? " (walk full rate)" : "",
                           have ? wk - wk0 : 0u);
    t0 = now_us; sw0 = sw; sp0 = sp; ps0 = ps; tk0 = ticks; rv0 = rv; rs0 = rs; pm0 = pmv; wk0 = wk; have = 1;
    return r > 0 ? r : 0;
}
