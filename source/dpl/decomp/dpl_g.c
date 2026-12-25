/* dpl_g.c - group G's logging-mode runtime (src/dpl_g.h says what it does): the records (first-touch page copies with
 * their byte maps), the exposure log, the zone, the SetVolume queue, and the commit's check and lay. The driver -
 * recchain's - owns the scheduling: when a task forks, which worker runs it, when its slot commits it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dpl_g.h"

#if defined(XH_HARNESS)
/* harness self-test mutants only (XH_G_MUT=n): 1 the check always passes, 2 the lay skipped, 3 the zone's bytes read
 * unlogged (stale stack never validated), 4 a queued SetVolume's lVolume off by one, 5 dpl_g_rd32 reads live memory
 * (not the task's own writes, not logged) */
uint32_t dpl_g_mut;
#define MUT(k) (dpl_g_mut == (k))
#else
#define MUT(k) 0
#endif

/* the context fields a task clears (the port's copy-on-write snapshot and part mode are core 0's); a runtime without
 * them (experiments/recchain_t2's xctx) builds with -D'DPL_G_CTX_FIELDS(j)=((void)(j))' */
#ifndef DPL_G_CTX_FIELDS
#define DPL_G_CTX_FIELDS(j) ((j)->cow = 0, (j)->par = 0)
#endif

dpl_g_platform dpl_g_plat;
dpl_g_stats dpl_g_st;
uint32_t dpl_g_tab[1u << 20];
g_rec *dpl_g_rec;
int32_t dpl_g_left;
const dpl_g_ent *dpl_g_log;

enum { G_MAPPED_MAX = 8192u };
static int g_ready, g_in_run;
static uint8_t *g_pool;                       /* record k's private copy: g_pool + (k << 12) (k = 0 unused) */
static uint32_t g_nrec;                       /* the next free record (atomic: forks on core 0, runs on the worker) */
static dpl_g_ent *g_log;
static uint32_t g_nlog;                       /* (the worker's: runs append) */
static uint32_t *g_arena, g_arena_pages;      /* the running task's alias map: arena page -> its record */
static uint32_t g_mapped[G_MAPPED_MAX], g_nmapped;   /* the running task's mapped guest pages */
static uint32_t g_slo, g_spages;              /* the game stack's first page, its pages */
static dpl_g_task *g_cur;
static jmp_buf g_jb;
static uint8_t g_bounce[8][16];               /* reads across two pages whose copies are not adjacent */
static unsigned g_nb;
static const uint32_t g_bytes[16] = { 0u, 0xFFu, 0xFF00u, 0xFFFFu, 0xFF0000u, 0xFF00FFu, 0xFFFF00u, 0xFFFFFFu,
    0xFF000000u, 0xFF0000FFu, 0xFF00FF00u, 0xFF00FFFFu, 0xFFFF0000u, 0xFFFF00FFu, 0xFFFFFF00u, 0xFFFFFFFFu };

