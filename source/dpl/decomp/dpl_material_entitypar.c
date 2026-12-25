/* dpl_material_entitypar.c - the entity slot loop 0x22B120..0x22B155 (in 0x22B0B0) on typed parts (M1 fork-join).
 * Material, 2026-10-23. By hand. results/entity_par_design.txt (the screen; the coordinator's decision (a): part-mode
 * stack marks, dpl_guest.h's DPL_PART_MARKS section and dpl_partmarks.h).
 *
 * dpl_entity_loop(c): the loop, c at 0x22B120 (ebx the entity manager M = [0x339C10] - 4); returns with c as the loop
 * leaves it at 0x22B155. The switch dpl_entity_par 0: the serial loop (each slot's update [vt+0x3C] through xv_call,
 * as the lift). 1, with typed workers and EP_MIN+ part entities, the parallel form:
 *   1. the fork, on the game's context: the slots read into an array, each entity classified from its own fields with
 *      the update's own float operations: CHAIN when its partner's step is due (P+0x2C8 + [0x2E88A0] > [0x2F6E70]), its
 *      heavy phase is (E+0x4DC + [0x2FCBA8] >= [0x2FCB3C]), its partner's controller has the message 0x2F to send
 * (the game's instructions are left out here)
 *      the entity's, or its partner is another part entity's; else PART;
 *   2. dpl_par_run_typed: the PART entities in contiguous slot chunks, each part on its private context and stack.
 *      Its mark zone [call - EP_Z, call + 8 + EP_QBN): the stack below the update's call (not a copy of the loop's:
 *      no part entity's output depends on a stale word there - EntParPoison), the call's two words, and its
 *      world-query block (private copies of the grid list
 *      [0x3399E0], its records and the result block 0x337714: the query's shared scratch; dpl_pm_world_query below).
 *      Per entity the loop's own call (ecx the entity, edx its vtable, push 0, return 0x22B142) to the part-mode copy
 *      of DplEntityUpdate (dpl_material_pm_entity.c: every store marks its bytes); its xmm lanes, x87 slots and the
 *      x87 status word's condition codes sentinels before it, fsw's top field 0 (a compare ORs the top into that field,
 *      as the lift's x87_com: the field accumulates, so a part entity's own bits are ORed in at the join); after it,
 *      its marked bytes (pointers into its zone translated: its stack's to the real stack's, its query block's to the
 *      real scratch) and the units it wrote (edx, lanes, slots, the condition codes, its top-field bits);
 *   3. the join, on the game's context: the loop itself, slot by slot. A PART entity's update is its record laid over
 *      the real stack and the real query scratch, and its units over the context; a CHAIN entity's (or a part entity a
 *      part did not run) is the real update through xv_call. In slot order: each chain entity reads the stack, the
 *      scratch and the units as the serial loop leaves them, and the loop ends with the serial loop's dead stack,
 *      scratch and registers.
 * What the screen established (t_material_t5.c, private): the part entities share nothing with the others but the
 * query's scratch (no read after another entity's write); the chain reads the stack the earlier updates left (so the
 * records, in order). This driver's gates (t_material_entitypar.c): nothing a part entity outputs depends on its
 * stack's stale words (its stack poisoned at the fork: EntParPoison), the deepest byte a part entity wrote is 0x500
 * below its call (the canary below EP_Z fails a deeper one).
 * FALLBACK: a part entity that calls a function with no part-mode copy (unmarked code would leave its stack history
 * inexact) is taken back on its part at that call (dpl_pm_lifted -> longjmp): its stores outside the zone undone from
 * the zone's undo log (dpl_partmarks.h), its query block put back, nothing recorded; the join runs it serially at its
 * slot, on the real stack, before the next chain entity. Counted in dpl_entpar_fallbacks (the first address in
 * dpl_entpar_fallback_first) and logged once per address through dpl_entpar_log (the port sets it):
 * "[fail] [entpar] lifted 0xX in a part ...". The other [fail] counter: dpl_entity_par_fail (a part entity whose checks
 * failed, or a fallback whose undo log overflowed; the first reasons in dpl_entity_par_fail_first: EP_F* bits). */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_partmarks.h"
#include "dpl_ground_pm.h"
#if defined(XH_HARNESS)             /* XH_EP_DEBUG=1: the join's slots */
#include <stdio.h>
#include <stdlib.h>
#define EP_DBG(...) do { if (getenv("XH_EP_DEBUG")) printf(__VA_ARGS__); } while (0)
#else
#define EP_DBG(...) do { } while (0)
#endif

