/* PROPS (material, 2026-11-03; menu row "props0": OFF 0, NO PROPS 1, VANISH WHEN HIT 2, NO PROPS KEEP TREES 3, REACT, LIMIT 4; default off). NOT EXACT when on: objects,
 * physics and the random numbers change.
 *
 * The street furniture is static: each loaded sector (the list [0x339A64]+0x17C8; a node's sector at node+8: +0 id, +4 header,
 * +0x14 the taken mask, 0x81 words) holds an instance table. A hit past the class's threshold (0x199160) sets the instance's taken
 * bit and swaps it for a loose body in the pool at [0x339A6C]+0x10 (at most 20). The taken bit already means "gone" everywhere:
 * the draw walks skip it (0x18A710, 0x18A830) and the contact callback drops the contact (0x199160's first test).
 *
 * NO PROPS sets the bit of every breakable instance when a sector appears, once per mask: no draw, no contact, no body.
 *
 * What it leaves alone, by a positive test:
 *   - only 0x199160's own range, header +0E up to +12, and class flags bit 0 (0x199040's test): the rest cannot be broken.
 *   - an instance with a WORM entry (the table at [0x3287A8], count at -4: Key, then sector id +0x10, instance +0x14). A mission
 *     names a world object only through its Key: 0x9E8A0, called only by the proxy's 0xC6E40.
 *   - bits already set, and bodies already loose: they stay until the area reloads or the pool evicts them.
 *
 * A sector is applied again when its mask is zeroed (0x18A960 on a restart, 0x18A980 on a load): the probe bit reads clear.
 * Turning NO PROPS on hides at the next frame's update. Leaving it keeps the hidden until the next area load or restart.
 *
 * NO PROPS KEEP TREES is NO PROPS without the classes with flag 4 (the big ones, trees by their size): those never make a body (0x199040), so
 * they cost the step nothing. 1 -> 3: flag 4's bits stay set until the next area load or restart; nothing here clears a taken bit. 3 -> 1: hides them at the
 * next frame's update, as the sector's remembered mode differs.
 *
 * VANISH WHEN HIT leaves the street standing. A hit past the class's threshold runs as ever up to the body: 0x199160 still sets the taken
 * bit, tells the listeners (0x196740) and takes the linked instances, and 0x199040 still fires its effect (0x196140). Only the body is not
 * made: the row 0x199040 (dpl_prophit_hle.c) calls its two body paths through the gates below. The gate answers as the path does for a
 * body it made: +0x30 = 1 (0x1978F0: 2), +0x38 = 0, "contact gone": 0x191D04 drops the contact, so the car loses nothing to that hit and
 * meets no body after it. Same end as the game's own eviction: a taken instance, no body, reset by 0x18A960 / 0x18A980. A class with flag 4
 * (the big ones, trees by their size) never reaches a body path: it stands and stays solid, as in the game.
 * A WORM-keyed instance, or a hit that is not a sector instance's (+0x40 a body already, +0x44 outside the tables), makes its body as ever.
 * It takes effect at the next hit, both ways; bodies already loose stay until they settle, the cap evicts them or the area changes. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_props0 = 0;                 /* menu "props0": 0 off (default), 1 NO PROPS, 2 VANISH WHEN HIT, 3 NO PROPS KEEP TREES, 4 REACT, LIMIT */
uint32_t dpl_props0_applies, dpl_props0_hidden;   /* NO PROPS: sectors applied, bits set: for the log */
uint32_t dpl_props0_vanished, dpl_props0_kept;    /* VANISH WHEN HIT: hits without a body; hits that made theirs (keyed, or no sector instance) */

enum { P0_SECTORS = 16, P0_MASK_BITS = 0x81 * 32, P0_KEYS = 16 };
static struct { uint32_t sector, header, probe; int mode; } p0_seen[P0_SECTORS];   /* probe: the first instance to hide; ~0u if none; mode: the value it was applied in */

