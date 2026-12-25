/* dpl_lod_wssplit.c - PH-32 S1 (Physics, 2026-12-17/18; STAGED results/ph32_s1_wssplit_1218; lod-area name, BA297):
 * the world step's per-body ground pass split over core 0 and one typed worker (results/debris_worldstep_ph32_1217,
 * ADD96 BA195; design experiments/p2_vjst/ph32/s1/DESIGN_S1.txt).
 *
 * The row of 0x12CB0 (the ground loop of one substep: for each body of the awake list, 0x1E3A0(body)). Switch
 * dpl_ws_split = 0 (default; menu "GROUND SPLIT"): the lift's loop, word for word - the same pushes, the same
 * iterator pop / push at [L+4], the same call frames. 1, and n >= dpl_ws_min bodies and the guard holds and a worker is
 * idle: HEAD / TAIL -
 *   - core 0 runs bodies [0, k) for real (unmarked) while the worker runs the HEADS of bodies [k, n) as part-mode
 *     copies (material_pm_gen.py, DPL_PART_MARKS): each on the worker's own guest stack, its query block private
 *     (dpl_pm_qres), its stack stores marked, its other stores logged for undo. A head ends at 0x1E3A0's call of
 *     0x1E1C0 (the contact answer, not copied: "contact owed", the part keeps the body's records and the context at
 *     the call) or at 0x1E3A0's return;
 *   - the join, core 0, bodies k .. n-1 in list order: a part body's marked stack bytes laid over the real stack
 *     (pointers into the part's stack / query block translated to the real stack / 0x337714), its query block laid at
 *     0x337714, then if a contact answer is owed: 0x1E1C0 run for real at the body's serial esp, and 0x1E3A0's
 * (the game's instructions are left out here)
 *     fallback, an overflow, a check failed) runs 0x1E3A0 for real at its slot.
 * So after the loop the real stack, 0x337714 and the registers are what the serial loop leaves (M7's W-SCREEN: code
 * after the loop reads 55-78 of these stack words a substep). No body's pass touches another body's words (ws32 on
 * snap16: body-body contacts are answered in the pairs walk, not here), so core 0's bodies and the worker's run at the
 * same time without a race; the gates prove it on real threads (XH_VJ_MODE=2 / XH_RT).
 *
 * NEEDS (all met, 12-18): xv_pm_DplWsPm1E3A0 and the pm callees (Material's src/dpl_material_pm_*.c), dpl_ground_n /
 * dpl_gq_part_* / dpl_ground_native (src/dpl_material_ground_hle.c, staged_gqpm rev 3), dpl_pm_gq / dpl_pm_lifted_hook
 * (src/dpl_material_entitypar.c), dpl_m6_ground / dpl_m6_q_on (M6's src/dpl_m6_ground.c): harness lod builds take them
 * as area extras (results/ph32_s1_wssplit_1218/harness, BA297 / BA302). Row: 0x12CB0 -> DplWs12CB0, stack_args 2. */
#include <setjmp.h>
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_partmarks.h"
/* the worker pool (xita_retail/dpl/dpl_par.h), declared here as the other src files do (the harness has no dpl_par.h) */
typedef void (*dpl_par_typed_fn)(struct xctx *wc, void *ctx, unsigned part, unsigned parts);
typedef struct { const struct xctx *wc; uint32_t stack_limit, stack_base, esp0; } dpl_par_part_t;
unsigned dpl_par_typed_workers(void);
int dpl_par_start_typed(unsigned wi, dpl_par_typed_fn fn, const struct xctx *c, void *ctx);
void dpl_par_typed_wait_on(unsigned wi);
int dpl_par_typed_busy(unsigned wi);
const dpl_par_part_t *dpl_par_part(unsigned part);
#include "dpl_ground_pm.h"