int dpl_entity_par = 0;                  /* the switch: 0 the serial loop, 1 the parallel form; menu "ENTITY PAR" */
uint32_t dpl_entity_par_runs;            /* loops run in the parallel form */
uint32_t dpl_entity_par_serial;          /* loops run serially with the switch on (too few part entities, no workers) */
uint32_t dpl_entity_par_parted;          /* entities a part ran */
uint32_t dpl_entity_par_chained;         /* entities the join ran (chain, or a part entity no part ran) */
uint32_t dpl_entpar_fallbacks;           /* [fail] part entities that met a call with no part-mode copy: taken back on the part
                                            (its stores undone) and run serially in the join, at their slot */
uint32_t dpl_entpar_fallback_first;      /*        the first such call's address */
uint32_t dpl_entity_par_fail;            /* [fail] part entities whose checks failed (their records applied anyway), or a
                                            fallback whose undo log overflowed (EP_FUNDO: its stores not all taken back) */
uint32_t dpl_entity_par_fail_first;      /*        the first one's EP_F* bits */
uint32_t dpl_entity_par_depth;           /* statistics: the deepest byte a part entity wrote below its call (EP_Z sizes it) */
uint32_t dpl_entity_par_rec_bytes, dpl_entity_par_rec_runs;   /* statistics: the largest record (EP_BYTES / EP_RUNS) */
uint32_t dpl_entity_par_undo_bytes;      /* statistics: the largest undo log of a part entity (EP_UNDO) */
void (*dpl_entpar_log)(const char *line);   /* the port's log (set by the port: "[fail] [entpar] ..." once per address) */
#if defined(XH_HARNESS)
int dpl_entity_par_slip;                 /* the harness only: a deliberate slip (its self-test mutants): 1 no stack records,
                                            2 no query records, 3 no lane / slot composition, 4 no pointer translation,
                                            5 two part entities' records swapped, 6 no edx, 9 a fallback without its
                                            undo; instruments (not mutants):
                                            7 the part stacks poisoned below the call, 8 no x87 sentinels (the fork's
                                            slots and fsw: how the top field's accumulation was found) */
#define EP_SLIP(n) (dpl_entity_par_slip == (n))
#else
#define EP_SLIP(n) 0
#endif

/* the port's typed parts (xita_retail/dpl/dpl_par.h; the harness: tests/t_par.c) */
typedef void (*dpl_par_typed_fn)(xctx *wc, void *ctx, unsigned part, unsigned parts);
typedef struct { const xctx *wc; uint32_t stack_limit, stack_base, esp0; } dpl_par_part_t;
unsigned dpl_par_typed_workers(void);
void dpl_par_run_typed(dpl_par_typed_fn fn, const xctx *c, void *ctx, unsigned parts);
const dpl_par_part_t *dpl_par_part(unsigned part);

void xv_call(xctx *c, uint32_t target);
void xv_pm_DplEntityUpdate(xctx *c);                                    /* dpl_material_pm_entity.c */
void dpl_pm_world_query_into(xctx *c, uint32_t list, uint32_t result);  /* dpl_material_pm_queryinto.c */
void xv_hle_DplWorldQuery(xctx *c);

#define EP_MIN 2u                        /* part entities the parallel form needs */
#define EP_MAXE 64u                      /* slots */
#define EP_PARTS 3u                      /* DPL_PAR_MAX */
#define EP_VT 0x002F76C8u                /* the entity's vtable */
#define EP_RET 0x0022B142u               /* the loop's return address */
#define EP_Z 0x2000u                     /* the stack below the update's call a part marks (the gates' deepest: 0x500) */
#define EP_CAN 0x200u                    /* a canary below the zone: a part entity deeper than EP_Z fails its checks */
#define EP_QLIST 0x003399E0u             /* the world query's grid list ([this]: 0x2C bytes, records at +4, count +0x28) */
#define EP_QRES 0x00337714u              /* its result block */
#define EP_QRESN 0x28u
#define EP_QRECS 9u                      /* records the list holds */
#define EP_QREC0 0x30u                   /* the query block: list copy, records (0x60 each), result */
#define EP_QRES0 (EP_QREC0 + 0x60u * EP_QRECS)
#define EP_QBN 0x3C0u
#define EP_ZN (EP_Z + 8u + EP_QBN)       /* <= 0x10000 (dpl_pm_rec's 16-bit offsets) */
#define EP_RUNS 0x1400u                  /* a part's record buffers: room is checked for an entity's worst case (EP_ZN / 2 + 1 */
#define EP_BYTES 0x8000u                 /* runs, EP_ZN bytes), the gates' largest record is 680 bytes in 18 runs: ~29 a part */
#define EP_XSENT 0x7FA5E000u             /* | lane: an xmm lane before a part entity (a signalling NaN: no SSE result) */
#define EP_SSENT 0x7FF4A5A5A5A5A500ull   /* | slot: an x87 slot before it (a signalling NaN: no x87 result) */
#define EP_CCSENT 0x4100u                /* the condition codes before it: C3 | C0, which neither a compare nor fxam sets */
#define EP_UNDO 0x4000u                  /* a part entity's undo log (its stores outside the zone, old bytes; the gates'
                                            largest: 1,064 bytes) */