/* 0x1960E0 + 0x97F00 / 0x97D90: the class's flag byte (+0), or 0 for an unknown class, which 0x199160 turns away too */
static uint32_t p0_class_flags(xctx *restrict c, uint32_t id)
{
    DPL_LOCAL_BASES(c);
    const uint32_t reg = X_M32(0x003399ECu), n = X_M32(reg + 0x1Cu);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t t = X_M32(X_M32(reg + 4u + 4u * i) + 4u);
        if (!t || X_M32(t) != (id >> 16)) continue;
        const uint32_t arr = X_M32(t + 8u);
        uint32_t lo = 0, hi = X_M32(t + 4u);
        while (lo < hi) {
            const uint32_t m = (lo + hi) / 2u, w = X_M16(arr + m * 0x60u + 0xCu), key = ((w & 0xFFFFFC00u) << 6) | (w & 0x3FFu);
            if (key == id) return X_M8(arr + m * 0x60u);
            if (key < id) lo = m + 1u; else hi = m;
        }
        return 0;
    }
    return 0;
}

static void p0_apply(xctx *restrict c, uint32_t s, uint32_t h, uint32_t *probe, uint32_t keep_flags)
{
    DPL_LOCAL_BASES(c);
    const uint32_t tab = X_M32(h), id = X_M32(s), lo = X_M16(h + 0xEu);
    uint32_t hi = X_M16(h + 0x12u);
    if (hi > P0_MASK_BITS) hi = P0_MASK_BITS;
    /* this sector's WORM entries */
    uint32_t keys[P0_KEYS], nkeys = 0;
    const uint32_t wt = X_M32(0x003287A8u), wn = wt ? X_M32(wt - 4u) : 0u;
    int full = 0;
    for (uint32_t i = 0; i < wn; ++i) {
        if (X_M32(wt + i * 0x18u + 0x10u) != id) continue;
        if (nkeys == P0_KEYS) { full = 1; break; }
        keys[nkeys++] = X_M32(wt + i * 0x18u + 0x14u);
    }
    uint32_t last_id = 0xFFFFFFFFu, last_flags = 0, set = 0;
    *probe = ~0u;
    for (uint32_t i = lo; i < hi; ++i) {
        const uint32_t v = X_M16(tab + 16u * i + 0xAu), cid = ((v & 0xFFFFFC00u) << 6) | (v & 0x3FFu);
        if (cid != last_id) { last_id = cid; last_flags = p0_class_flags(c, cid); }
        if (!(last_flags & 1u) || (last_flags & keep_flags)) continue;
        int keyed = 0;
        for (uint32_t k = 0; k < nkeys; ++k) if (keys[k] == i) keyed = 1;
        if (full) for (uint32_t k = 0; k < wn; ++k) if (X_M32(wt + k * 0x18u + 0x10u) == id && X_M32(wt + k * 0x18u + 0x14u) == i) keyed = 1;
        if (keyed) continue;
        if (*probe == ~0u) *probe = i;
        const uint32_t a = s + 0x14u + 4u * (i >> 5), bit = 1u << (i & 31u), w = X_M32(a);
        if (!(w & bit)) { X_W32(a) = w | bit; ++set; }
    }
    ++dpl_props0_applies;
    dpl_props0_hidden += set;
}

/* Once a frame, first thing in the sector update (DplVehiclesTimed), on the game thread: a few reads per loaded sector unless one
 * appears or its mask was zeroed. */