/* ---- switches and counters (exported ints: the menu's table and the [wssplit] 5 s line) ---- */
#ifndef WS_SPLIT_INIT
#define WS_SPLIT_INIT 0
#endif
int dpl_ws_split = WS_SPLIT_INIT;        /* 0: the serial loop (default) */
#ifndef WS_MIN_INIT
#define WS_MIN_INIT 8
#endif
int dpl_ws_min = WS_MIN_INIT;                    /* fewest bodies a substep worth a fork */
/* (BA289) the worker order's default lives here only: the initializer and the menu's "wsorder" choice 0 (dpl_menu.c reads
 * dpl_ws_order_dflt, never a literal), so they cannot drift apart; choice 1 = DPL_WS_ORDER_B (dpl_par2, core 1) */
#define DPL_WS_ORDER_DFLT 0x31
#define DPL_WS_ORDER_B 0x2
const int dpl_ws_order_dflt = DPL_WS_ORDER_DFLT, dpl_ws_order_b = DPL_WS_ORDER_B;
int dpl_ws_worker_order = DPL_WS_ORDER_DFLT;   /* typed workers tried, low nibble first (wi + 1); menu "wsorder" (BA287 leg arms A / B) */
uint32_t dpl_ws_forks, dpl_ws_bodies_part, dpl_ws_bodies_core0, dpl_ws_tails;
uint32_t dpl_ws_skip_small, dpl_ws_skip_guard, dpl_ws_skip_busy;
uint32_t dpl_ws_tb[5];                   /* take-backs by reason: WS_TB_* */
uint32_t dpl_ws_fail, dpl_ws_fail_first; /* [fail]: a check failed on a part body (it ran serially instead) */
uint32_t dpl_ws_gq_n[2], dpl_ws_gq_why[6];   /* the helper's ground queries (dpl_gq_part n[2] / why[6]), summed at the joins */
uint32_t dpl_ws_passes;                  /* (BA283) passes with the switch on */
uint32_t dpl_ws_w_fork[4], dpl_ws_w_busy[4];   /* per typed worker: forks it took, and the times it was tried and found busy */
uint32_t dpl_ws_start_fail;              /* dpl_par_start_typed refused a worker it had reported free (ran serially) */
uint32_t dpl_ws_fsp_odd;                 /* heads that ended with another x87 TOP than they began with (0 expected) */
enum { WS_TB_LIFTED, WS_TB_GROUND, WS_TB_UNDO, WS_TB_ROOM, WS_TB_CHECK };
#if defined(XH_HARNESS)
extern __thread uint32_t dpl_ground_n[2];  /* (as its definition: per thread in the harness) */
#else
extern uint32_t dpl_ground_n[2];
#endif        /* the ground native's counters (native / body): a joined head's native queries added */
extern int dpl_m6_ground, dpl_m6_q_on, dpl_ground_native;   /* M6's ground-ahead hook: no fork while it runs (A1, M6's review) */
extern int dpl_tick_mode;                /* src/dpl_ticksched_hle.c: 2 / 3 / 4 run the tick's batches on the tick thread */
extern void (*dpl_vehjob_log)(const char *line);   /* the port's logger (src/dpl_vehloop_par_hle.c; set by dpl_menu.c's constructor), safe from either thread */

/* ---- the shared hooks (Material's files; names as asked 12-17) ---- */
extern void (*dpl_pm_lifted_hook[4])(xctx *c, uint32_t addr, const char *what);
extern dpl_gq_part *dpl_pm_gq[4];
void xv_pm_DplWsPm1E3A0(xctx *c);          /* the pm copy's entry (material_pm_gen.py) */
void f_0001E3A0(xctx *c);
void f_0001E1C0(xctx *c);

#define WS_QRES 0x00337714u
#define WS_QRESN 0x24u
#define WS_Z 0x1000u                     /* a head's stack zone below its call (snap16: deepest 0x790) */
#define WS_CAN 0x40u                     /* canary below the zone */
#define WS_MAXB 64u                      /* bodies a part */
#define WS_BYTES 0x10000u
#define WS_RUNS 0x2000u
#define WS_UNDO 0x8000u
#define WS_RET 0x00012D00u               /* 0x1E3A0's return address in the loop */