enum { EP_FESP = 1, EP_FREGS = 2, EP_FX87 = 4, EP_FDEEP = 8, EP_FROOM = 16, EP_FMAP = 32, EP_FDF = 64, EP_FMM = 128,
       EP_FUNDO = 256 };

typedef struct {
    uint32_t slot, E, P;
    uint8_t cls, done, fallback;         /* cls: 0 an empty slot, 1 part, 2 chain; done: a part ran it; fallback: a part
                                            took it back (fb_addr: the call it met) */
    uint32_t fb_addr;
    uint8_t part, ccw, topw;             /* its part; it wrote the condition codes; its top-field bits (ORed in) */
    uint16_t sw;                         /* the x87 slots it wrote (physical) */
    uint32_t run0, nrun, byte0, nbyte;   /* its record in its part's buffers */
    uint32_t edx, xw, fail;
    uint32_t xv[32];
    double sv[8];
    uint16_t fsw;
} ep_ent;
typedef struct {
    jmp_buf jb;                          /* the entity in progress: dpl_pm_lifted takes it back from here */
    volatile int active;
    volatile uint32_t abort_addr;
    uint32_t runs[EP_RUNS];
    uint8_t bytes[EP_BYTES];
    uint8_t bits[EP_ZN / 8u + 1u];
    uint8_t undo[EP_UNDO];
    uint8_t qbsave[EP_QBN];              /* the query block before the entity (put back when it is taken back) */
    uint32_t maxu;
#if defined(XH_HARNESS)
    uint8_t img[EP_Z];                   /* (the poison instrument's fill) */
#endif
    uint32_t nrun, nbyte, call, lo, qb, first, end, depth, maxb, maxr;
} ep_part_t;
typedef struct {
    uint32_t M, esi, n, call_esp, ebp, list, nrec, rec[EP_QRECS], npe, parts;
    uint32_t pe[EP_MAXE];                /* the part entities' slot indices, in slot order */
    ep_ent e[EP_MAXE];
    uint32_t fsp, fcw, fsw, df;
    double st[8];
    uint64_t mm[8];
} ep_ctx;
static ep_ctx g_ep;
static ep_part_t g_ep_part[EP_PARTS];

static void ep_failed(ep_ent *e, uint32_t why)
{
    if (!e->fail && !__atomic_fetch_add(&dpl_entity_par_fail, 1u, __ATOMIC_RELAXED)) dpl_entity_par_fail_first = why;
    e->fail |= why;
}
/* a function the part-mode copies do not have, called on a part (dpl_material_pm_guards.c): unmarked code would leave
 * the entity's stack history (and maybe its result) inexact, so its part takes the entity back (ep_part) and the join
 * runs it serially. Not on an entity part (no driver run in progress): it returns, and the guard runs the function. */
/* PH-32 S1 (12-17): other drivers' parts. A driver sets its part's slot (c->par & 3) while the part runs and clears it after:
 *   dpl_pm_lifted_hook   what a guard / an uncopied indirect call does in that part (take back, or the driver's own stop); need not return
 *   dpl_pm_gq            the part's ground query state: dpl_pm_world_query runs the native's part form on it (dpl_ground_pm.h)
 * An unset slot: entity par's behaviour, as before. */