void dpl_props0_sweep(xctx *restrict c)
{
    const int mode = dpl_props0;
    if (mode != 1 && mode != 3) return;
    DPL_LOCAL_BASES(c);
    const uint32_t w = X_M32(0x00339A64u);
    if (!w) return;
    const uint32_t head = w + 0x17C8u;
    uint32_t nd = X_M32(w + 0x17CCu);
    for (unsigned g = 0; g < P0_SECTORS && nd != head; ++g, nd = X_M32(nd + 4u)) {
        const uint32_t s = nd + 8u, h = X_M32(s + 4u);
        if (!h) continue;
        if (p0_seen[g].sector == s && p0_seen[g].header == h && p0_seen[g].mode == mode) {
            const uint32_t p = p0_seen[g].probe;
            if (p == ~0u || ((X_M32(s + 0x14u + 4u * (p >> 5)) >> (p & 31u)) & 1u)) continue;
        }
        p0_seen[g].sector = s; p0_seen[g].header = h; p0_seen[g].mode = mode;
        p0_apply(c, s, h, &p0_seen[g].probe, mode == 3 ? 4u : 0u);
    }
}

/* VANISH WHEN HIT: is the hit's instance a plain sector instance? Its sector by the table's address, 0x199160's own range, no WORM entry. */
void f_00198EE0(xctx *c); void f_001978F0(xctx *c); void f_0019EAC0(xctx *c);
static int p0_ambient(xctx *restrict c, uint32_t ins)
{
    DPL_LOCAL_BASES(c);
    const uint32_t w = X_M32(0x00339A64u);
    if (!w) return 0;
    const uint32_t head = w + 0x17C8u;
    uint32_t nd = X_M32(w + 0x17CCu);
    for (unsigned g = 0; g < P0_SECTORS && nd != head; ++g, nd = X_M32(nd + 4u)) {
        const uint32_t s = nd + 8u, h = X_M32(s + 4u);
        if (!h) continue;
        const uint32_t off = ins - X_M32(h), hi = X_M16(h + 0x12u);
        if (off >= 16u * hi || (off & 15u)) continue;
        const uint32_t i = off / 16u, id = X_M32(s);
        if (i < X_M16(h + 0xEu)) return 0;
        const uint32_t wt = X_M32(0x003287A8u), wn = wt ? X_M32(wt - 4u) : 0u;
        for (uint32_t k = 0; k < wn; ++k) if (X_M32(wt + k * 0x18u + 0x10u) == id && X_M32(wt + k * 0x18u + 0x14u) == i) return 0;
        return 1;
    }
    return 0;
}
 
static int p0_vanish(xctx *restrict c, uint32_t result)
{
    DPL_LOCAL_BASES(c);
    const uint32_t a = X_M32(c->r[4] + 4u);
    if (X_M32(a + 0x40u) || !p0_ambient(c, X_M32(a + 0x44u))) { ++dpl_props0_kept; return 0; }
    X_W32(a + 0x30u) = result;
    X_W8(a + 0x38u) = 0u;
    c->r[4] += 12u;
    ++dpl_props0_vanished;
    return 1;
}
/* REACT, LIMIT (value 4): every prop stands; a hit past the threshold makes its body as ever. The row tracks the bodies its gates saw made for plain instances,
 * at most dpl_props0_react_n (3-5) at the start of a step, each for dpl_props0_react_t (1-5) seconds of game time; then the game's own removal: 0x19EAC0, then what 0x196D90 does.
 * Anything else in the pool (a WORM-keyed instance's body, one made before this value) is never tracked and never removed here. All of the pool's bodies come through
 * 0x199040's two calls, so the gates see every node a new body takes; that is how a tracked node reused by a mission's body drops out, as well as by the destroy
 * clearing +0xA0 / +0xA4 (compared below).
 * Removal only in the tick, in front of 0x19C9C0, between steps, where the game's distance rule removes. Not in the contact callback: a removal there can leave the running
 * step a contact with the removed rigid (host: 0xBA8A0 got one). So a hit at the limit still makes its body, and the tick removes the oldest before the next step. A burst
 * is held in the gate: with one already over the limit, a further hit in that tick is answered as VANISH WHEN HIT answers it: taken, no body.
 * One thread: the gates and the tick share p0_t on the tick's context. The job-mode copies (physics job, AI, group G) have no copy of the hit code and abort at it; a typed part's
 * context (c->par) takes the body as at OFF. The tick's line stands down while a tick2w job can be out (dpl_frame_hle.c): its landing would write over a removal. */