typedef struct {
    uint32_t body, st;                   /* st: 0 not run, 1 head done (returned), 2 contact owed, 3 taken back / failed */
    uint32_t run0, nrun, byte0, nbyte;
    uint32_t r[8], df, fsp; uint16_t fcw, fsw;
    float xmm[8][4]; double fst[8]; uint64_t mm[8];
    uint8_t qres[WS_QRESN];              /* the part's query block at the end of the head */
    uint32_t nq;                         /* native queries the head ran (0: nothing of its block to lay) */
    int32_t pre;                         /* the head's X_PREEMPT checks on the worker (its context's budget used) */
    uint32_t tb_addr;
} ws_body;
typedef struct {
    uint32_t e, arg, ebp, edi, esi_rec;  /* the loop: entry esp, the pushed argument, ebp, edi, the iterator record */
    ws_body x87;                         /* core 0's x87 / MMX state at the fork (fsp, fsw, fcw, st, mm): the pool starts a part with
                                          * fsp 0 and TOP cleared (dpl_par.c: "the driver sets what the serial run would") */
    uint32_t n, k, call_esp;             /* call_esp: esp at 0x1E3A0's entry = e - 0x18 */
    uint32_t list_lo, list[WS_MAXB * 2];
    ws_body b[WS_MAXB];
    /* the part's state */
    dpl_gq_part gq;                      /* the part's ground-query state (Material's dpl_ground_pm.h) */
    jmp_buf jb; volatile int active; uint32_t abort_addr; int abort_tail;
    uint32_t call, lo, qb, nrun, nbyte;
    uint32_t runs[WS_RUNS]; uint8_t bytes[WS_BYTES];
    uint8_t bits[WS_Z / 8u + 8u], undo[WS_UNDO];
} ws_ctx;
static ws_ctx g_ws;

static void ws_fail(ws_body *b, uint32_t why)
{
    if (!__atomic_fetch_add(&dpl_ws_fail, 1u, __ATOMIC_RELAXED)) dpl_ws_fail_first = why;
    b->st = 3;
}

/* a call with no part-mode copy, on the part: at 0x1E1C0 (only 0x1E3A0 calls it) the head ends with the contact
 * owed; anything else takes the body back */
static void ws_lifted(xctx *c, uint32_t addr, const char *what)
{
    (void)what;
    ws_ctx *const x = &g_ws;
    if (!x->active) return;
    x->abort_addr = addr;
    x->abort_tail = addr == 0x0001E1C0u;
    (void)c;
    longjmp(x->jb, 1);
}

static void ws_take_back(xctx *c, uint32_t addr) { ws_lifted(c, addr, "ground"); }   /* the native's fallback: a take-back */

/* a pointer into the part's stack -> the real stack at the same offset from the call; into its query block ->
 * 0x337714 */
static uint32_t ws_map(const ws_ctx *x, uint32_t v)
{
    if (v - x->lo < WS_Z + 0x20u) return v - x->call + x->call_esp;
    if (v - x->qb < WS_QRESN) return WS_QRES + (v - x->qb);
    return v;
}

static void ws_save(ws_body *b, const xctx *c)
{
    memcpy(b->r, c->r, sizeof b->r); b->df = c->df; b->fsp = c->fsp; b->fcw = c->fcw; b->fsw = c->fsw;
    memcpy(b->xmm, c->xmm, sizeof b->xmm); memcpy(b->fst, c->st, sizeof b->fst); memcpy(b->mm, c->mm, sizeof b->mm);
}
static void ws_load(xctx *c, const ws_body *b, const ws_ctx *x)
{
    for (int i = 0; i < 8; ++i) c->r[i] = i == 4 ? c->r[4] : ws_map(x, b->r[i]);
    c->df = b->df; c->fsp = b->fsp; c->fcw = b->fcw; c->fsw = b->fsw;
    memcpy(c->xmm, b->xmm, sizeof b->xmm); memcpy(c->st, b->fst, sizeof b->fst); memcpy(c->mm, b->mm, sizeof b->mm);
}

