/* dpl_enterlog_split_hle.c - a diagnostic: the player's attempts to get into a vehicle, logged from inside the tick
 * (r251: menu-spawned cars can't be entered, traffic cars can; a probe at the frame start sees the enter state only
 * after the ticks have consumed it).
 *
 * Two rows, each running a verbatim timed copy (dpl_entersplit_hle.c, tools/timed_copy.py) and logging around it:
 *   0x0018DA60 -> xv_hle_DplEnterLog18DA60 (stack_args 13): the on-foot enter search (ecx = character + 0x3E0;
 *     args: the character's position, the camera's position, the facing, &(character + 0x674)), reached from the
 *     character's enter method 0x143290 (char vtable 0x2F3D50 +0xEC) only while an action is requested.
 *   0x001410D0 -> xv_hle_DplEnterLog1410D0 (stack_args 0): char vtbl+0x88, the controller's call after the search:
 *     the character's +0x7AB ("go") is set when the requested action (char+0xD0's +0x34) is not -1.
 * The copy of 0x18DA60 has three read hooks (dpl_enterlog.h): 0x18DB9B (a candidate's weight 0x181420 was > 0),
 * 0x18DC89 (its facing and score passed: the sight line comes next), 0x18DD0C (the loop's end, the best index).
 * With the copy's own call counts (the bonus call 0x181CA0 at 0x18DC68 follows the facing check) each candidate's
 * last stage is known:
 *   W its weight was not > 0 (the candidate's own state: a vehicle's 1 - vtbl+0x88(1), a person's vtbl+0x1E0);
 *   A the facing: the direction to it from the character, dot the facing, not above [0x2E88D0];
 *   S its score (facing^6 / distance, +1 for 0x181CA0) not above the best so far;
 *   L the sight line 0x18C9E0 (character to candidate) did not reach the candidate's own body;
 *   B it became the best (the last B is the one chosen, marked *).
 * Candidate types (the gather 0x156310, record +0x14, +0x1C its object): 2 traffic records, 3 parked slots, 9 / 10
 * the [0x339BD0] +0x80 / +0x84 lists (10: the mission vehicles - a menu-spawned mission-way car is one, its object
 * the life vehicle, [object+0x74] the car), 11..13 other lists, 6 / 8 / 7 / 4 / 5 the other setters.
 *
 * int dpl_enter_log = 0: the switch (a menu toggle, "ENTER LOG"). Off, the rows only run the copies (what the lift
 * computes, plus the copies' call counters, dpl_enterlog_sites). On, only the player's character is logged:
 *   [enter] search: ... -> returned R, target type T obj O; N candidates, best I
 *   [enter]   spawned car C (life vehicle L): candidate K, stage X | not a candidate | none made
 *   [enter]   K:type/object stage ... (6 a line)
 *   [enter] go: char ... action A: +7AB b -> b
 * A search or go identical to the previous one is not repeated (a count every 64, and when another comes); at most
 * EL_MAX_LINES lines each time the log is switched on. */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_enterlog.h"

int dpl_enter_log = 0;          /* 1: log the player's enter attempts (menu toggle); 0: the rows only run the copies */
uint32_t dpl_enter_log_lines;   /* statistics: lines written since the log was last switched on */
#define EL_MAX_LINES 600u

#if defined(XH_HARNESS)
#define EL_OUT(...) printf(__VA_ARGS__)
#else
void xk_os_log(const char *fmt, ...) __attribute__((weak));
#define EL_OUT(...) do { if (xk_os_log) xk_os_log(__VA_ARGS__); } while (0)
#endif
#define EL_LOG(...) do { EL_OUT(__VA_ARGS__); ++dpl_enter_log_lines; } while (0)

void xv_hle_DplT0018DA60Timed(xctx *restrict c);   /* the copies (dpl_entersplit_hle.c) */
void xv_hle_DplT001410D0Timed(xctx *restrict c);
extern uint32_t dpl_el18da60_n[];
extern const char *const dpl_el18da60_names[];
extern const unsigned dpl_el18da60_sites;
extern uint32_t dpl_spawn_last;                     /* src/dpl_spawn_hle.c */
uint32_t dpl_spawn_life_of(uint32_t car);