static int init(void)
{
    if (g_ready) return g_ready > 0;
    g_ready = -1;
    if (!dpl_g_plat.pool_pages) dpl_g_plat.pool_pages = 1024u;
    if (!dpl_g_plat.log_max) dpl_g_plat.log_max = 65536u;
    if (!dpl_g_plat.budget) dpl_g_plat.budget = 1 << 26;
    if (!dpl_g_plat.arena_bytes || (dpl_g_plat.stack_lo & 0xFFFu) || dpl_g_plat.stack_hi <= dpl_g_plat.stack_lo) {
        fprintf(stderr, "[g] [fail] the platform is not set up (arena %08X bytes, stack %08X..%08X)\n", dpl_g_plat.arena_bytes,
                dpl_g_plat.stack_lo, dpl_g_plat.stack_hi);
        return 0;
    }
    g_arena_pages = (dpl_g_plat.arena_bytes + 0xFFFu) >> 12;
    g_slo = dpl_g_plat.stack_lo >> 12;
    g_spages = (dpl_g_plat.stack_hi - dpl_g_plat.stack_lo + 0xFFFu) >> 12;
    dpl_g_rec = calloc(dpl_g_plat.pool_pages + 1u, sizeof *dpl_g_rec);
    g_pool = malloc((size_t)(dpl_g_plat.pool_pages + 1u) << 12);
    g_log = malloc((size_t)dpl_g_plat.log_max * sizeof *g_log);
    g_arena = calloc(g_arena_pages, sizeof *g_arena);
    if (!dpl_g_rec || !g_pool || !g_log || !g_arena) {
        fprintf(stderr, "[g] [fail] no memory for the records (%u pages), the log (%u) or the alias map (%u)\n",
                dpl_g_plat.pool_pages, dpl_g_plat.log_max, g_arena_pages);
        free(dpl_g_rec); free(g_pool); free(g_log); free(g_arena);
        dpl_g_rec = NULL; g_pool = NULL; g_log = NULL; g_arena = NULL;
        return 0;
    }
    for (uint32_t k = 0; k <= dpl_g_plat.pool_pages; ++k) dpl_g_rec[k].host = g_pool + ((size_t)k << 12);
    dpl_g_log = g_log;
    g_nrec = 1u; g_nlog = 0u;
    g_ready = 1;
    return 1;
}
void dpl_g_reinit(void)
{
    free(dpl_g_rec); free(g_pool); free(g_log); free(g_arena);
    dpl_g_rec = NULL; g_pool = NULL; g_log = NULL; g_arena = NULL; dpl_g_log = NULL;
    g_ready = 0; g_nrec = 1u; g_nlog = 0u;
    memset(&dpl_g_st, 0, sizeof dpl_g_st);
}
void dpl_g_reset(void)
{
    if (g_in_run) { fprintf(stderr, "[g] [fail] dpl_g_reset during a run: ignored\n"); return; }
    __atomic_store_n(&g_nrec, 1u, __ATOMIC_RELAXED);
    g_nlog = 0u;
}

__attribute__((noreturn)) void g_abort(uint32_t at, uint32_t why)
{
    if (!g_in_run) {
        fprintf(stderr, "[g] [fail] an abort outside a run (%08X, why %u)\n", at, why);
        abort();
    }
    g_cur->at = at;
    longjmp(g_jb, (int)why);
}
__attribute__((noreturn)) void g_xv_trap(xctx *c, uint32_t eip) { (void)c; g_abort(eip, G_ABORT_TRAP); }