/* the worker: heads of bodies [k, n) */
static void ws_part(xctx *restrict c, void *ctx, unsigned p, unsigned parts)
{
    DPL_LOCAL_BASES(c);
    ws_ctx *const x = ctx;
    const dpl_par_part_t *pp = dpl_par_part(p);
    (void)parts;
    x->nrun = x->nbyte = 0;
    if (!pp) { for (uint32_t j = x->k; j < x->n; ++j) x->b[j].st = 3; return; }
    const uint32_t call = ((pp->esp0 - WS_QRESN - 0x100u) & ~0xFFu) | (x->call_esp & 0xFFu);
    x->call = call; x->lo = call - WS_Z; x->qb = (call + 0x20u + 3u) & ~3u;
    dpl_pm_zone *const z = &dpl_pm_zones[c->par & 3u];
    z->lo = x->lo; z->n = WS_Z + 8u; z->bits = x->bits; z->undo = x->undo; z->undo_cap = WS_UNDO;
    dpl_gq_part_clear(&x->gq);
    x->gq.res = x->qb; x->gq.take_back = ws_take_back;
    dpl_pm_lifted_hook[c->par & 3u] = ws_lifted;
    dpl_pm_gq[c->par & 3u] = &x->gq;
    /* the x87 state serial body k starts with: core 0's at the fork (its bodies [0, k) are balanced: MSVC code leaves the
     * x87 stack as it found it at a call; a head that ends otherwise is counted, dpl_ws_fsp_odd) */
    c->fsp = x->x87.fsp; c->fsw = x->x87.fsw; c->fcw = x->x87.fcw; c->df = x->x87.df;
    memcpy(c->st, x->x87.fst, sizeof c->st); memcpy(c->mm, x->x87.mm, sizeof c->mm);
    uint32_t j = x->k;
    for (; j < x->n; ++j) {
        ws_body *const b = &x->b[j];
        ws_body in87;                   /* this head's entry x87 state: put back if it is taken back */
        in87.fsp = c->fsp; in87.fsw = c->fsw; in87.fcw = c->fcw; in87.df = c->df;
        memcpy(in87.fst, c->st, sizeof in87.fst); memcpy(in87.mm, c->mm, sizeof in87.mm);
        if (WS_BYTES - x->nbyte < WS_Z || WS_RUNS - x->nrun < WS_Z / 2u) break;   /* no room: the rest serially */
        const uint32_t fn_ = xv_cur_fn, nq0 = x->gq.n[0], np0 = x->gq.npre;
        const int32_t keep = c->preempt, pre0 = 0x40000000;   /* (a head never refills: its count is exact) */
        c->preempt = pre0;
        if (setjmp(x->jb)) {
            x->active = 0; xv_cur_fn = fn_;
            b->pre = pre0 - c->preempt + (int32_t)(x->gq.npre - np0); c->preempt = keep;   /* (+ the part native's counted checks) */
            if (x->abort_tail) { b->st = 2; ws_save(b, c); goto collect; }
            if (!dpl_pm_undo(z)) ws_fail(b, 1u << WS_TB_UNDO);
            c->fsp = in87.fsp; c->fsw = in87.fsw; c->fcw = in87.fcw; c->df = in87.df;
            memcpy(c->st, in87.fst, sizeof c->st); memcpy(c->mm, in87.mm, sizeof c->mm);
            b->st = 3; b->tb_addr = x->abort_addr;
            __atomic_fetch_add(&dpl_ws_tb[x->abort_addr == 0x0018BDE0u ? WS_TB_GROUND : WS_TB_LIFTED], 1u, __ATOMIC_RELAXED);
            continue;
        }
        /* the loop's call, 0x12CF2 .. 0x12CFB: ebx the body, edx ebp, the argument pushed, the return address */
        c->r[0] = x->list_lo + 4u * j; c->r[3] = b->body; c->r[2] = x->ebp; c->r[1] = x->arg;
        c->r[5] = x->ebp; c->r[6] = x->esi_rec; c->r[7] = x->edi;
        c->r[4] = call;
        X_W32(call) = WS_RET; X_W32(call + 4u) = x->arg;   /* (marked by the copy? no: the driver's own stores - laid too: same words) */
        for (uint32_t o = 0; o < WS_CAN; o += 4u) X_W32(x->lo - WS_CAN + o) = 0xA5C3A5C3u ^ o;
        dpl_pm_begin(z);
        x->active = 1;
        xv_cur_fn = 0x80000000u | 0x0001E3A0u;
        xv_pm_DplWsPm1E3A0(c);
        xv_cur_fn = fn_;
        x->active = 0;
        b->pre = pre0 - c->preempt + (int32_t)(x->gq.npre - np0); c->preempt = keep;
        b->st = 1; ws_save(b, c);
        if (c->fsp != in87.fsp) __atomic_fetch_add(&dpl_ws_fsp_odd, 1u, __ATOMIC_RELAXED);
        if (c->r[4] != call + 8u || c->r[5] != x->ebp || c->r[6] != x->esi_rec || c->r[7] != x->edi) ws_fail(b, 1u << WS_TB_CHECK);
    collect:
        for (uint32_t o = 0; o < WS_CAN; o += 4u) if (X_M32(x->lo - WS_CAN + o) != (0xA5C3A5C3u ^ o)) { ws_fail(b, 1u << WS_TB_CHECK); break; }
        b->nq = x->gq.n[0] - nq0;
        if (b->nq) x_guest_read(b->qres, x->qb, WS_QRESN);
        dpl_pm_rec r = { 0, 0, WS_RUNS - x->nrun, WS_BYTES - x->nbyte, x->runs + x->nrun, x->bytes + x->nbyte };
        if (!dpl_pm_collect(z, &r)) { b->st = 3; __atomic_fetch_add(&dpl_ws_tb[WS_TB_ROOM], 1u, __ATOMIC_RELAXED); dpl_pm_undo(z); break; }
        uint32_t bo = 0;                                 /* stack words that point into the zone / the query block */
        for (uint32_t i = 0; i < r.nrun; ++i) {
            const uint32_t o = r.run[i] >> 16, len = (r.run[i] & 0xFFFFu) + 1u;
            for (uint32_t q = (4u - ((x->lo + o) & 3u)) & 3u; q + 4u <= len; q += 4u) {
                uint32_t v; memcpy(&v, r.byte + bo + q, 4);
                const uint32_t m = ws_map(x, v);
                if (m != v) memcpy(r.byte + bo + q, &m, 4);
            }
            bo += len;
        }
        b->run0 = x->nrun; b->nrun = r.nrun; b->byte0 = x->nbyte; b->nbyte = r.nbyte;
        x->nrun += r.nrun; x->nbyte += r.nbyte;
    }
    for (; j < x->n; ++j) if (!x->b[j].st) x->b[j].st = 3;
    dpl_pm_lifted_hook[c->par & 3u] = 0;
    dpl_pm_gq[c->par & 3u] = 0;
}