void (*dpl_pm_lifted_hook[4])(xctx *c, uint32_t addr, const char *what);
dpl_gq_part *dpl_pm_gq[4];
void dpl_pm_lifted(xctx *c, uint32_t addr, const char *what)
{
    if (c->par) {
        void (*const h)(xctx *, uint32_t, const char *) = dpl_pm_lifted_hook[c->par & 3u];
        if (h) { h(c, addr, what); return; }
    }
    (void)what;
    if (c->par) {
        ep_part_t *const q = &g_ep_part[(c->par - 1u) % EP_PARTS];
        if (q->active) { q->abort_addr = addr; longjmp(q->jb, 1); }
    }
}
/* the world query 0x18BDE0 in a part-mode copy: on the part's own list, records and result block */
void dpl_pm_world_query(xctx *c)
{
    if (!c->par) { xv_hle_DplWorldQuery(c); return; }
    dpl_gq_part *const g = dpl_pm_gq[c->par & 3u];
    if (g) { dpl_ground_pm(c, g); return; }
    const ep_part_t *q = &g_ep_part[(c->par - 1u) % EP_PARTS];
    dpl_pm_world_query_into(c, q->qb, q->qb + EP_QRES0);
}

/* the chain's predicate (results/entity_par_design.txt): the update's own float operations on the entity's fields */
static int ep_chain(xctx *restrict c, uint32_t E, uint32_t P)
{
    DPL_LOCAL_BASES(c);
    const float acc = X_MF32(P + 0x2C8u), dt = X_MF32(0x002E88A0u), per = X_MF32(0x002F6E70u);
    const float hv = X_MF32(E + 0x4DCu), hk = X_MF32(0x002FCBA8u), hl = X_MF32(0x002FCB3Cu);
    const float a2 = acc + dt, h2 = hv + hk;
    if ((a2 > per) || (h2 >= hl)) return 1;
    const uint32_t K = X_M32(P + 0x244u);
    if (!K || X_M32(X_M32(K) + 0x138u) != 0x00216210u) return 1;
    return X_M32(K + 0x52Cu) != 0;
}

/* a pointer into the part's zone -> what it stands for: its stack (a frame's address, a saved ebp) the real stack at the
 * same offset from the call, its query block the real scratch (else v; *bad when it is in an unused part) */
static uint32_t ep_map(const ep_ctx *x, const ep_part_t *q, uint32_t v, int *bad)
{
    if (v - q->lo < EP_Z + 8u) return v - q->call + x->call_esp;
    const uint32_t o = v - q->qb;
    if (o >= EP_QBN) return v;
    if (o < EP_QREC0) return x->list + o;
    if (o < EP_QRES0) {
        const uint32_t i = (o - EP_QREC0) / 0x60u;
        if (i < x->nrec) return x->rec[i] + (o - EP_QREC0) % 0x60u;
    } else if (o - EP_QRES0 < EP_QRESN) return EP_QRES + (o - EP_QRES0);
    *bad = 1;
    return v;
}