int dpl_props0_react_n = 3, dpl_props0_react_t = 3;   /* menu "props0n", "props0t": read at value 4 only */
int dpl_props0_react_reset;                           /* the menu: the value changed, forget what was tracked */
uint32_t dpl_props0_react_made, dpl_props0_react_capped, dpl_props0_react_timed, dpl_props0_react_exempt, dpl_props0_react_held, dpl_props0_react_par;   /* for the log */
enum { P0_TRACK = 32, P0_POOL_NEXT = 0x1400, P0_POOL_FREE = 0x1404, P0_POOL_N = 0x1408, P0_POOL_LIST = 0x1410 };
static struct { uint32_t node, a0, a4, born; } p0_t[P0_TRACK];   /* oldest first; a0, a4: the body's +0xA0, +0xA4 */
static unsigned p0_tn;
static uint32_t p0_tpool;

static void p0_drop(unsigned i)
{
    for (unsigned k = i + 1u; k < p0_tn; ++k) p0_t[k - 1u] = p0_t[k];
    --p0_tn;
}
/* a body's rigid pointer: an entry whose +0xA0 / +0xA4 changed is not the body it was */
static int p0_same(xctx *restrict c, unsigned i)
{
    DPL_LOCAL_BASES(c);
    return X_M32(p0_t[i].node + 0xB0u) == p0_t[i].a0 && X_M32(p0_t[i].node + 0xB4u) == p0_t[i].a4;
}
/* forget what the game removed itself, and everything after an area change or a change of the value */
static void p0_sync(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t pool = X_M32(0x00339A6Cu) + 0x10u;
    if (dpl_props0_react_reset || pool != p0_tpool) { dpl_props0_react_reset = 0; p0_tpool = pool; p0_tn = 0u; return; }
    for (unsigned i = p0_tn; i-- > 0u; ) if (!p0_same(c, i)) p0_drop(i);
}
/* 0x19EAC0 on the body, then 0x196D90's list work (0x93DC0, its destructor call, is an empty function) */
static void p0_remove(xctx *restrict c, unsigned i)
{
    DPL_LOCAL_BASES(c);
    const uint32_t node = p0_t[i].node, pool = p0_tpool;
    c->r[1] = node + 0x10u;   /* the tick's next line sets ecx again; the callee keeps ebx, esi, edi, ebp, and pops what is pushed */
    X_PUSH32(0x00197528u);    /* where 0x1974F0's own call returns */
    { const uint32_t f_ = xv_cur_fn; f_0019EAC0(c); xv_cur_fn = f_; }
    const uint32_t next = X_M32(node), prev = X_M32(node + 4u);
    X_W32(next + 4u) = prev;
    X_W32(prev) = next;
    X_W32(node) = X_M32(pool + P0_POOL_NEXT);
    X_W32(pool + P0_POOL_NEXT) = node;
    X_W32(pool + P0_POOL_FREE) = X_M32(pool + P0_POOL_FREE) + 1u;
    X_W32(pool + P0_POOL_N) = X_M32(pool + P0_POOL_N) - 1u;
    p0_drop(i);
}
static uint32_t p0_limit(void) { const int n = dpl_props0_react_n; return n < 3 ? 3u : n > 5 ? 5u : (uint32_t)n; }
 