/* one body for real on the game's context, as the loop calls it */
#if defined(XH_HARNESS)
/* (harness only: t_lod_ws.c's per-body preempt log - the checks each body costs core 0, serial or joined; kind 0 serial, 1 joined, 2 joined with its contact tail) */
void (*dpl_ws_dbg_pre)(uint32_t body, int32_t n, int kind);
#define WS_DBG(body, p0, k) do { if (dpl_ws_dbg_pre) dpl_ws_dbg_pre((body), (p0) - c->preempt, (k)); } while (0)
#else
#define WS_DBG(body, p0, k) ((void)(p0))
#endif
static void ws_serial(xctx *restrict c, const ws_ctx *x, uint32_t body, uint32_t cursor)
{
    DPL_LOCAL_BASES(c);
    /* as ssa.py's form of 0x12CFB: the return address and the argument in the frame, esp at the return address */
    DPL_SW32(x->e - 0x18u) = WS_RET; DPL_SW32(x->e - 0x14u) = x->arg;
    c->r[0] = cursor; c->r[1] = x->arg; c->r[2] = x->ebp; c->r[3] = body;
    c->r[4] = x->e - 0x18u;
    f_0001E3A0(c);                                       /* ret 4: esp back to e - 0x10 */
}

/* the join of a part body: its records over the real stack, its block at 0x337714, the contact answer if owed */
static void ws_join(xctx *restrict c, ws_ctx *x, ws_body *b)
{
    DPL_LOCAL_BASES(c);
    dpl_pm_rec r = { b->nrun, b->nbyte, 0, 0, x->runs + b->run0, x->bytes + b->byte0 };
    /* the head's X_PREEMPT checks, on core 0 as serial makes them (M4-18: the exact count), BEFORE its records are laid
     * and with esp below the whole zone: a device preempt callback pushes under c->r[4] (RULINGS_1211_ADD88), so it
     * must not land on words the lay is about to put back */
    c->r[4] = x->call_esp - WS_Z - WS_CAN - 0x100u;
    for (int32_t k = 0; k < b->pre; ++k) X_PREEMPT();
    dpl_pm_apply(x->call_esp - WS_Z, &r);
    if (b->nq) x_guest_write(WS_QRES, b->qres, WS_QRESN);   /* (its last query's block: what serial leaves) */
    const uint32_t esp_after = x->e - 0x10u;             /* 0x1E3A0's ret 4 */
    if (b->st == 2) {
        ++dpl_ws_tails;
        /* the part saved its context at the guard: esp at the return address 0x1E407 (a marked stack word, laid above) */
        ws_load(c, b, x);
        c->r[4] = b->r[4] - x->call + x->call_esp;
        f_0001E1C0(c);
         
        c->r[6] = X_M32(c->r[4]);
        c->r[4] = esp_after;
    } else {
        ws_load(c, b, x);
        c->r[4] = esp_after;
    }
}

