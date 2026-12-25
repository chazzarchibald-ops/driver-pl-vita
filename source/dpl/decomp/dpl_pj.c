/* dpl_pj.c - the physics job's access runtime (src/dpl_pj.h says what it does). The memory half of M7 v3's driver
 * (option2_v3/src/dpl_m7_ai.c: the table, first touches, copy on first write with pristine copies, the diff, the
 * stack run and its canary) under the physics job's names, without M7's scheduling (the fork at the traffic slot, the
 * spawner gate, the fallback, the learning checksums): the driver - recchain's - forks, runs the two entries, lands
 * or discards, and learns from dpl_pj_touched. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dpl_pj.h"

#if defined(XH_HARNESS)
/* harness self-test mutants only (XH_PJ_MUT=n): 3 copy-on-first-write pages not diffed, 4 the job's stk_bias left
 * core 0's, 5 the private flag on the live pages a job reads (its stores go straight into core 0's memory), 6 the
 * learned set not copied at the fork (read live) */
uint32_t dpl_pj_mut;
#define MUT(k) (dpl_pj_mut == (k))
#else
#define MUT(k) 0
#endif

/* the context fields a job clears that an older runtime lacks (experiments/recchain_t2's xctx has neither cow nor
 * par: its builds pass -D'DPL_PJ_CTX_FIELDS(j)=((void)(j))') */
#ifndef DPL_PJ_CTX_FIELDS
#define DPL_PJ_CTX_FIELDS(j) ((j)->cow = 0, (j)->par = 0)
#endif

dpl_pj_platform dpl_pj_plat;
dpl_pj_stats dpl_pj_st;
pj_page *dpl_pj_pages;
uint32_t dpl_pj_tab[1u << 20];

enum { PJ_TOUCH_MAX = 4096u, PJ_PRIV_MAX = 4096u, PJ_LIST_MAX = 65536u, PJ_CALL_FRAME = 0x10u };
#define PJ_CANARY 0x5A17C0DEu
static jmp_buf g_jb;
static int g_ready, g_forked, g_in_run;
static uint32_t g_touch[PJ_TOUCH_MAX], g_touch_live[PJ_TOUCH_MAX], g_ntouch;
static uint32_t g_tvp[PJ_TOUCH_MAX], g_ntvp; static uint8_t g_tw[PJ_TOUCH_MAX];   /* the driver's touched list */
static uint32_t g_nused, g_srun, g_canary, g_slo;
static uint32_t g_canary_page[1024] __attribute__((aligned(16)));   /* (v6) the canary's fill and its check: 4096-byte copies / compares */
static uint32_t g_priv[PJ_PRIV_MAX], g_npriv, g_dirty[PJ_PRIV_MAX], g_ndirty;
static dpl_pj_ent g_list[PJ_LIST_MAX];
static uint32_t g_nlist;
const dpl_pj_ent *dpl_pj_log = g_list;
uint32_t dpl_pj_nlog;
const uint32_t *dpl_pj_touched = g_tvp;
const uint8_t *dpl_pj_touched_w = g_tw;
uint32_t dpl_pj_ntouched, dpl_pj_abort_target;
int32_t dpl_pj_left;                                          /* (v7) the job's budget left */
static int32_t g_budget0;                                     /* (v7) the job's budget at its fork */
static uint32_t g_cslot = 0xFFFFFFFFu;                        /* (v7) the stack-run slot holding a checked canary */
static uint64_t pj_now(void) { return dpl_pj_plat.now_us ? dpl_pj_plat.now_us() : 0u; }

