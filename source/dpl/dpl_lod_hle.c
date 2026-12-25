/* dpl_lod_hle.c - the city's model lookup, done natively and counted (profile function_overrides).
 *
 *   0x0024F7B0  model lookup, thiscall on the model-container manager (the static object 0x39FC34),
 *               2 stack args (handle, unused), ret 8; prototype sub_0023CE00 (tools/match). A handle is
 *               container << 16 | model. The container is table[+0x184 + container * 4]; none, or its
 *               loaded byte (+0x10) clear, gives 0 - and the instance is not drawn. Otherwise 0x263AD0:
 *               the model (0x14C bytes each from [c + 0x24]) when the index is under the count at
 *               [[c + 0x1C] + 8], else 0.
 * Exactly the game's logic; what it adds is the count of every lookup by container and by outcome, so a
 * frame whose streets go flat (the detailed buildings, vs 00316B88, swapped for the low-detail layer,
 * vs 00314840) shows which containers the instances wanted and why they were refused. Read by the
 * renderer: per frame into a census (rtrig census=1), per 5 s into the log. Only the containers asked
 * for are kept (a few dozen), so the per-frame bookkeeping stays small. */
#include <stdio.h>
#include <string.h>
#include "xk.h"

#define SLOTS 512u                       /* distinct container numbers tracked per frame / per period */
typedef struct { uint32_t k, req, none, unl, range; } cnt_t;
typedef struct { cnt_t e[SLOTS]; unsigned n, lost; } tally_t;
static tally_t g_frame, g_period;

static cnt_t *slot(tally_t *t, uint32_t k)
{
    for (unsigned i = 0; i < t->n; ++i) if (t->e[i].k == k) return &t->e[i];
    if (t->n == SLOTS) { t->lost++; return NULL; }
    cnt_t *c = &t->e[t->n++];
    memset(c, 0, sizeof *c); c->k = k;
    return c;
}

/* Set by the renderer for a census frame only: the tally is a search per lookup (~1000 a frame in the city) */
int dpl_lookup_tally;

/* The lookup itself is now the decomp session's dead-stack-exact xv_hle_DplModelLookup (dpl/decomp/dpl_lookup_hle.c,
 * same logic, with the original's registers and stack); it calls this for every lookup while dpl_lookup_tally is set:
 * outcome 0 found, 1 no container, 2 container not loaded, 3 model number out of range */
void dpl_lookup_count(uint32_t container, unsigned outcome)
{
    cnt_t *s = slot(&g_frame, container);
    if (!s) return;
    s->req++;
    if (outcome == 1) s->none++;
    else if (outcome == 2) s->unl++;
    else if (outcome == 3) s->range++;
}

/* " <container>:<lookups>[-noneN -unloadedN -rangeN] ..." busiest first, then the totals */
static void summary(char *out, unsigned cap, const tally_t *t)
{
    unsigned n = 0, total = 0, failed = 0;
    uint8_t done[SLOTS] = {0};
    out[0] = 0;
    for (;;) {
        unsigned best = SLOTS;
        for (unsigned i = 0; i < t->n; ++i)
            if (!done[i] && (best == SLOTS || t->e[i].req > t->e[best].req)) best = i;
        if (best == SLOTS || n + 48 > cap) break;
        const cnt_t *c = &t->e[best];
        done[best] = 1;
        total += c->req; failed += c->none + c->unl + c->range;
        n += (unsigned)snprintf(out + n, cap - n, " %u:%u", c->k, c->req);
        if (c->none) n += (unsigned)snprintf(out + n, cap - n, "-none%u", c->none);
        if (c->unl) n += (unsigned)snprintf(out + n, cap - n, "-unloaded%u", c->unl);
        if (c->range) n += (unsigned)snprintf(out + n, cap - n, "-range%u", c->range);
    }
    if (n + 64 < cap) snprintf(out + n, cap - n, " (total %u, refused %u%s)", total, failed, t->lost ? ", some containers not tracked" : "");
}

/* ---- entry probes (xita/games/dpl_5849/hooks.py): the city's instance draws, by function and call site.
 * 0x250F80 / 0x251130 (thiscall: array, count; instances 0x70 / 0xB0 bytes) are the batch loops, and
 * 0x2519C0 / 0x251A20 (one instance) the single draws; an instance is drawn only while its flags (+0x60)
 * are nonzero. Per call site: calls, instances passed, instances with flags set. */
