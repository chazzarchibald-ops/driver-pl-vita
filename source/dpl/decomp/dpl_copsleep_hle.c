/* dpl_material_copsleep_hle.c - FAR COPS SLEEP (material, 2026-11-05; menu row "copsleep": OFF / ON, default off). NOT EXACT when on.
 *
 * The police units (results/police_screen_1105.txt): the manager M = [0x3399B4] keeps 1-3 of them (target [M+0x1190]) out to 430 units from the
 * player, at any density. Each runs, every tick: its car's whole update (row DplEntityUpdate 0x222B90 with its physics partner), its agent
 * (walk 0x427F0, re-plan 0x44930), and its crew peds' tick (slot 25, 0x7BD50 on 0x3220D0 -> 0x7E5F0). Far away that is about 2.5-3 ms a frame
 * a unit on the device's scale.
 *
 * Asleep, a unit's car update and its crew's tick run only on the last tick before a draw (the render timer's due is under one tick period,
 * as LINE OF SIGHT EVERY N's LAST), and at least every 12th tick. Everything else about it runs as before: its agent and plan every tick, the
 * manager's perception, pick and keep rules every tick. So it keeps driving its plan; its body catches up at each real update, before every draw.
 *
 * A unit sleeps only while all of these hold, checked once a tick:
 *   - it is side 0's, patrolling ([rec+0xC] = 1: cleared by 0x6ED30 / 0x70200 when a crew is given a chase) and not held ([rec+0xD] = 0);
 *   - its crews are in state 0 or 1 ([crew+4]);
 *   - no player record shows felony (+0x18, +0x1C), detection (+0x20) or a seen flag (+0x2F..+0x32), either side (+0x28 apart);
 *   - C = [0x3399B0] holds no chaser beyond M's own units (C+0x5C + 0x19C + 0x2DC = M's live count [M+0xF3C]) and M's spawning is not
 *     switched off by a script ([M+0x1DBA] = 0);
 *   - it is more than 210 units from the camera (2D), and once asleep it wakes inside 190;
 *   - it is not in front of the camera: inside 60 degrees of its forward (2D) wakes it at any distance.
 * Any doubt wakes: a missing object, a part's context, a tick gap, more than 8 units.
 * The crew tick (slot 25) is skipped only when every crew in its list is a crew of a unit skipped this tick, and its two other lists are empty.
 * Script-placed units are not told apart: an asleep unit still gets a real update before every draw, its agent and the manager run every
 * tick, and the moment a script or the manager gives it a chase it loses its patrol flag and wakes. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_cops_sleep = 0;                   /* menu "copsleep": 0 off (default), 1 on */
/* for the 5 s line (the menu reads and keeps its own previous values; dpl_copsl_longest it zeroes after printing) */
uint32_t dpl_copsl_asleep, dpl_copsl_awake;          /* unit-ticks asleep / awake */
uint32_t dpl_copsl_car_skips, dpl_copsl_crew_skips;   /* car updates and crew ticks not run */
uint32_t dpl_copsl_real;                              /* real updates of asleep units (draw tick or the 12-tick cap) */
uint32_t dpl_copsl_sleeps;                            /* awake -> asleep */
uint32_t dpl_copsl_wakes[7];                          /* asleep -> awake, by reason: near, view, alert, assigned, crew, script, other */
uint32_t dpl_copsl_longest;                           /* the longest run of asleep ticks of any unit */
uint32_t dpl_copsl_seen;                              /* asleep units found in view (woken at once) */

enum { CS_MAX = 8, CS_CAP = 12u, CS_RENDER_FIRE = 0x001E5310u, CS_CLOCK_FIRE = 0x001B01B0u, CS_TICK_FIRE = 0x000A4780u };
enum { W_NEAR, W_VIEW, W_ALERT, W_ASSIGNED, W_CREW, W_SCRIPT, W_OTHER };
#define CS_SLEEP_R 210.0f
#define CS_WAKE_R 190.0f
#define CS_VIEW_COS 0.5f

static float g_sleep_r = CS_SLEEP_R, g_wake_r = CS_WAKE_R;
static struct { uint32_t A, rec, asleep, age, since, skip; } g_u[CS_MAX];
static int g_nu;
static uint32_t g_tick, g_tick_valid;