static void p0_react(xctx *restrict c, void (*path)(xctx *c), uint32_t result)
{
    DPL_LOCAL_BASES(c);
    p0_sync(c);
    const uint32_t a = X_M32(c->r[4] + 4u), body = X_M32(a + 0x40u), pool = p0_tpool, sent = pool + P0_POOL_LIST;
    int plain = !body && p0_ambient(c, X_M32(a + 0x44u));
    if (body) for (unsigned i = 0u; i < p0_tn; ++i) if (p0_t[i].node + 0x10u == body) plain = 1;   /* a tracked body broken again: its pieces are tracked too */
    if (plain && !body && p0_tn > p0_limit()) {   /* the burst: already one over until the tick */
        X_W32(a + 0x30u) = result;
        X_W8(a + 0x38u) = 0u;
        c->r[4] += 12u;
        ++dpl_props0_react_held;
        return;
    }
    const uint32_t tail = X_M32(pool + P0_POOL_LIST + 4u);
    { const uint32_t f_ = xv_cur_fn; path(c); xv_cur_fn = f_; }
    const uint32_t now = X_M32(X_M32(0x0033999Cu) + 4u);
    /* what the path made: newest back to the old tail (gone if the path removed it: then the whole list, whose older entries are found already tracked) */
    uint32_t fresh[P0_TRACK]; unsigned nf = 0u;
    for (uint32_t nd = X_M32(pool + P0_POOL_LIST + 4u); nd != sent && nd != tail && nf < P0_TRACK; nd = X_M32(nd + 4u)) fresh[nf++] = nd;
    for (unsigned k = nf; k-- > 0u; ) {
        const uint32_t nd = fresh[k];
        unsigned known = 0u;
        for (unsigned i = p0_tn; i-- > 0u; ) if (p0_t[i].node == nd) { if (plain && p0_same(c, i)) known = 1u; else p0_drop(i); }
        if (known) continue;
        if (!plain) { ++dpl_props0_react_exempt; continue; }
        const uint32_t a0 = X_M32(nd + 0xB0u), a4 = X_M32(nd + 0xB4u);
        if (a4 || !a0) { ++dpl_props0_react_exempt; continue; }   /* left to the game: a composite's destroy (0x15A70) is untested; with no rigid, p0_same could not see the game remove it */
        if (p0_tn == P0_TRACK) break;
        p0_t[p0_tn].node = nd; p0_t[p0_tn].a0 = a0; p0_t[p0_tn].a4 = a4; p0_t[p0_tn].born = now;
        ++p0_tn;
        ++dpl_props0_react_made;
    }
}
/* The tick, in front of 0x19C9C0, at value 4 only: the limit, and the timer in game time (the tick count times its dt) */
void dpl_props0_tick(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    p0_sync(c);
    if (!p0_tn) return;
    const uint32_t now = X_M32(X_M32(0x0033999Cu) + 4u), dtw = X_M32(X_M32(0x00339990u) + 0xCu);
    float dt;
    memcpy(&dt, &dtw, 4);
    const int t = dpl_props0_react_t;
    const float life = (float)(t < 1 ? 1 : t > 5 ? 5 : t);
    for (unsigned i = 0u; i < p0_tn; ) {
        if (now < p0_t[i].born) p0_t[i].born = now;   /* the count went back */
        if ((float)(now - p0_t[i].born) * dt >= life) { p0_remove(c, i); ++dpl_props0_react_timed; }
        else ++i;
    }
    const uint32_t limit = p0_limit();
    while (p0_tn > limit) { p0_remove(c, 0u); ++dpl_props0_react_capped; }
}
void xv_hle_DplP0Maker198EE0(xctx *restrict c)
{
    if (dpl_props0 == 2 && p0_vanish(c, 1u)) return;
    if (dpl_props0 == 4) { if (!c->par) { p0_react(c, f_00198EE0, 1u); return; } ++dpl_props0_react_par; }   /* a part's context: as at OFF, not tracked */
    f_00198EE0(c);
}
void xv_hle_DplP0Maker1978F0(xctx *restrict c)
{
    if (dpl_props0 == 2 && p0_vanish(c, 2u)) return;
    if (dpl_props0 == 4) { if (!c->par) { p0_react(c, f_001978F0, 2u); return; } ++dpl_props0_react_par; }
    f_001978F0(c);
}