/* THE GAME THREAD ONLY (regen-43 addendum, 2026-12-18): dpl_par_start_typed tests and sets its worker's busy word with no
 * lock, for the game thread alone (dpl_par.c). In tick modes 2 / 3 / 4 the world step runs on the tick thread, whose context
 * has par 0, beside core 0's own starts; a part running a step (par) starts nothing either. So no fork in either case (the
 * pass is serial, counted in dpl_ws_skip_guard; mode 4 keeps its overlap), and one line the first time it happens. */
static int ws_off_thread(const xctx *c)
{
    const int tick = dpl_tick_mode >= 2;
    if (!tick && !c->par) return 0;
    static int said;
    if (!said && dpl_vehjob_log) {           /* (no logger yet: said at the next refused pass) */
        said = 1;
        dpl_vehjob_log(tick ? "[wssplit] GROUND SPLIT is on, but the tick runs on the tick thread (tick mode 2-4): every pass stays serial (skips: guard)"
                            : "[wssplit] GROUND SPLIT is on, but a world step runs inside a worker's part: its passes stay serial (skips: guard)");
    }
    return 1;
}

void xv_hle_DplWs12CB0(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    ws_ctx *const x = &g_ws;
    const uint32_t e = c->r[4];
    /* 0x12CB0 .. 0x12CD8: the pushes, the iterator record popped, the cursor */
    DPL_SW32(e - 4u) = c->r[3]; DPL_SW32(e - 8u) = c->r[5];
    const uint32_t ebp = DPL_SM32(e + 8u);
    DPL_SW32(e - 0xCu) = c->r[6]; DPL_SW32(e - 0x10u) = c->r[7];
    const uint32_t edi = c->r[1];
    const uint32_t L = X_M32(c->r[0] + 8u), S = X_M32(L + 4u);
    const uint32_t top = X_M32(S + 8u) - 1u;
    X_W32(S + 8u) = top;
    const uint32_t it = X_M32(X_M32(S + 0xCu) + top * 4u);
    X_W32(it) = L;
    X_W32(it + 4u) = X_M32(L + 0x24u) - 4u;
    const uint32_t arg = DPL_SM32(e + 4u);
    const uint32_t first = X_M32(L + 0x24u), end = X_M32(L + 0x10u), n = (end - first) / 4u;
    x->e = e; x->list_lo = first; x->arg = arg; x->ebp = ebp; x->edi = edi; x->esi_rec = it; x->n = n;
    int fork = 0; unsigned wi = 0;
    if (dpl_ws_split) ++dpl_ws_passes;
    if (dpl_ws_split && n >= (uint32_t)dpl_ws_min && n <= WS_MAXB) {
        /* (dpl_ground_native 0: serial queries run the generated rows, whose X_PREEMPT count is not the part native's) */
        if (ws_off_thread(c) || dpl_m6_ground || dpl_m6_q_on || !dpl_ground_native) ++dpl_ws_skip_guard;
        else {
            for (unsigned t = (unsigned)dpl_ws_worker_order; t; t >>= 4)
                if ((t & 0xFu) && (t & 0xFu) <= dpl_par_typed_workers()) {
                    if (dpl_par_typed_busy((t & 0xFu) - 1u)) { ++dpl_ws_w_busy[((t & 0xFu) - 1u) & 3u]; continue; }
                    wi = (t & 0xFu) - 1u; fork = 1; break;
                }
            if (!fork) ++dpl_ws_skip_busy;
        }
    } else if (dpl_ws_split) ++dpl_ws_skip_small;
    if (fork) {
        x->k = n / 2u;
        x->call_esp = e - 0x18u;
        for (uint32_t j = 0; j < n; ++j) { x->b[j].body = X_M32(first + 4u * j); x->b[j].st = 0; }
        c->r[5] = ebp; c->r[6] = it; c->r[7] = edi;
        ws_save(&x->x87, c);
        if (!dpl_par_start_typed(wi, ws_part, c, x)) { fork = 0; ++dpl_ws_start_fail; }
        else { ++dpl_ws_forks; ++dpl_ws_w_fork[wi & 3u]; }
    }
    /* core 0: the loop as the lift runs it, over [0, k) when forked */
    uint32_t j = 0;
    const uint32_t k = fork ? x->k : n;
    for (; j < k; ++j) {
        X_W32(it + 4u) = first + 4u * j;
        c->r[5] = ebp; c->r[6] = it; c->r[7] = edi;
        { const int32_t p0_ = c->preempt; ws_serial(c, x, X_M32(first + 4u * j), first + 4u * j); WS_DBG(X_M32(first + 4u * j), p0_, 0); }
        if (fork) ++dpl_ws_bodies_core0;
        c->r[4] = e - 0x10u;
        X_PREEMPT();                                     /* the lift's check at the back edge 0x12D00 (exact count) */
    }
    if (fork) {
        dpl_par_typed_wait_on(wi);
        for (; j < n; ++j) {
            ws_body *const b = &x->b[j];
            X_W32(it + 4u) = first + 4u * j;
            c->r[5] = ebp; c->r[6] = it; c->r[7] = edi;
            const int32_t p0_ = c->preempt;
            if (b->st == 1 || b->st == 2) { ws_join(c, x, b); ++dpl_ws_bodies_part; dpl_ground_n[0] += b->nq; WS_DBG(b->body, p0_, b->st); }
            else { ws_serial(c, x, b->body, first + 4u * j); WS_DBG(b->body, p0_, 0); }
            c->r[4] = e - 0x10u;
            X_PREEMPT();
        }
    }
    /* the grid records' walker words the part wrote: its last values (the query never reads them back; the gates
     * check no contact answer in the join reads them) */
    if (fork) {
        dpl_gq_part_lay(c, &x->gq);
        /* Material's part-query counts, summed over forks for the menu's [wssplit] line (the part clears them at each fork) */
        dpl_ws_gq_n[0] += x->gq.n[0]; dpl_ws_gq_n[1] += x->gq.n[1];
        for (int k = 0; k < 6; ++k) dpl_ws_gq_why[k] += x->gq.why[k];
    }
    /* 0x12CE0 .. 0x12D1B: the cursor at the end, the iterator record pushed back, the pops, ret 8 */
    X_W32(it + 4u) = end;
    X_W32(X_M32(S + 0xCu) + X_M32(S + 8u) * 4u) = it;
    X_W32(S + 8u) = X_M32(S + 8u) + 1u;
    c->r[0] = S; c->r[1] = X_M32(S + 8u); c->r[2] = X_M32(S + 0xCu);   /* 0x12D02 .. : eax S, ecx the count, edx the records */
    c->r[7] = DPL_SM32(e - 0x10u); c->r[6] = DPL_SM32(e - 0xCu); c->r[5] = DPL_SM32(e - 8u); c->r[3] = DPL_SM32(e - 4u);
    c->r[4] = e + 4u + 8u;
}