enum { EL_W = 0, EL_A, EL_S, EL_L, EL_B };
static const char k_stage[] = "WASLB";
#define EL_CANDS 32u
static struct {
    int active;
    uint32_t n;            /* the gather's count (ebx at the hooks) */
    uint8_t st[EL_CANDS];  /* each candidate's last stage */
    int cur;               /* the candidate past its weight whose facing is not settled yet */
    int pend;              /* the candidate waiting for its sight line */
    uint32_t snap;         /* the bonus call's count when cur passed its weight */
    int best;
} g_el;
static int g_k_bonus = -2;   /* the copy's site of the call at 0x18DC68 (0x181CA0, after the facing check); -1 none */
static int g_on_prev;
static uint64_t g_sig_search, g_sig_go;
static uint32_t g_rep_search, g_rep_go;

static uint32_t bonus_count(void)
{
    if (g_k_bonus == -2) {
        g_k_bonus = -1;
        for (unsigned k = 0; k < dpl_el18da60_sites; ++k)
            if (!strncmp(dpl_el18da60_names[k], "0018DC68", 8)) g_k_bonus = (int)k;
    }
    return g_k_bonus >= 0 ? dpl_el18da60_n[g_k_bonus] : 0u;
}

static void el_settle_cur(void)
{
    if (g_el.cur >= 0 && g_el.st[g_el.cur] == EL_A) g_el.st[g_el.cur] = bonus_count() > g_el.snap ? EL_S : EL_A;
    g_el.cur = -1;
}

static void el_settle_pend(int best)
{
    if (g_el.pend >= 0) g_el.st[g_el.pend] = best == g_el.pend ? EL_B : EL_L;
    g_el.pend = -1;
}

uint32_t dpl_el_w(xctx *c, uint32_t v)
{
    if (!g_el.active) return v;
    el_settle_cur();
    const uint32_t i = c->r[7];
    if (i < EL_CANDS) { g_el.st[i] = EL_A; g_el.cur = (int)i; g_el.snap = bonus_count(); }
    g_el.n = c->r[3];
    return v;
}

uint32_t dpl_el_s(xctx *c, uint32_t v)
{
    if (!g_el.active) return v;
    DPL_LOCAL_BASES(c);
    el_settle_pend((int)DPL_SM32(c->r[5] - 0x10u));          /* [ebp-10h]: the best so far */
    const uint32_t i = c->r[7];
    if ((int)i == g_el.cur) g_el.cur = -1;                    /* its facing and score passed */
    if (i < EL_CANDS) { g_el.st[i] = EL_L; g_el.pend = (int)i; }
    g_el.n = c->r[3];
    return v;
}

uint32_t dpl_el_end(xctx *c, uint32_t v)
{
    (void)c;
    if (!g_el.active) return v;
    el_settle_cur();
    el_settle_pend((int)v);
    g_el.best = (int)v;
    return v;
}

static uint32_t player_char(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t pm = X_IMG32(0x00339BA8u), actor = pm ? X_M32(pm + 0x1Cu) : 0u;
    const uint32_t h = actor ? X_M32(actor + 0x564u) : 0u;
    return h ? X_M32(h + 0x58u) : 0u;
}

/* the log on and lines left (switching it on starts a new count) */
static int el_on(void)
{
    if (!dpl_enter_log) { g_on_prev = 0; return 0; }
    if (!g_on_prev) { g_on_prev = 1; dpl_enter_log_lines = 0; g_sig_search = g_sig_go = 0; g_rep_search = g_rep_go = 0; }
    return dpl_enter_log_lines < EL_MAX_LINES;
}

static inline uint64_t mix(uint64_t h, uint32_t v) { return (h ^ v) * 0x100000001B3ull; }