static uint32_t slot_off(uint32_t s) { return dpl_pj_plat.pool_off + (s << 12); }
static int init(void)
{
    if (g_ready) return g_ready > 0;
    g_ready = -1;
    g_srun = (dpl_pj_plat.stack_hi - dpl_pj_plat.stack_lo + 0xFFFu) >> 12;
    g_slo = dpl_pj_plat.stack_lo >> 12;
    for (unsigned i = 0; i < 1024u; ++i) g_canary_page[i] = PJ_CANARY;
    if (dpl_pj_plat.pool_pages < g_srun + 512u || (dpl_pj_plat.stack_lo & 0xFFFu) || !dpl_pj_plat.pool_off) {
        fprintf(stderr, "[pj] [fail] the platform is not set up (pool %u pages, stack %08X..%08X)\n", dpl_pj_plat.pool_pages,
                dpl_pj_plat.stack_lo, dpl_pj_plat.stack_hi);
        return 0;
    }
    dpl_pj_pages = calloc(dpl_pj_plat.pool_pages, sizeof *dpl_pj_pages);
    if (!dpl_pj_pages) { fprintf(stderr, "[pj] [fail] no memory for the job's page records\n"); return 0; }
    for (uint32_t i = 0; i < (1u << 20); ++i) dpl_pj_tab[i] = dpl_pj_hole;
    for (uint32_t s = 0; s < g_srun; ++s) {                  /* the stack run: never diffed, never learned, never freed */
        dpl_pj_pages[s].kind = PJP_STACK; dpl_pj_pages[s].flagged = 1; dpl_pj_pages[s].vpage = g_slo + s;
        if (dpl_pj_plat.mark_written) dpl_pj_plat.mark_written(slot_off(s), 4096u);
    }
    g_nused = g_srun;
    g_cslot = 0xFFFFFFFFu;
#if defined(XH_HARNESS)
    if (!dpl_pj_mut && getenv("XH_PJ_MUT")) dpl_pj_mut = (uint32_t)atoi(getenv("XH_PJ_MUT"));   /* (v7) the driver's gates too */
#endif
    g_ready = 1;
    return 1;
}
void dpl_pj_reinit(void)
{
    if (g_forked) dpl_pj_reset();
    free(dpl_pj_pages);
    dpl_pj_pages = NULL;
    g_cslot = 0xFFFFFFFFu;
    g_ready = 0; g_ntouch = 0; g_nused = 0; g_npriv = 0; g_ndirty = 0; g_nlist = 0; dpl_pj_nlog = 0; dpl_pj_ntouched = 0;
    memset(&dpl_pj_st, 0, sizeof dpl_pj_st);
}

static uint32_t pool_alloc(void)
{
    if (g_nused >= dpl_pj_plat.pool_pages) pj_abort(g_nused, PJ_ABORT_POOL);
    if (dpl_pj_plat.mark_written) dpl_pj_plat.mark_written(slot_off(g_nused), 4096u);
    return g_nused++;
}
static int private_slot(uint32_t off, uint32_t *s)
{
    off &= ~DPL_PJ_PRIV;
    if (off - dpl_pj_plat.pool_off >= (dpl_pj_plat.pool_pages << 12)) return 0;
    *s = (off - dpl_pj_plat.pool_off) >> 12;
    return 1;
}
static void touched(uint32_t vp)
{
    if (g_ntouch >= PJ_TOUCH_MAX) pj_abort(vp, PJ_ABORT_POOL);
    g_touch_live[g_ntouch] = g_xpt[vp];
    g_touch[g_ntouch++] = vp;
}
/* make guest page vp private: a copy of what the job sees there now (a live page), in a new pool page; its aliases the
 * job mapped follow */