static inline float cs_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* is a draw near? (LINE OF SIGHT EVERY N's form b): the render timer's due is under one tick period. Missing or paused timers: yes. */
static int cs_draw_near(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t head = X_M32(0x00339940u);
    if (!head) return 1;
    uint32_t rt = 0u; int clock_first = 0;
    for (uint32_t n = X_M32(head), k = 0u; n && n != head && k < 64u; n = X_M32(n), ++k) {
        const uint32_t f = X_M32(X_M32(n - 4u) + 4u);
        if (f == CS_RENDER_FIRE) { rt = n - 4u; break; }
        if (f == CS_CLOCK_FIRE) clock_first = 1;
    }
    if (!rt || X_M8(rt + 0x20u)) return 1;
    const uint32_t mgr = X_M32(0x00339B54u);
    const uint32_t ih = mgr ? X_M32(mgr + 0x158u) : 0u;
    if (!ih) return 1;
    uint32_t it = 0u;
    for (uint32_t n = X_M32(ih), k = 0u; n && n != ih && k < 64u; n = X_M32(n), ++k)
        if (X_M32(X_M32(n - 4u) + 4u) == CS_TICK_FIRE) { it = n - 4u; break; }
    if (!it) return 1;
    const int64_t per = (int64_t)(((uint64_t)X_M32(it + 0x1Cu) << 32) | X_M32(it + 0x18u));
    const int64_t due = (int64_t)(((uint64_t)X_M32(rt + 0x14u) << 32) | X_M32(rt + 0x10u));
    if (per <= 0) return 1;
    return due < (clock_first ? 2 * per : per);
}

static void cs_wake_all(int why)
{
    for (int i = 0; i < g_nu; ++i) {
        if (g_u[i].asleep) ++dpl_copsl_wakes[why];
        g_u[i].asleep = 0u; g_u[i].age = 0u; g_u[i].since = 0u; g_u[i].skip = 0u;
    }
}

/* any player record (list M+0xCBC) with felony, detection or a seen flag, either side */
static int cs_alert(xctx *restrict c, uint32_t M)
{
    DPL_LOCAL_BASES(c);
    const uint32_t sent = M + 0xCBCu;
    uint32_t r = X_M32(M + 0xCC0u);
    for (int k = 0; r && r != sent && k < 8; ++k, r = X_M32(r + 4u)) {
        for (uint32_t s = 0u; s < 2u; ++s) {
            const uint32_t b = r + 0x28u * s;
            if (X_M32(b + 0x18u) & 0x7FFFFFFFu) return 1;
            if (X_M32(b + 0x1Cu) & 0x7FFFFFFFu) return 1;
            if (X_M32(b + 0x20u) & 0x7FFFFFFFu) return 1;
            if (X_M8(b + 0x2Fu) | X_M8(b + 0x30u) | X_M8(b + 0x31u) | X_M8(b + 0x32u)) return 1;
        }
    }
    return r && r != sent;   /* more than 8 records: wake */
}

/* once a tick: who sleeps, and whose update runs this tick */
static void cs_refresh(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t tp = X_M32(0x0033999Cu), tick = tp ? X_M32(tp + 4u) : 0u;
    if (g_tick_valid && tick == g_tick) return;
    const int gap = !g_tick_valid || tick != g_tick + 1u;
    g_tick = tick; g_tick_valid = 1u;
    for (int i = 0; i < g_nu; ++i) g_u[i].skip = 0u;
    const uint32_t M = X_M32(0x003399B4u), C = X_M32(0x003399B0u), cam = X_M32(0x00339804u), vsp = X_M32(0x00339C10u);
    if (!M || !C || !cam || !vsp || !tp) { cs_wake_all(W_OTHER); g_nu = 0; return; }
    if (gap) cs_wake_all(W_OTHER);
    /* the units now, carrying each one's state over by its car */
    struct { uint32_t A, rec, asleep, age, since, skip; } nu[CS_MAX];
    int n = 0, over = 0;
    const uint32_t side = M + 0xE64u, sent = side + 0xDCu;
    uint32_t node = X_M32(side + 0xE0u);
    for (int k = 0; node && node != sent && k < 16; ++k, node = X_M32(node + 4u)) {
        const uint32_t rec = X_M32(node + 8u), A = rec ? X_M32(rec) : 0u;
        if (!A) continue;
        if (n == CS_MAX) { over = 1; break; }
        nu[n].A = A; nu[n].rec = rec; nu[n].asleep = 0u; nu[n].age = 0u; nu[n].since = 0u; nu[n].skip = 0u;
        for (int i = 0; i < g_nu; ++i) if (g_u[i].A == A) { nu[n].asleep = g_u[i].asleep; nu[n].age = g_u[i].age; nu[n].since = g_u[i].since; }
        ++n;
    }
    memcpy(g_u, nu, sizeof nu); g_nu = n;
    if (over) { cs_wake_all(W_OTHER); return; }
    /* reasons that wake everyone */
    if (cs_alert(c, M)) { cs_wake_all(W_ALERT); return; }
    const uint32_t chasers = X_M32(C + 0x5Cu) + X_M32(C + 0x19Cu) + X_M32(C + 0x2DCu);
    if (chasers != X_M32(M + 0xF3Cu) || X_M8(M + 0x1DBAu)) { cs_wake_all(W_SCRIPT); return; }
    const uint32_t VS = vsp - 4u, nslots = X_M32(VS + 0x190u);
    const float cx = cs_f(X_M32(cam + 0x70u)), cz = cs_f(X_M32(cam + 0x78u));
    const float fx = cs_f(X_M32(cam + 0x60u)), fz = cs_f(X_M32(cam + 0x68u)), fl2 = fx * fx + fz * fz;
    const int real_tick = cs_draw_near(c);
    for (int i = 0; i < g_nu; ++i) {
        const uint32_t rec = g_u[i].rec, A = g_u[i].A;
        int why = -1;
        if (X_M8(rec + 0xCu) != 1u || X_M8(rec + 0xDu)) why = W_ASSIGNED;
        for (uint32_t off = 4u; why < 0 && off <= 8u; off += 4u) {
            const uint32_t cr = X_M32(rec + off);
            if (cr && X_M32(cr + 4u) > 1u) why = W_CREW;
        }
        uint32_t B = 0u;
        for (uint32_t s = 0u; s < nslots && s < 32u; ++s) if (X_M32(VS + 0x10u + 12u * s) == A) { B = X_M32(VS + 0x14u + 12u * s); break; }
        if (why < 0 && !B) why = W_OTHER;
        float d2 = 0.0f; int inview = 0;
        if (why < 0) {
            const float dx = cs_f(X_M32(B + 0x50u)) - cx, dz = cs_f(X_M32(B + 0x58u)) - cz;
            d2 = dx * dx + dz * dz;
            const float dot = dx * fx + dz * fz;
            inview = fl2 > 0.0f && dot > 0.0f && dot * dot > CS_VIEW_COS * CS_VIEW_COS * d2 * fl2;
            if (d2 != d2) why = W_OTHER;
        }
        if (g_u[i].asleep) {
            if (why < 0 && inview) { why = W_VIEW; ++dpl_copsl_seen; }
            if (why < 0 && d2 < g_wake_r * g_wake_r) why = W_NEAR;
            if (why >= 0) { ++dpl_copsl_wakes[why]; g_u[i].asleep = 0u; }
        } else if (why < 0 && !inview && d2 > g_sleep_r * g_sleep_r) { g_u[i].asleep = 1u; g_u[i].age = 0u; g_u[i].since = 0u; ++dpl_copsl_sleeps; }
        if (!g_u[i].asleep) { g_u[i].age = 0u; g_u[i].since = 0u; ++dpl_copsl_awake; continue; }
        ++dpl_copsl_asleep;
        if (++g_u[i].since > dpl_copsl_longest) dpl_copsl_longest = g_u[i].since;
        if (real_tick || g_u[i].age + 1u >= CS_CAP) { g_u[i].age = 0u; ++dpl_copsl_real; continue; }
        ++g_u[i].age; g_u[i].skip = 1u;
    }
}

/* DplEntityUpdate's first line while the switch is on (its --prologue): 1 = this car's update is skipped this tick (ret 4 done here) */
int dpl_copsl_car(xctx *restrict c)
{
    if (c->par) return 0;
    cs_refresh(c);
    const uint32_t A = c->r[1];
    for (int i = 0; i < g_nu; ++i)
        if (g_u[i].A == A && g_u[i].skip) { c->r[4] += 8u; ++dpl_copsl_car_skips; return 1; }
    return 0;
}

/* the tick's slot 25 (dpl_frame_hle.c), before it pushes anything: 1 = skip the crew tick 0x7BD50 this tick */
int dpl_copsl_crew(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    if (c->par) return 0;
    cs_refresh(c);
    const uint32_t T = 0x003220D0u;
    if (X_M32(T + 0x3B58u) != T + 0x3B54u || X_M32(T + 0x4288u) != T + 0x4284u) return 0;
    uint32_t peds[2 * CS_MAX]; int np = 0;
    for (int i = 0; i < g_nu; ++i) {
        if (!g_u[i].skip) continue;
        for (uint32_t off = 4u; off <= 8u; off += 4u) {
            const uint32_t cr = X_M32(g_u[i].rec + off), o = cr ? X_M32(cr) : 0u, ped = o ? X_M32(o) : 0u;
            if (ped) peds[np++] = ped;
        }
    }
    if (!np) return 0;
    const uint32_t sent = T + 0x3910u;
    uint32_t n = X_M32(sent + 4u); int k = 0;
    for (; n && n != sent && k < 32; n = X_M32(n + 4u), ++k) {
        const uint32_t ped = X_M32(n + 8u); int found = 0;
        for (int j = 0; j < np; ++j) if (peds[j] == ped) { found = 1; break; }
        if (!found) return 0;
    }
    if (n != sent) return 0;
    ++dpl_copsl_crew_skips;
    return 1;
}

/* tests only: forget everything; other radii */
void dpl_copsl_reset(void) { g_nu = 0; g_tick_valid = 0u; }
void dpl_copsl_test_radii(float sleep_r, float wake_r) { g_sleep_r = sleep_r; g_wake_r = wake_r; }