static void el_report(xctx *c, uint32_t ch, uint32_t outp, uint32_t act, uint32_t f5c4, uint32_t ret)
{
    DPL_LOCAL_BASES(c);
    const uint32_t gl = X_IMG32(0x00339AD4u), n = gl ? X_M32(gl + 8u) : 0u, tgt = outp ? X_M32(outp) : 0u;
    const uint32_t ttype = tgt ? X_M32(tgt + 0x14u) : 0u, tobj = tgt ? X_M32(tgt + 0x1Cu) : 0u;
    const uint32_t scar = dpl_spawn_last, slv = scar ? dpl_spawn_life_of(scar) : 0u;
    uint64_t h = 0xcbf29ce484222325ull;
    h = mix(h, ch); h = mix(h, act); h = mix(h, ret); h = mix(h, ttype); h = mix(h, tobj); h = mix(h, n);
    for (uint32_t i = 0; i < n && i < EL_CANDS; ++i) {
        const uint32_t e = gl + 0x0Cu + 0x28u * i;
        h = mix(h, X_M32(e + 0x14u)); h = mix(h, X_M32(e + 0x1Cu)); h = mix(h, g_el.st[i]);
    }
    if (h == g_sig_search) {
        if (++g_rep_search % 64u) return;
        EL_LOG("[enter] (the same search %u times)\n", g_rep_search);
        return;
    }
    if (g_rep_search) EL_LOG("[enter] (the previous search %u times in all)\n", g_rep_search + 1u);
    g_sig_search = h; g_rep_search = 0;
    EL_LOG("[enter] search: char %08X action %d +5C4 %u -> returned %u, target type %d obj %08X; %u candidates, best %d\n",
           ch, (int)act, f5c4, ret, (int)ttype, tobj, n, g_el.best);
    int k = -1;
    for (uint32_t i = 0; i < n && i < EL_CANDS && slv; ++i)
        if (X_M32(gl + 0x0Cu + 0x28u * i + 0x1Cu) == slv) { k = (int)i; break; }
    if (!scar) EL_LOG("[enter]   spawned car: none made\n");
    else if (!slv) EL_LOG("[enter]   spawned car %08X: no life vehicle (the old way: never a candidate)\n", scar);
    else if (k < 0) EL_LOG("[enter]   spawned car %08X (life vehicle %08X): not a candidate\n", scar, slv);
    else EL_LOG("[enter]   spawned car %08X (life vehicle %08X): candidate %d type %d, stage %c%s\n", scar, slv, k,
                (int)X_M32(gl + 0x0Cu + 0x28u * (uint32_t)k + 0x14u), k_stage[g_el.st[k]], k == g_el.best ? " (chosen)" : "");
    char line[200]; int len = 0;
    for (uint32_t i = 0; i < n && i < EL_CANDS; ++i) {
        const uint32_t e = gl + 0x0Cu + 0x28u * i;
        len += snprintf(line + len, sizeof line - (size_t)len, " %u:%d/%08X %c%s", i, (int)X_M32(e + 0x14u),
                        X_M32(e + 0x1Cu), k_stage[g_el.st[i]], (int)i == g_el.best ? "*" : "");
        if ((i % 6u) == 5u || i + 1u == n || i + 1u == EL_CANDS) { EL_LOG("[enter]  %s\n", line); len = 0; line[0] = 0; }
    }
}

void xv_hle_DplEnterLog18DA60(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t ch = c->r[1] - 0x3E0u;
    if (!el_on() || ch != player_char(c)) { xv_hle_DplT0018DA60Timed(c); return; }
    const uint32_t outp = X_M32(c->r[4] + 4u + 48u);          /* the 13th argument: &(character + 0x674) */
    const uint32_t ar = X_M32(ch + 0xD4u), act = ar ? X_M32(ar) : 0xFFFFFFFFu;   /* the requested action (+0xD0's +0x34) */
    const uint32_t f5c4 = X_M32(ch + 0x5C4u);
    memset(&g_el, 0, sizeof g_el);
    g_el.cur = g_el.pend = g_el.best = -1;
    g_el.active = 1;
    xv_hle_DplT0018DA60Timed(c);
    g_el.active = 0;
    el_report(c, ch, outp, act, f5c4, c->r[0] & 0xFFu);
}

void xv_hle_DplEnterLog1410D0(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t ch = c->r[1];
    if (!el_on() || ch != player_char(c)) { xv_hle_DplT001410D0Timed(c); return; }
    const uint32_t b0 = X_M32(ch + 0x7A8u) >> 24;              /* +0x7AB */
    xv_hle_DplT001410D0Timed(c);
    const uint32_t act = c->r[0], b1 = X_M32(ch + 0x7A8u) >> 24;   /* eax: the action (its vcall's result) */
    uint64_t h = 0xcbf29ce484222325ull;
    h = mix(h, ch); h = mix(h, act); h = mix(h, b0); h = mix(h, b1);
    if (h == g_sig_go) {
        if (++g_rep_go % 64u) return;
        EL_LOG("[enter] (the same go %u times)\n", g_rep_go);
        return;
    }
    if (g_rep_go) EL_LOG("[enter] (the previous go %u times in all)\n", g_rep_go + 1u);
    g_sig_go = h; g_rep_go = 0;
    EL_LOG("[enter] go: char %08X action %d: +7AB %u -> %u\n", ch, (int)act, b0, b1);
}