static uint32_t make_private(uint32_t vp, uint8_t kind)
{
    const uint32_t cur = dpl_pj_tab[vp] == dpl_pj_hole ? g_xpt[vp] : dpl_pj_tab[vp] & ~DPL_PJ_PRIV;
    const uint32_t s = pool_alloc(), off = slot_off(s);
    if (g_npriv >= PJ_PRIV_MAX) pj_abort(vp, PJ_ABORT_POOL);
    memcpy(g_xram + off, g_xram + cur, 4096u);
    pj_page *const p = &dpl_pj_pages[s];
    memset(p, 0, sizeof *p);
    p->kind = kind; p->vpage = vp; p->live_off = cur;
    g_priv[g_npriv++] = s;
    if (dpl_pj_tab[vp] == dpl_pj_hole) touched(vp);
    for (uint32_t i = 0; i < g_ntouch; ++i)
        if (g_touch_live[i] == cur && (dpl_pj_tab[g_touch[i]] & ~DPL_PJ_PRIV) == cur) dpl_pj_tab[g_touch[i]] = off;
    dpl_pj_tab[vp] = off;
    return off;
}
/* the first touch of guest page vp in this job (a page outside the learned set: the learned ones are mapped) */
static uint32_t first_touch(uint32_t vp)
{
    const uint32_t live = g_xpt[vp];
    ++dpl_pj_st.pg_touched;
    if (vp - g_slo < g_srun) { ++dpl_pj_st.pg_stack_outside; pj_abort(vp << 12, PJ_ABORT_STACK); }
    if (dpl_pj_plat.strict) pj_abort(vp << 12, PJ_ABORT_TRAP);   /* form (a): a page outside the learned set */
    if (live == dpl_pj_plat.trash_off) ++dpl_pj_st.pg_unmapped;
    else
        for (uint32_t k = 0; k < g_npriv; ++k)               /* an alias of a page the job made private */
            if (dpl_pj_pages[g_priv[k]].live_off == live) {
                touched(vp);
                return dpl_pj_tab[vp] = slot_off(g_priv[k]) | (dpl_pj_pages[g_priv[k]].flagged ? DPL_PJ_PRIV : 0u);
            }
    if (dpl_pj_plat.checked && live != dpl_pj_plat.trash_off) {   /* form (c): read-only image live, the rest copied */
        if (dpl_pj_plat.img_rw && vp - dpl_pj_plat.img_lo < dpl_pj_plat.img_n && !dpl_pj_plat.img_rw[vp - dpl_pj_plat.img_lo]) {
            ++dpl_pj_st.pg_ro;
            touched(vp);
            return dpl_pj_tab[vp] = live;
        }
        ++dpl_pj_st.pg_cold;
        return make_private(vp, PJP_COLD);               /* (listed as touched there; the entry without the flag) */
    }
    touched(vp);
    return dpl_pj_tab[vp] = live | (MUT(5) ? DPL_PJ_PRIV : 0u);   /* form (a*): read live, listed for the landing */
}
void *pj_rd_slow(uint32_t a, uint32_t n)
{
    uint32_t off = dpl_pj_tab[a >> 12];
    if (off == dpl_pj_hole) off = first_touch(a >> 12);
    off &= ~DPL_PJ_PRIV;
    if ((a & 0xFFFu) <= 0x1000u - n) return g_xram + off + (a & 0xFFFu);
    uint32_t off2 = dpl_pj_tab[(a >> 12) + 1u], s = 0u;          /* across a page: as v3 (one pointer while both are live) */
    if (off2 == dpl_pj_hole) off2 = first_touch((a >> 12) + 1u);
    off2 &= ~DPL_PJ_PRIV;
    ++dpl_pj_st.rd_cross;
    if (!private_slot(off, &s) && !private_slot(off2, &s)) return g_xram + off + (a & 0xFFFu);
    static uint8_t buf[16];
    const uint32_t k = 0x1000u - (a & 0xFFFu);
    memcpy(buf, g_xram + off + (a & 0xFFFu), k);
    memcpy(buf + k, g_xram + off2, n - k);
    return buf;
}
void *pj_wr_slow(uint32_t a, uint32_t n)
{
    const uint32_t vp = a >> 12;
    if ((a & 0xFFFu) > 0x1000u - n) { ++dpl_pj_st.wr_cross; pj_abort(a, PJ_ABORT_CROSS); }
    uint32_t off = dpl_pj_tab[vp], s = 0u;
    if (off == dpl_pj_hole) off = first_touch(vp);
    if (off & DPL_PJ_PRIV) return g_xram + (off - DPL_PJ_PRIV) + (a & 0xFFFu);
    if (!private_slot(off, &s)) { off = make_private(vp, PJP_COW); ++dpl_pj_st.pg_cow; private_slot(off, &s); }
    pj_page *const p = &dpl_pj_pages[s];                      /* the page's first store: its pristine copy, the flag */
    const uint32_t o = pool_alloc();
    dpl_pj_pages[o].kind = PJP_OLD;
    p->pristine_off = slot_off(o);
    memcpy(g_xram + p->pristine_off, g_xram + slot_off(s), 4096u);
    if (!(MUT(3) && p->kind == PJP_COW)) {
        if (g_ndirty >= PJ_PRIV_MAX) pj_abort(vp, PJ_ABORT_POOL);
        g_dirty[g_ndirty++] = s;
    }
    ++dpl_pj_st.pg_dirty;
    p->flagged = 1;
    for (uint32_t i = 0; i < g_ntouch; ++i)
        if (dpl_pj_tab[g_touch[i]] == slot_off(s)) dpl_pj_tab[g_touch[i]] = slot_off(s) | DPL_PJ_PRIV;
    return g_xram + slot_off(s) + (a & 0xFFFu);
}
void pj_abort(uint32_t target, uint32_t why)
{
    if (!dpl_pj_abort_target) dpl_pj_abort_target = target;
    ++dpl_pj_st.abort_by_why[why & 15u];
    if (!g_in_run) { fprintf(stderr, "[pj] [fail] an abort outside a run (why %u at %08X)\n", why, target); abort(); }
    longjmp(g_jb, (int)(why ? why : 15u));
}