#define PSLOTS 128u
typedef struct { uint32_t fn, ret, calls, inst, live; } prb_t;
typedef struct { prb_t e[PSLOTS]; unsigned n; } ptally_t;
static ptally_t g_pframe, g_pperiod;

static prb_t *pslot(ptally_t *t, uint32_t fn, uint32_t ret)
{
    for (unsigned i = 0; i < t->n; ++i) if (t->e[i].fn == fn && t->e[i].ret == ret) return &t->e[i];
    if (t->n == PSLOTS) return NULL;
    prb_t *p = &t->e[t->n++];
    memset(p, 0, sizeof *p); p->fn = fn; p->ret = ret;
    return p;
}

/* value histograms for the probes that carry a LOD flag (decomp session's layouts):
 *   0x25E570 (thiscall; [esp+4] record, [esp+8] model): record +0x00 type (1 / 3 / 5 / 0x10001 / 0x10003 /
 *            0x10005 by submitter), +0x34 the LOD flag (& 0x5FF: 0x1 0x2 0x4 0x8 0x10 0x400 pick the model's pass
 *            groups, 0x20 add-on/shadow, 0x80 fading, 0x100 no cull)
 *   0x231760 the per-part entry of a detailed building: its flag in edx (2 or 4 | 0x100 | 0x20)
 *   0x231E00 the world objects' LOD choice: its first few objects (ecx) with the screen-size field +0xCB0 and the
 *            level thresholds +0x1C40..+0x1C4C, per frame */
#define HSLOTS 160u
typedef struct { uint32_t fn, key, n; } hist_t;
static struct { hist_t e[HSLOTS]; unsigned n; } g_hist_f;
static char g_lodobj[640]; static unsigned g_lodobj_n, g_lodobj_calls;
static void hist_add(uint32_t fn, uint32_t key)
{
    for (unsigned i = 0; i < g_hist_f.n; ++i) if (g_hist_f.e[i].fn == fn && g_hist_f.e[i].key == key) { g_hist_f.e[i].n++; return; }
    if (g_hist_f.n < HSLOTS) { hist_t *h = &g_hist_f.e[g_hist_f.n++]; h->fn = fn; h->key = key; h->n = 1; }
}

void dpl_probe(xctx *c, uint32_t fn)
{
    uint32_t ret = X_M32(c->r[4]), inst = 1, live = 0;
    if (fn == 0x0025E570u) {                    /* type << 12 | flag: one key per (submitter, flag) */
        uint32_t rec = X_ARG(0);
        uint32_t type = X_M32(rec), flag = X_M32(rec + 0x34u) & 0x5FFu;
        hist_add(fn, ((type & 0xFFFFu) | ((type >> 16) << 15)) << 12 | flag);
        uint32_t sh = X_M32(rec + 8u);                /* the engine shader id: 1 / 0x11 / 0x15 = the ground's (vs 00313CE0) */
        if (sh == 1u || sh == 0x11u || sh == 0x15u) hist_add(0x0025E571u, (ret & 0xFFFFFFu) << 8 | sh);
    } else if (fn == 0x00231760u) {
        hist_add(fn, c->r[2] & 0xFFFu);
    } else if (fn == 0x00231E00u) {
        uint32_t o = c->r[1];
        g_lodobj_calls++;
        if (g_lodobj_n < 4 && o >= 0x80000000u && o < 0x84000000u) {
            const float *f = (const float *)X_G(o + 0xCB0u), *t = (const float *)X_G(o + 0x1C40u);
            size_t l = strlen(g_lodobj);
            snprintf(g_lodobj + l, sizeof g_lodobj - l, " obj %08X size %g thr %g %g %g %g;", o, (double)f[0],
                     (double)t[0], (double)t[1], (double)t[2], (double)t[3]);
            g_lodobj_n++;
        }
    }
    if (fn == 0x00250F80u || fn == 0x00251130u) {
        uint32_t arr = X_ARG(0), n = X_ARG(1), stride = fn == 0x00250F80u ? 0x70u : 0xB0u;
        inst = n;
        for (uint32_t i = 0; i < n && i < 8192u; ++i) live += X_M32(arr + i * stride + 0x60u) != 0;
    } else if (fn == 0x002519C0u || fn == 0x00251A20u) {
        live = X_M32(X_ARG(0) + 0x60u) != 0;
    } else {
        inst = 1; live = 0;                     /* the queue and its submitters: calls only (their first */
    }                                           /* argument is no instance, and need not be a pointer)   */
    prb_t *p = pslot(&g_pframe, fn, ret);
    if (p) { p->calls++; p->inst += inst; p->live += live; }
}