static void ep_part(xctx *restrict c, void *ctx, unsigned p, unsigned parts)
{
    DPL_LOCAL_BASES(c);
    ep_ctx *const x = ctx;
    ep_part_t *const q = &g_ep_part[p];
    const dpl_par_part_t *pp = dpl_par_part(p);
    (void)parts;
    q->nrun = q->nbyte = q->depth = q->maxb = q->maxr = q->maxu = 0;
    q->active = 0;
    if (!pp) return;
     
    const uint32_t call = ((pp->esp0 - EP_QBN - 8u - 0x100u) & ~0xFFu) | (x->call_esp & 0xFFu);
    if (call - EP_Z - EP_CAN - 0x1000u < pp->stack_limit || call - EP_Z - EP_CAN - 0x1000u > call) return;
    q->call = call; q->lo = call - EP_Z; q->qb = call + 8u;
#if defined(XH_HARNESS)
    if (EP_SLIP(7)) {                                 /* (the instrument EntParPoison: the stack below the call poisoned) */
        for (uint32_t o = 0; o < EP_Z; ++o) q->img[o] = (uint8_t)(0x5Bu ^ o * 0x2Du);
        x_guest_write(q->lo, q->img, EP_Z);
    }
#endif
    {
        uint8_t blk[EP_QBN];
        memset(blk, 0, sizeof blk);
        x_guest_read(blk, x->list, 0x2Cu);
        for (uint32_t i = 0; i < x->nrec; ++i) {
            const uint32_t r = q->qb + EP_QREC0 + 0x60u * i;
            memcpy(blk + 4u + 4u * i, &r, 4);
            x_guest_read(blk + EP_QREC0 + 0x60u * i, x->rec[i], 0x60u);
        }
        x_guest_read(blk + EP_QRES0, EP_QRES, EP_QRESN);
        x_guest_write(q->qb, blk, EP_QBN);
    }
    dpl_pm_zone *const z = &dpl_pm_zones[c->par & 3u];
    z->lo = q->lo; z->n = EP_ZN; z->bits = q->bits; z->undo = q->undo; z->undo_cap = EP_UNDO;
    for (uint32_t k = q->first; k < q->end; ++k) {
        if (EP_BYTES - q->nbyte < EP_ZN || EP_RUNS - q->nrun < EP_ZN / 2u + 1u) break;   /* no room: the rest in the join */
        ep_ent *const e = &x->e[x->pe[k]];
        x_guest_read(q->qbsave, q->qb, EP_QBN);
        const uint32_t fn_ = xv_cur_fn;
        if (setjmp(q->jb)) {
            /* taken back: a call with no part-mode copy (dpl_pm_lifted). Its stores outside the zone undone, the query
             * block as it was, nothing recorded: the join runs it serially at its slot */
            q->active = 0;
            xv_cur_fn = fn_;
            if (!EP_SLIP(9) && !dpl_pm_undo(z)) ep_failed(e, EP_FUNDO);
            x_guest_write(q->qb, q->qbsave, EP_QBN);   /* (defensive: every query writes its scratch before reading
                                                         it, so no later one reads what this left - not observable) */
            e->fallback = 1; e->fb_addr = q->abort_addr;
            continue;
        }
        /* the loop's call: 0x22B135 .. 0x22B13F */
        c->r[0] = x->n * 3u; c->r[1] = e->E; c->r[2] = X_M32(e->E); c->r[3] = x->M;
        c->r[5] = x->ebp; c->r[6] = x->esi; c->r[7] = e->slot;
        X_FLAGS(XK_LOGIC, 0, 0, c->r[1], 32);
        c->r[4] = call;
        X_W32(call) = EP_RET;
        X_W32(call + 4u) = 0u;
        for (uint32_t l = 0; l < 32u; ++l) { const uint32_t v = EP_XSENT | l; memcpy(&c->xmm[l / 4u][l % 4u], &v, 4); }
        for (uint32_t s = 0; s < 8u; ++s) { const uint64_t v = EP_SSENT | s; memcpy(&c->st[s], &v, 8); }
        if (EP_SLIP(8)) memcpy(c->st, x->st, sizeof c->st);
        c->fsp = x->fsp; c->fcw = (uint16_t)x->fcw; c->df = x->df;
        c->fsw = (uint16_t)((x->fsw & ~0x7F00u) | EP_CCSENT);   /* (the top field 0: the update's own bits after it) */
        if (EP_SLIP(8)) c->fsw = (uint16_t)x->fsw;
        memcpy(c->mm, x->mm, sizeof c->mm);
        for (uint32_t o = 0; o < EP_CAN; o += 4u) X_W32(q->lo - EP_CAN + o) = 0xA5C3A5C3u ^ o;
        dpl_pm_begin(z);
        EP_DBG("  EPD part %u slot %u in: fsp %u fsw %04X\n", p, x->pe[k], c->fsp, c->fsw);
        q->active = 1;
        xv_cur_fn = 0x80000000u | 0x00222B90u;
        xv_pm_DplEntityUpdate(c);
        xv_cur_fn = fn_;
        q->active = 0;
        if (z->undo_n > q->maxu) q->maxu = z->undo_n;
        EP_DBG("  EPD part %u slot %u out: fsp %u fsw %04X\n", p, x->pe[k], c->fsp, c->fsw);
        /* the checks: the callee-saved registers, the return, the x87 stack, the depth */
        if (c->r[4] != call + 8u) ep_failed(e, EP_FESP);
        if (c->r[3] != x->M || c->r[5] != x->ebp || c->r[6] != x->esi || c->r[7] != e->slot) ep_failed(e, EP_FREGS);
        if (c->fsp != x->fsp || c->fcw != x->fcw || (c->fsw & 0x80FFu) != (x->fsw & 0x80FFu)) ep_failed(e, EP_FX87);
        if (c->df != x->df) ep_failed(e, EP_FDF);
        if (memcmp(c->mm, x->mm, sizeof c->mm)) ep_failed(e, EP_FMM);
        for (uint32_t o = 0; o < EP_CAN; o += 4u) if (X_M32(q->lo - EP_CAN + o) != (0xA5C3A5C3u ^ o)) { ep_failed(e, EP_FDEEP); break; }
        dpl_pm_rec r = { 0, 0, EP_RUNS - q->nrun, EP_BYTES - q->nbyte, q->runs + q->nrun, q->bytes + q->nbyte };
        if (!dpl_pm_collect(z, &r)) { ep_failed(e, EP_FROOM); break; }
        /* pointers into the zone the update left in the stack (aligned words): the real stack's / scratch's */
        if (!EP_SLIP(4)) {
            uint32_t b = 0;
            int bad = 0;
            for (uint32_t i = 0; i < r.nrun; ++i) {
                const uint32_t o = r.run[i] >> 16, len = (r.run[i] & 0xFFFFu) + 1u;
                for (uint32_t j = (4u - ((q->lo + o) & 3u)) & 3u; j + 4u <= len && o + j + 4u <= EP_Z + 8u; j += 4u) {
                    uint32_t v;
                    memcpy(&v, r.byte + b + j, 4);
                    const uint32_t m = ep_map(x, q, v, &bad);
                    if (m != v) memcpy(r.byte + b + j, &m, 4);
                }
                b += len;
            }
            if (bad) ep_failed(e, EP_FMAP);
        }
        e->run0 = q->nrun; e->nrun = r.nrun; e->byte0 = q->nbyte; e->nbyte = r.nbyte;
        q->nrun += r.nrun; q->nbyte += r.nbyte;
        if (r.nrun && (r.run[0] >> 16) < EP_Z && EP_Z - (r.run[0] >> 16) > q->depth) q->depth = EP_Z - (r.run[0] >> 16);
        if (r.nbyte > q->maxb) q->maxb = r.nbyte;
        if (r.nrun > q->maxr) q->maxr = r.nrun;
        { int bad = 0; e->edx = ep_map(x, q, c->r[2], &bad); if (bad) ep_failed(e, EP_FMAP); }
        e->xw = 0;
        for (uint32_t l = 0; l < 32u; ++l) {
            uint32_t v;
            memcpy(&v, &c->xmm[l / 4u][l % 4u], 4);
            if (v != (EP_XSENT | l)) { e->xw |= 1u << l; e->xv[l] = v; }
        }
        e->sw = 0;
        for (uint32_t s = 0; s < 8u; ++s) {
            uint64_t v;
            memcpy(&v, &c->st[s], 8);
            if (v != (EP_SSENT | s)) { e->sw = (uint16_t)(e->sw | 1u << s); e->sv[s] = c->st[s]; }
        }
        e->fsw = c->fsw;
        e->ccw = (c->fsw & 0x4700u) != EP_CCSENT;
        e->topw = (uint8_t)(c->fsw >> 11 & 7u);
        e->part = (uint8_t)p;
        e->done = 1;
    }
    z->n = 0; z->undo = NULL; z->undo_cap = z->undo_n = 0;
}