int dpl_pj_fork(xctx *job, const xctx *c, const uint32_t *learned, uint32_t nlearned)
{
    if (!init()) return 0;
    uint64_t t0 = pj_now(), t1;
    if (g_forked) dpl_pj_reset();
    t1 = pj_now(); dpl_pj_st.us_reset += t1 - t0; t0 = t1;
    const uint32_t esp = c->r[4];
    const uint32_t whi = (esp + PJ_CALL_FRAME - 1u) >> 12;
    uint32_t wlo = (esp - DPL_PJ_STACK_WINDOW) >> 12;
    if (whi - g_slo >= g_srun) {
        fprintf(stderr, "[pj] [fail] the fork's esp %08X is outside the game stack\n", esp);
        return 0;
    }
    if (wlo < g_slo || wlo > whi) wlo = g_slo;
    *job = *c;
    job->xpt = dpl_pj_tab; job->preempt = 0x7FFFFFFF;
    (void)DPL_PJ_CTX_FIELDS(job);                             /* (not a dpl_par part: the copies' part hooks off) */
    if (!MUT(4)) job->stk_bias = slot_off(0) - dpl_pj_plat.stack_lo;   /* the job's stack accesses: into its run */
    dpl_pj_abort_target = 0; g_nlist = 0; dpl_pj_nlog = 0; dpl_pj_ntouched = 0;
    for (uint32_t vp = wlo; vp <= whi; ++vp) {                /* the stack window: core 0's pages into the stack run */
        memcpy(g_xram + slot_off(vp - g_slo), g_xram + g_xpt[vp], 4096u);
        if (vp - g_slo == g_cslot) g_cslot = 0xFFFFFFFFu;    /* (v7) a window page now: no canary there */
        touched(vp);
        dpl_pj_tab[vp] = slot_off(vp - g_slo) | DPL_PJ_PRIV;
    }
    t1 = pj_now(); dpl_pj_st.us_stack += t1 - t0; t0 = t1;
    g_canary = 0xFFFFFFFFu;
    if (wlo > g_slo) {
        g_canary = wlo - 1u - g_slo;
        if (g_canary == g_cslot && !MUT(8)) ++dpl_pj_st.canary_kept;   /* (v7) checked at the last job's end, untouched since */
        else { memcpy(g_xram + slot_off(g_canary), g_canary_page, 4096u); g_cslot = g_canary; }
    }
    t1 = pj_now(); dpl_pj_st.us_canary += t1 - t0; t0 = t1;
    g_budget0 = dpl_pj_left = dpl_pj_plat.budget > 0 ? dpl_pj_plat.budget : DPL_PJ_BUDGET;
    g_forked = 1; g_in_run = 1;
    int why = setjmp(g_jb);                                   /* (the learned copies may run out of pool) */
    if (!why && !MUT(6))
        for (uint32_t i = 0; i < nlearned; ++i) {             /* the learned set: copied now (the stack run never) */
            const uint32_t vp = learned[i] & 0xFFFFFu;
            if (vp - g_slo < g_srun || dpl_pj_tab[vp] != dpl_pj_hole) continue;
            make_private(vp, PJP_SNAP); ++dpl_pj_st.pg_learned;
        }
    g_in_run = 0;
    dpl_pj_st.us_learned += pj_now() - t0;
    ++dpl_pj_st.forks;
    if (why) { ++dpl_pj_st.aborts; return -why; }
    return 1;
}
void dpl_pj_push(xctx *job, uint32_t v)
{
    job->r[4] -= 4u;
    memcpy(g_xram + (uint32_t)(job->stk_bias + job->r[4]), &v, 4);   /* (the bias wraps: a 32-bit sum) */
}
uint32_t dpl_pj_peek32(uint32_t a)
{
    uint32_t off = dpl_pj_tab[a >> 12], v;
    off = off == dpl_pj_hole ? g_xpt[a >> 12] : off & ~DPL_PJ_PRIV;
    memcpy(&v, g_xram + off + (a & 0xFFFu), 4);
    return v;
}
int dpl_pj_run(xctx *job, void (*entry)(xctx *restrict c))
{
    if (!g_forked) return PJ_ABORT_NEVER;
    ++dpl_pj_st.runs;
    g_in_run = 1;
    const int why = setjmp(g_jb);
#if defined(XH_HARNESS)
    if (!why && MUT(7) && dpl_pj_st.runs % 8u == 1u)          /* (v7) the budget's gate: every 4th job's first entry spins */
        for (volatile uint32_t spin = 0;; ++spin) if (--dpl_pj_left < 0) pj_abort(0u, PJ_ABORT_BUDGET);
#endif
    if (!why) entry(job);
    g_in_run = 0;
    if (why) ++dpl_pj_st.aborts;
    return why;
}
int dpl_pj_finish(void)
{
    g_in_run = 1;
    const int why = setjmp(g_jb);
    if (!why) {
        if (g_budget0 - dpl_pj_left > (int32_t)dpl_pj_st.edges_max && dpl_pj_left >= 0)   /* (v7) */
            dpl_pj_st.edges_max = (uint32_t)(g_budget0 - dpl_pj_left);
        if (g_canary != 0xFFFFFFFFu && memcmp(g_xram + slot_off(g_canary), g_canary_page, 4096u)) {   /* deeper than the window: */
            g_cslot = 0xFFFFFFFFu;                            /* (v7) refilled at the next fork */
            const uint32_t *w = (const uint32_t *)(const void *)(g_xram + slot_off(g_canary));   /* the canary page written */
            for (unsigned i = 0; i < 1024u; ++i)
                if (w[i] != PJ_CANARY) pj_abort((g_slo + g_canary) << 12 | i << 2, PJ_ABORT_STACK);
        }
        for (uint32_t k = 0; k < g_ndirty; ++k) {             /* the log: each written page against its pristine copy */
            const pj_page *p = &dpl_pj_pages[g_dirty[k]];
            const uint32_t *sh = (const uint32_t *)(const void *)(g_xram + slot_off(g_dirty[k]));
            const uint32_t *pr = (const uint32_t *)(const void *)(g_xram + p->pristine_off);
            if (!memcmp(sh, pr, 4096u)) { ++dpl_pj_st.pg_same; continue; }   /* (v6) the whole page first: the port's page compare */
            for (uint32_t j = 0; j < 1024u; j += 8u) {
                uint32_t d = 0;
                for (uint32_t t = 0; t < 8u; ++t) d |= sh[j + t] ^ pr[j + t];
                if (!d) continue;
                for (uint32_t i = j; i < j + 8u; ++i)
                    if (sh[i] != pr[i]) {
                        if (g_nlist >= PJ_LIST_MAX) pj_abort(p->vpage, PJ_ABORT_POOL);
                        g_list[g_nlist].a = p->vpage << 12 | i << 2; g_list[g_nlist].base = pr[i]; g_list[g_nlist++].val = sh[i];
                    }
            }
        }
    }
    g_in_run = 0;
    if (why) { ++dpl_pj_st.aborts; return why; }
    dpl_pj_nlog = g_nlist; dpl_pj_st.dw_logged += g_nlist;
    g_ntvp = 0;                                               /* the driver's touched list: the stack run left out */
    for (uint32_t i = 0; i < g_ntouch; ++i) {
        const uint32_t vp = g_touch[i];
        if (vp - g_slo < g_srun) continue;
        g_tvp[g_ntvp] = vp; g_tw[g_ntvp++] = (uint8_t)((dpl_pj_tab[vp] & DPL_PJ_PRIV) != 0u);
    }
    dpl_pj_ntouched = g_ntvp;
    return 0;
}
static uint32_t g_chg[PJ_PRIV_MAX], g_nchg;
static uint8_t g_chg_cold[PJ_PRIV_MAX];
const uint32_t *dpl_pj_changed = g_chg;
const uint8_t *dpl_pj_changed_cold = g_chg_cold;
uint32_t dpl_pj_check(void)
{
    g_nchg = 0;
    for (uint32_t k = 0; k < g_npriv; ++k) {
        const pj_page *p = &dpl_pj_pages[g_priv[k]];
        if (p->kind != PJP_SNAP && p->kind != PJP_COLD) continue;
        const uint32_t ref = p->pristine_off ? p->pristine_off : slot_off(g_priv[k]);
        ++dpl_pj_st.pg_checked;
        if (!memcmp(g_xram + ref, g_xram + p->live_off, 4096u)) continue;
        ++dpl_pj_st.pg_changed;
        g_chg_cold[g_nchg] = p->kind == PJP_COLD;
        g_chg[g_nchg++] = p->vpage;
    }
    return g_nchg;
}
void dpl_pj_reset(void)
{
    g_nchg = 0;
    for (uint32_t i = 0; i < g_ntouch; ++i) dpl_pj_tab[g_touch[i]] = dpl_pj_hole;
    for (uint32_t s = g_srun; s < g_nused; ++s) dpl_pj_pages[s].kind = PJP_FREE;
    g_ntouch = 0; g_nused = g_srun; g_npriv = 0; g_ndirty = 0; g_nlist = 0;
    dpl_pj_nlog = 0; dpl_pj_ntouched = 0; g_forked = 0;
}