/* n records at once (the zone's pages adjacent), or 0 */
static uint32_t rec_alloc(uint32_t n)
{
    const uint32_t k = __atomic_fetch_add(&g_nrec, n, __ATOMIC_RELAXED);
    if (k + n - 1u > dpl_g_plat.pool_pages) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        g_rec *const p = &dpl_g_rec[k + i];
        uint8_t *const h = p->host;
        memset(p, 0, sizeof *p);
        p->host = h; p->zhi = 0x1000u;
    }
    return k;
}
/* the record exactly at index want (the page after want - 1's: a pair kept adjacent), or 0 */
static uint32_t rec_alloc_at(uint32_t want)
{
    uint32_t exp = want;
    if (want > dpl_g_plat.pool_pages || !__atomic_compare_exchange_n(&g_nrec, &exp, want + 1u, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return 0;
    g_rec *const p = &dpl_g_rec[want];
    uint8_t *const h = p->host;
    memset(p, 0, sizeof *p);
    p->host = h; p->zhi = 0x1000u;
    return want;
}
static inline int rec_slow(const g_rec *p) { return p->stack && (p->zlo || p->zhi != 0x1000u); }

int dpl_g_fork(dpl_g_task *t, xctx *job, const xctx *c, uint32_t above)
{
    if (!init()) return 0;
    memset(t, 0, sizeof *t);
    *job = *c;
    DPL_G_CTX_FIELDS(job);
    t->xpt = c->xpt ? c->xpt : (const uint32_t *)g_xpt;
    t->esp = c->r[4];
    t->zone_top = c->r[4] + above;
    t->zone_lo = c->r[4] - DPL_G_ZONE;
    ++dpl_g_st.forks;
    if (t->zone_lo < dpl_g_plat.stack_lo || t->zone_top > dpl_g_plat.stack_hi || t->zone_lo > t->zone_top) {
        t->why = G_ABORT_STACK; t->at = c->r[4];
        return -G_ABORT_STACK;
    }
    const uint32_t v0 = t->zone_lo >> 12, v1 = (t->zone_top - 1u) >> 12;
    const uint32_t k0 = rec_alloc(v1 - v0 + 1u);
    if (!k0) { t->why = G_ABORT_POOL; return -G_ABORT_POOL; }
    for (uint32_t vp = v0; vp <= v1; ++vp) {                 /* the zone, copied now: core 0's stack below its esp */
        const uint32_t k = k0 + (vp - v0);
        g_rec *const p = &dpl_g_rec[k];
        p->vp = vp; p->live_off = t->xpt[vp]; p->stack = 1u;
        p->zlo = vp == v0 ? (t->zone_lo & 0xFFFu) : 0u;
        p->zhi = vp == v1 ? ((t->zone_top - 1u) & 0xFFFu) + 1u : 0x1000u;
        memcpy(p->host, (dpl_g_plat.copy_from && dpl_g_plat.copy_zone ? dpl_g_plat.copy_from : g_xram) + p->live_off, 0x1000u);
        p->next = t->rec_head; t->rec_head = k;
        ++t->npages;
    }
    __atomic_store_n(&t->state, (uint32_t)DPL_G_FORKED, __ATOMIC_RELEASE);
    return 1;
}
uint32_t dpl_g_fork_rd32(dpl_g_task *t, uint32_t a)
{
    uint8_t b[4];
    for (uint32_t i = 0; i < 4u; ++i) b[i] = g_xram[t->xpt[(a + i) >> 12] + ((a + i) & 0xFFFu)];
    uint32_t v;
    memcpy(&v, b, 4);
    if (t->nfrd < DPL_G_FORK_RD) { t->frd[t->nfrd][0] = a; t->frd[t->nfrd][1] = v; }
    ++t->nfrd;                                               /* (past DPL_G_FORK_RD: the check refuses the task) */
    return v;
}

static void map(uint32_t vp, uint32_t k)
{
    if (g_nmapped >= G_MAPPED_MAX) g_abort(vp << 12, G_ABORT_POOL);
    dpl_g_tab[vp] = k | (rec_slow(&dpl_g_rec[k]) ? G_SLOW : 0u);
    g_mapped[g_nmapped++] = vp;
}
/* the first touch of guest page vp in this run (the zone's pages are mapped at the run's start): its record - an
 * alias's, or a new copy of the live page (at index want when want != 0 and free: adjacent to the page before) */
static uint32_t first_touch(uint32_t vp, uint32_t want)
{
    if (vp - g_slo < g_spages) g_abort(vp << 12, G_ABORT_STACK);   /* the game stack outside the zone */
    const uint32_t live = g_cur->xpt[vp];
    if (live == dpl_g_plat.trash_off || (live & 0xFFFu) || (live >> 12) >= g_arena_pages) g_abort(vp << 12, G_ABORT_UNMAPPED);
    uint32_t k = g_arena[live >> 12];
    if (k) ++dpl_g_st.aliases;
    else {
        k = want ? rec_alloc_at(want) : 0u;
        if (!k) k = rec_alloc(1u);
        if (!k) g_abort(vp << 12, G_ABORT_POOL);
        g_rec *const p = &dpl_g_rec[k];
        p->vp = vp; p->live_off = live;
        memcpy(p->host, (dpl_g_plat.copy_from ? dpl_g_plat.copy_from : g_xram) + live, 0x1000u);
        p->next = g_cur->rec_head; g_cur->rec_head = k;
        g_arena[live >> 12] = k;
        ++g_cur->npages; ++dpl_g_st.pages;
    }
    map(vp, k);
    return dpl_g_tab[vp];
}
static inline void zone(const g_rec *p, uint32_t o, uint32_t n, uint32_t a)
{
    if (o < p->zlo || o + n > p->zhi) g_abort(a, G_ABORT_STACK);
}
static void expose(g_rec *p, uint32_t o, uint32_t n)
{
    const uint32_t end = o + n;
    for (uint32_t d = o & ~3u; d < end; d += 4u) {
        const uint32_t lo = d < o ? o - d : 0u, hi = end - d < 4u ? end - d : 4u;
        const uint32_t want = ((1u << hi) - 1u) & ~((1u << lo) - 1u);
        const uint32_t wi = d >> 6, sh = d & 63u;
        const uint32_t nw = want & ~(uint32_t)(((p->w[wi] | p->e[wi]) >> sh) & 0xFu);
        if (!nw) continue;
        p->e[wi] |= (uint64_t)nw << sh;
        if (MUT(3) && p->stack) continue;
        if (g_nlog >= dpl_g_plat.log_max) g_abort((p->vp << 12) | d, G_ABORT_LOG);
        dpl_g_ent *const x = &g_log[g_nlog++];
        x->a = (p->vp << 12) | d; x->off = p->live_off + d; x->mask = nw;
        memcpy(&x->val, p->host + d, 4);
        g_cur->nexposed += (uint32_t)__builtin_popcount(nw);
        ++dpl_g_st.exposed_dw;
    }
}
void g_expose(g_rec *p, uint32_t o, uint32_t n) { expose(p, o, n); }
static void mark_w(g_rec *p, uint32_t o, uint32_t n)
{
    g_cur->nwritten += n;
    while (n) {
        const uint32_t sh = o & 63u, k = n < 64u - sh ? n : 64u - sh;
        p->w[o >> 6] |= (k == 64u ? ~0ull : (1ull << k) - 1u) << sh;
        o += k; n -= k;
    }
}
/* the record of the page after a's (an access across a page end), adjacent to p's when it is touched first here */
static g_rec *next_rec(uint32_t a, const g_rec *p)
{
    uint32_t e = dpl_g_tab[(a >> 12) + 1u];
    if (!e) e = first_touch((a >> 12) + 1u, (uint32_t)(p - dpl_g_rec) + 1u);
    return &dpl_g_rec[e & ~G_SLOW];
}
void *g_rd_slow(uint32_t a, uint32_t n)
{
    if (dpl_g_left < 0) g_abort(a, G_ABORT_BUDGET);
    uint32_t e = dpl_g_tab[a >> 12];
    if (!e) e = first_touch(a >> 12, 0u);
    g_rec *const p = &dpl_g_rec[e & ~G_SLOW];
    const uint32_t o = a & 0xFFFu;
    if (o + n <= 0x1000u) {
        if (p->stack) zone(p, o, n, a);
        expose(p, o, n);
        return p->host + o;
    }
    g_rec *const q = next_rec(a, p);
    const uint32_t n1 = 0x1000u - o;
    if (p->stack) zone(p, o, n1, a);
    if (q->stack) zone(q, 0u, n - n1, a + n1);
    expose(p, o, n1);
    expose(q, 0u, n - n1);
    if (q->host == p->host + 0x1000u) return p->host + o;
    if (n > 16u) g_abort(a, G_ABORT_CROSS);
    ++dpl_g_st.bounce;
    uint8_t *const b = g_bounce[g_nb++ & 7u];               /* (the copies do not move: a snapshot of both parts) */
    memcpy(b, p->host + o, n1);
    memcpy(b + n1, q->host, n - n1);
    return b;
}
void *g_wr_slow(uint32_t a, uint32_t n)
{
    if (dpl_g_left < 0) g_abort(a, G_ABORT_BUDGET);
    uint32_t e = dpl_g_tab[a >> 12];
    if (!e) e = first_touch(a >> 12, 0u);
    g_rec *const p = &dpl_g_rec[e & ~G_SLOW];
    const uint32_t o = a & 0xFFFu;
    if (o + n <= 0x1000u) {
        if (p->stack) zone(p, o, n, a);
        mark_w(p, o, n);
        return p->host + o;
    }
    g_rec *const q = next_rec(a, p);
    const uint32_t n1 = 0x1000u - o;
    if (p->stack) zone(p, o, n1, a);
    if (q->stack) zone(q, 0u, n - n1, a + n1);
    if (q->host != p->host + 0x1000u) g_abort(a, G_ABORT_CROSS);   /* a store needs one pointer for both parts */
    mark_w(p, o, n1);
    mark_w(q, 0u, n - n1);
    return p->host + o;
}

int g_import(xctx *c, uint32_t addr)
{
    if (addr != 0x002A9991u) return 0;                       /* IDirectSoundStream_SetVolume: queued */
    dpl_g_task *const t = g_cur;
    if (t->nq >= DPL_G_QMAX) g_abort(addr, G_ABORT_QUEUE);
    const uint32_t E = c->r[4];
    uint32_t *const q = t->q[t->nq++];
    q[0] = E;
    q[1] = *(const xu32_u *)g_rd(E, 4u);                     /* the return address, pStream, lVolume: the task's own */
    q[2] = *(const xu32_u *)g_rd(E + 4u, 4u);                /* pushes (or exposed reads, then validated) */
    q[3] = *(const xu32_u *)g_rd(E + 8u, 4u);
    if (MUT(4)) q[3] += 1u;
    c->r[0] = 0u;                                             
    c->r[4] = E + 12u;
    ++dpl_g_st.queued;
    return 1;
}

/* one step of a task on the worker: its records mapped (the fork's zone, and for a continuation every page it touched
 * before; an alias of one finds it through the arena map), then the pushes and the call (job != NULL) or the driver's
 * read of a dword (job == NULL: *v), its records unmapped again. 0, or the abort reason (the task is then aborted) */
static int step(dpl_g_task *t, xctx *job, uint32_t target, const uint32_t *push, unsigned npush, uint32_t a, uint32_t *v)
{
    g_cur = t; g_nmapped = 0u; g_nb = 0u;
    dpl_g_left = t->left;
    const int why = setjmp(g_jb);
    if (!why) {
        g_in_run = 1;
        for (uint32_t k = t->rec_head; k; k = dpl_g_rec[k].next) {
            g_arena[dpl_g_rec[k].live_off >> 12] = k;
            if (!dpl_g_tab[dpl_g_rec[k].vp]) map(dpl_g_rec[k].vp, k);
        }
        if (job) {
            for (unsigned i = 0; i < npush; ++i) { job->r[4] -= 4u; *(xu32_u *)g_wr(job->r[4], 4u) = push[i]; }
            g_call(job, target);
        } else
            *v = *(const xu32_u *)g_rd(a, 4u);
    }
    g_in_run = 0;
    for (uint32_t i = 0; i < g_nmapped; ++i) dpl_g_tab[g_mapped[i]] = 0u;
    for (uint32_t k = t->rec_head; k; k = dpl_g_rec[k].next) g_arena[dpl_g_rec[k].live_off >> 12] = 0u;
    t->log_hi = g_nlog;
    t->left = dpl_g_left;
    if (why) {
        t->why = (uint32_t)why;
        ++dpl_g_st.aborts; ++dpl_g_st.abort_by_why[why & 15];
        __atomic_store_n(&t->state, (uint32_t)DPL_G_ABORTED, __ATOMIC_RELEASE);
        return why;
    }
    __atomic_store_n(&t->state, (uint32_t)DPL_G_RAN, __ATOMIC_RELEASE);
    return 0;
}
int dpl_g_run(dpl_g_task *t, xctx *job, uint32_t target, const uint32_t *push, unsigned npush)
{
    if (!init() || __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != DPL_G_FORKED) {
        fprintf(stderr, "[g] [fail] dpl_g_run of a task not forked (state %u)\n", t->state);
        return G_ABORT_NEVER;
    }
    t->log_lo = t->log_hi = g_nlog;
    t->left = dpl_g_plat.budget;
    ++dpl_g_st.runs;
    return step(t, job, target, push, npush, 0u, NULL);
}
/* a later step of a task that ran (its records, zone and log go on): its log must still be the last one written */
static int resumable(dpl_g_task *t, const char *what)
{
    if (!init() || __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != DPL_G_RAN) {
        fprintf(stderr, "[g] [fail] %s of a task that has not run (state %u)\n", what, t->state);
        return 0;
    }
    if (t->log_hi != g_nlog) {                               /* another task ran in between */
        t->why = G_ABORT_ORDER; t->at = 0u;
        ++dpl_g_st.aborts; ++dpl_g_st.abort_by_why[G_ABORT_ORDER];
        __atomic_store_n(&t->state, (uint32_t)DPL_G_ABORTED, __ATOMIC_RELEASE);
        return 0;
    }
    return 1;
}
int dpl_g_cont(dpl_g_task *t, xctx *job, uint32_t target, const uint32_t *push, unsigned npush)
{
    if (!resumable(t, "dpl_g_cont")) return t->why ? (int)t->why : G_ABORT_NEVER;
    ++dpl_g_st.conts;
    return step(t, job, target, push, npush, 0u, NULL);
}
uint32_t dpl_g_rd32(dpl_g_task *t, uint32_t a)
{
    uint32_t v = 0u;
    if (!resumable(t, "dpl_g_rd32")) return 0u;
    if (MUT(5)) {                                             /* (the mutant: live memory, not the task's view) */
        for (uint32_t i = 0; i < 4u; ++i) ((uint8_t *)&v)[i] = g_xram[t->xpt[(a + i) >> 12] + ((a + i) & 0xFFFu)];
        return v;
    }
    if (step(t, NULL, 0u, NULL, 0u, a, &v)) return 0u;
    return v;
}

int dpl_g_check(dpl_g_task *t, const xctx *c)
{
    int why = 0;
    ++dpl_g_st.checks;
    if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != DPL_G_RAN) { why = G_CONFLICT_STATE; t->at = 0u; }
    else if (c->r[4] != t->esp) { why = G_CONFLICT_ESP; t->at = c->r[4]; }
    else if (t->nfrd > DPL_G_FORK_RD) { why = G_CONFLICT_FORK_RD; t->at = 0u; }
    else {
        for (uint32_t i = 0; i < t->nfrd && !why; ++i) {
            const uint32_t a = t->frd[i][0];
            uint8_t b[4];
            for (uint32_t j = 0; j < 4u; ++j) b[j] = g_xram[t->xpt[(a + j) >> 12] + ((a + j) & 0xFFFu)];
            if (memcmp(b, &t->frd[i][1], 4)) { why = G_CONFLICT_FORK_RD; t->at = a; }
        }
        for (uint32_t k = t->rec_head; k && !why; k = dpl_g_rec[k].next)   /* the pages still where they were */
            if (t->xpt[dpl_g_rec[k].vp] != dpl_g_rec[k].live_off) { why = G_CONFLICT_MEM; t->at = dpl_g_rec[k].vp << 12; }
        for (uint32_t i = t->log_lo; i < t->log_hi && !why; ++i) {
            const dpl_g_ent *const x = &g_log[i];
            uint32_t live;
            memcpy(&live, g_xram + x->off, 4);
            if ((live ^ x->val) & g_bytes[x->mask]) { why = G_CONFLICT_MEM; t->at = x->a; }
        }
    }
    if (MUT(1)) why = 0;
    if (why) { ++dpl_g_st.conflicts; ++dpl_g_st.conflict_by_why[why & 7]; }
    return why;
}

void dpl_g_lay(dpl_g_task *t)
{
    void (*const mark)(uint32_t, uint32_t) = dpl_g_plat.mark_written;
    for (uint32_t k = t->rec_head; k && !MUT(2); k = dpl_g_rec[k].next) {
        const g_rec *const p = &dpl_g_rec[k];
        uint32_t full = 1u;                                   /* (v6, recchain) a page written in full: one page copy */
        for (uint32_t wi = 0; wi < 64u && full; ++wi) full = p->w[wi] == ~0ull;
        if (full) {
            memcpy(g_xram + p->live_off, p->host, 4096u);
            if (mark) mark(p->live_off, 4096u);
            dpl_g_st.laid_bytes += 4096u;
            continue;
        }
        for (uint32_t wi = 0; wi < 64u; ++wi) {
            uint64_t w = p->w[wi];
            const uint32_t base = wi << 6;
            while (w) {                                       /* each run of written bytes */
                const uint32_t b = (uint32_t)__builtin_ctzll(w);
                const uint64_t rest = ~(w >> b);
                const uint32_t len = rest ? (uint32_t)__builtin_ctzll(rest) : 64u - b;
                memcpy(g_xram + p->live_off + base + b, p->host + base + b, len);
                if (mark) mark(p->live_off + base + b, len);
                dpl_g_st.laid_bytes += len;
                w = len + b >= 64u ? 0u : w & ~(((1ull << len) - 1u) << b);
            }
        }
    }
    ++dpl_g_st.lays;
    __atomic_store_n(&t->state, (uint32_t)DPL_G_LAID, __ATOMIC_RELEASE);
}
void dpl_g_drop(dpl_g_task *t) { __atomic_store_n(&t->state, (uint32_t)DPL_G_FREE, __ATOMIC_RELEASE); }
/* (recchain 11-27, cop60 package 2; GROUP G refuses the police tick) 0x71E50's row acts at 60 Hz with cop60 / cop60eval
 * on (its hooked reads, cop60eval's second evaluation); G's logging-mode copy of 0x71E50 is the lift's. Then a G task's
 * call to it aborts (G_ABORT_COP60), the slot runs on core 0 through the row: G stays exact. Read once a call. */
extern int dpl_tick60, dpl_tick60_cops, dpl_tick60_copeval;   /* dpl_tick60_hle.c (package 1), dpl_recchain_police_hle.c (2) */
int dpl_g_cops_refuse(void) { return dpl_tick60 && (dpl_tick60_cops || dpl_tick60_copeval); }