/* a part entity's record over the real stack (zone base lo) and the real query scratch */
static void ep_apply(xctx *restrict c, const ep_ctx *x, const ep_part_t *q, ep_ent *e, uint32_t lo)
{
    DPL_LOCAL_BASES(c);
    const uint8_t *b = q->bytes + e->byte0;
    for (uint32_t i = 0; i < e->nrun; ++i) {
        uint32_t o = q->runs[e->run0 + i] >> 16, len = (q->runs[e->run0 + i] & 0xFFFFu) + 1u;
        while (len) {
            uint32_t a = 0, n = len;
            if (o < EP_Z + 8u) {
                if (n > EP_Z + 8u - o) n = EP_Z + 8u - o;
                if (!EP_SLIP(1)) a = lo + o;
            } else {
                const uint32_t qo = o - (EP_Z + 8u);
                if (qo < EP_QREC0) { if (n > EP_QREC0 - qo) n = EP_QREC0 - qo; a = x->list + qo; }
                else if (qo < EP_QRES0) {
                    const uint32_t ri = (qo - EP_QREC0) / 0x60u, ro = (qo - EP_QREC0) % 0x60u;
                    if (n > 0x60u - ro) n = 0x60u - ro;
                    if (ri < x->nrec) a = x->rec[ri] + ro; else ep_failed(e, EP_FMAP);
                } else if (qo - EP_QRES0 < EP_QRESN) {
                    if (n > EP_QRESN - (qo - EP_QRES0)) n = EP_QRESN - (qo - EP_QRES0);
                    a = EP_QRES + (qo - EP_QRES0);
                } else ep_failed(e, EP_FMAP);
                if (EP_SLIP(2)) a = 0;
            }
            if (a) x_guest_write(a, b, n);
            b += n; o += n; len -= n;
        }
    }
    (void)xram_; (void)xpt_;
}