/* " <fn>@<call site> calls/instances/flagged ..." busiest first */
static void psummary(char *out, unsigned cap, const ptally_t *t)
{
    unsigned n = (unsigned)strlen(out);
    uint8_t done[PSLOTS] = {0};
    if (n + 16 < cap) n += (unsigned)snprintf(out + n, cap - n, " | draws:");
    for (;;) {
        unsigned best = PSLOTS;
        for (unsigned i = 0; i < t->n; ++i)
            if (!done[i] && (best == PSLOTS || t->e[i].inst > t->e[best].inst)) best = i;
        if (best == PSLOTS || n + 48 > cap) break;
        const prb_t *p = &t->e[best];
        done[best] = 1;
        n += (unsigned)snprintf(out + n, cap - n, " %X@%X %u/%u/%u", p->fn, p->ret, p->calls, p->inst, p->live);
    }
}

/* The renderer, at every present: this frame's summary (for a census), then into the period's */
/* the flag histograms and the LOD choice's sample objects, this frame (appended to the census line) */
static void hsummary(char *out, unsigned cap)
{
    unsigned n = (unsigned)strlen(out);
    if (n + 24 < cap) n += (unsigned)snprintf(out + n, cap - n, " | queue type:flag=n");
    for (unsigned i = 0; i < g_hist_f.n && n + 32 < cap; ++i)
        if (g_hist_f.e[i].fn == 0x0025E570u) {
            uint32_t k = g_hist_f.e[i].key, t = k >> 12, type = (t & 0x7FFFu) | ((t >> 15) << 16);
            n += (unsigned)snprintf(out + n, cap - n, " %X:%X=%u", type, k & 0xFFFu, g_hist_f.e[i].n);
        }
    if (n + 24 < cap) n += (unsigned)snprintf(out + n, cap - n, " | parts flag=n");
    for (unsigned i = 0; i < g_hist_f.n && n + 24 < cap; ++i)
        if (g_hist_f.e[i].fn == 0x00231760u) n += (unsigned)snprintf(out + n, cap - n, " %X=%u", g_hist_f.e[i].key, g_hist_f.e[i].n);
    if (n + 32 < cap) n += (unsigned)snprintf(out + n, cap - n, " | ground queue shader@caller=n");
    for (unsigned i = 0; i < g_hist_f.n && n + 32 < cap; ++i)
        if (g_hist_f.e[i].fn == 0x0025E571u)
            n += (unsigned)snprintf(out + n, cap - n, " %X@%06X=%u", g_hist_f.e[i].key & 0xFFu, g_hist_f.e[i].key >> 8, g_hist_f.e[i].n);
    if (n + 48 < cap) snprintf(out + n, cap - n, " | LOD choice calls %u:%s", g_lodobj_calls, g_lodobj);
}

void dpl_lookups_frame(char *out, unsigned cap)
{
    if (out && cap) { summary(out, cap, &g_frame); psummary(out, cap, &g_pframe); hsummary(out, cap); }
    g_hist_f.n = 0; g_lodobj[0] = 0; g_lodobj_n = 0; g_lodobj_calls = 0;
    for (unsigned i = 0; i < g_pframe.n; ++i) {
        const prb_t *f = &g_pframe.e[i];
        prb_t *p = pslot(&g_pperiod, f->fn, f->ret);
        if (p) { p->calls += f->calls; p->inst += f->inst; p->live += f->live; }
    }
    g_pframe.n = 0;
    for (unsigned i = 0; i < g_frame.n; ++i) {
        const cnt_t *f = &g_frame.e[i];
        cnt_t *p = slot(&g_period, f->k);
        if (p) { p->req += f->req; p->none += f->none; p->unl += f->unl; p->range += f->range; }
    }
    g_period.lost += g_frame.lost;
    g_frame.n = 0; g_frame.lost = 0;
}

/* The renderer, every 5 s: the period's summary, then cleared */
void dpl_lookups_period(char *out, unsigned cap)
{
    summary(out, cap, &g_period);
    psummary(out, cap, &g_pperiod);
    g_period.n = 0; g_period.lost = 0;
    g_pperiod.n = 0;
}