/* a part entity its part took back, run serially here: counted, and logged once per address (the join: core 0) */
static void ep_fell_back(const ep_ent *e)
{
    static uint32_t logged[32];
    static unsigned nlogged;
    if (!dpl_entpar_fallbacks++) dpl_entpar_fallback_first = e->fb_addr;
    for (unsigned i = 0; i < nlogged; ++i) if (logged[i] == e->fb_addr) return;
    if (nlogged < 32u) logged[nlogged++] = e->fb_addr;
    if (dpl_entpar_log) {
        char line[160];
        snprintf(line, sizeof line, "[fail] [entpar] lifted 0x%08X in a part (entity %08X): run serially in the join%s\n",
                 e->fb_addr, e->E, e->fail & EP_FUNDO ? " - its undo log overflowed: inexact" : "");
        dpl_entpar_log(line);
    }
}

/* the loop's body for the slot at edi (0x22B135 .. 0x22B153); a part entity's update is its record */
static void ep_iter(xctx *restrict c, ep_ctx *x, int par)
{
    DPL_LOCAL_BASES(c);
    c->r[1] = X_M32(c->r[7]);
    X_FLAGS(XK_LOGIC, 0, 0, c->r[1], 32);
    if (c->r[1]) {
        c->r[2] = X_M32(c->r[1]);
        X_PUSH32(0x0u);
        X_PUSH32(EP_RET);
        const uint32_t i = (c->r[7] - c->r[6]) / 12u;
        ep_ent *const e = par && c->r[7] - c->r[6] < 12u * x->n ? &x->e[i] : NULL;
        if (e && e->cls == 1u && e->done && e->E == c->r[1]) {
            ep_apply(c, x, &g_ep_part[e->part], e, c->r[4] - EP_Z);
            c->r[4] += 8u;
            if (!EP_SLIP(6)) c->r[2] = e->edx;
            if (!EP_SLIP(3)) {
                for (uint32_t l = 0; l < 32u; ++l) if (e->xw >> l & 1u) memcpy(&c->xmm[l / 4u][l % 4u], &e->xv[l], 4);
                for (uint32_t s = 0; s < 8u; ++s) if (e->sw >> s & 1u) c->st[s] = e->sv[s];
                if (e->ccw) c->fsw = (uint16_t)((c->fsw & ~0x4700u) | (e->fsw & 0x4700u));
                c->fsw = (uint16_t)(c->fsw | (uint32_t)e->topw << 11);
            }
            ++dpl_entity_par_parted;
            EP_DBG("  EPD join slot %u part %u: fsw %04X (out %04X cc %u top %u) fsp %u\n", i, e->part, c->fsw, e->fsw, e->ccw, e->topw, c->fsp);
        } else {
            if (e && e->fallback) ep_fell_back(e);
            xv_call(c, X_M32(c->r[2] + 0x3Cu));
            if (par) ++dpl_entity_par_chained;
            EP_DBG("  EPD join slot %u chain: fsw %04X fsp %u\n", i, c->fsw, c->fsp);
        }
    }
    c->r[0] = X_M32(c->r[6] + 0x180u);
    c->r[0] = c->r[0] + c->r[0] * 2u;
    c->r[7] += 0xCu;
    c->r[1] = c->r[6] + c->r[0] * 4u;
    { const uint32_t a_ = c->r[7], b_ = c->r[1]; X_FLAGS(XK_SUB, a_, b_, (uint32_t)(a_ - b_), 32); }
}
static void ep_loop(xctx *restrict c, ep_ctx *x, int par)
{
    DPL_LOCAL_BASES(c);
    c->r[0] = X_M32(c->r[3] + 0x190u);
    c->r[6] = c->r[3] + 0x10u;
    c->r[0] = c->r[0] + c->r[0] * 2u;
    c->r[7] = c->r[6];
    c->r[1] = c->r[6] + c->r[0] * 4u;
    { const uint32_t a_ = c->r[7], b_ = c->r[1]; X_FLAGS(XK_SUB, a_, b_, (uint32_t)(a_ - b_), 32); }
    if (XF_Z(c)) return;
    for (;;) {
        ep_iter(c, x, par);
        if (XF_Z(c)) break;
        X_PREEMPT();
    }
}

/* the fork: the slots, the classes, the parts' chunks; 0 when the loop should run serially */
static int ep_fork(xctx *restrict c, ep_ctx *x)
{
    DPL_LOCAL_BASES(c);
    const unsigned workers = dpl_par_typed_workers();
    if (!workers) return 0;
    x->M = c->r[3]; x->esi = x->M + 0x10u; x->n = X_M32(x->M + 0x190u);
    if (x->n < EP_MIN || x->n > EP_MAXE) return 0;
    x->call_esp = c->r[4] - 8u; x->ebp = c->r[5];
    x->list = X_M32(EP_QLIST);
    x->nrec = x->list ? X_M32(x->list + 0x28u) : 0u;
    if (!x->list || x->nrec > EP_QRECS) return 0;
    for (uint32_t i = 0; i < x->nrec; ++i) x->rec[i] = X_M32(x->list + 4u + 4u * i);
    x->npe = 0;
    for (uint32_t i = 0; i < x->n; ++i) {
        ep_ent *const e = &x->e[i];
        e->slot = x->esi + 12u * i; e->E = X_M32(e->slot); e->done = 0; e->fallback = 0; e->fail = 0; e->nrun = e->nbyte = 0;
        if (!e->E) { e->cls = 0; continue; }
        e->cls = 2u;
        if (X_M32(e->E) != EP_VT) continue;
        e->P = X_M32(e->E + 0x2Cu);
        if (!e->P || ep_chain(c, e->E, e->P)) continue;
        int shared = 0;
        for (uint32_t k = 0; k < x->npe; ++k) if (x->e[x->pe[k]].P == e->P) { shared = 1; x->e[x->pe[k]].cls = 2u; }
        if (shared) continue;
        e->cls = 1u;
        x->pe[x->npe++] = i;
    }
    { uint32_t m = 0; for (uint32_t k = 0; k < x->npe; ++k) if (x->e[x->pe[k]].cls == 1u) x->pe[m++] = x->pe[k]; x->npe = m; }
    if (x->npe < EP_MIN) return 0;
    x->parts = 1u + workers;
    if (x->parts > EP_PARTS) x->parts = EP_PARTS;
    if (x->parts > x->npe) x->parts = x->npe;
    for (uint32_t p = 0; p < x->parts; ++p) {
        g_ep_part[p].first = x->npe * p / x->parts;
        g_ep_part[p].end = x->npe * (p + 1u) / x->parts;
    }
    x->fsp = c->fsp; x->fcw = c->fcw; x->fsw = c->fsw; x->df = c->df;
    memcpy(x->st, c->st, sizeof x->st);
    memcpy(x->mm, c->mm, sizeof x->mm);
    return 1;
}

void dpl_entity_loop(xctx *restrict c)
{
    ep_ctx *const x = &g_ep;
    if (!dpl_entity_par) { ep_loop(c, x, 0); return; }
    if (!ep_fork(c, x)) { ++dpl_entity_par_serial; ep_loop(c, x, 0); return; }
    ++dpl_entity_par_runs;
    dpl_par_run_typed(ep_part, c, x, x->parts);
    if (EP_SLIP(5) && x->npe > 1u) {                 /* (a slip: the first two part entities' records swapped) */
        ep_ent t = x->e[x->pe[0]], *a = &x->e[x->pe[0]], *b = &x->e[x->pe[1]];
        a->run0 = b->run0; a->nrun = b->nrun; a->byte0 = b->byte0; a->nbyte = b->nbyte; a->part = b->part;
        b->run0 = t.run0; b->nrun = t.nrun; b->byte0 = t.byte0; b->nbyte = t.nbyte; b->part = t.part;
    }
    for (uint32_t p = 0; p < x->parts; ++p) {
        const ep_part_t *q = &g_ep_part[p];
        if (q->depth > dpl_entity_par_depth) dpl_entity_par_depth = q->depth;
        if (q->maxb > dpl_entity_par_rec_bytes) dpl_entity_par_rec_bytes = q->maxb;
        if (q->maxr > dpl_entity_par_rec_runs) dpl_entity_par_rec_runs = q->maxr;
        if (q->maxu > dpl_entity_par_undo_bytes) dpl_entity_par_undo_bytes = q->maxu;
    }
    ep_loop(c, x, 1);
}
