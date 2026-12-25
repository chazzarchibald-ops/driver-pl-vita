/* dpl_vehloop_par_hle.c (recchain, 2026-10-23): the vehicle manager's listed cars on typed parts - the vehicle loop
 * off core 0, stage 1 (results/vehloop_par_design.txt, results/vehloop_step1.txt).
 *
 * DplVehiclesTimed (0x18B8B0's C, dpl_frame_hle.c) calls dpl_vehpar_listed in its unchecked path, after the player car,
 * in place of the loop `for each listed vehicle: v->update(&ctx)` (0x18AA00, 8-byte list entries: distance, vehicle).
 * With dpl_veh_par on and the frame eligible it runs that loop as a fork-join on dpl_par_run_typed and returns 1; else
 * it returns 0 and the caller runs the loop as today.
 *
 * Phase 1, the parts (cars distributed over 1 + workers parts, list order kept inside a part): each part's cars update
 * on the part's own guest stack with the argument pointing at the PART's copy of the 0x290-byte context (taken at the
 * fork; 0x18AA00 stores the argument in [car+21Ch], and the walk reaches the context only through it). Its ring adds
 * land in a private ring by the COUNT TRICK: the copy's count (+A4) starts at m = (R - [0x310A20]) / 70h for a ring R
 * at the bottom of the part's stack with R = [0x310A20] (mod 70h), so the walk's own `entry = [0x310A20] + count * 70h`
 * is R + (count - m) * 70h and the count never equals 40h (no part flushes). Three calls are queued instead of run, by
 * their rows' part-mode entries (the part's context has par != 0):
 *   - the direct draw 0x251A20 (DplRec251A20): the draw object, the call's esp and instance pointer relative to the car's
 *     entry esp, the instance's 0xB0 bytes (what the draw reads: 0x70 and 0xA0 fail), the part's adds so far; then
 * (the game's instructions are left out here)
 *   - the matrix cache 0x12590 (DplMatCache): a dummy matrix, the key and the call's esp logged - for the add just
 *     reserved (0x14540 called from 0x18A51C) or for the next draw (from 0x18A25A);
 *   - the light sample 0x1A8750 (DplLightSample2): nothing written, the next draw marked with the call's esp, point and
 *     local.
 * The walk uses those two results only to fill the instance / ring entry (0x18A1C0: the rep movsd copies, 0x1A8AF0's
 * copy into the instance, the fade blend), so a part writes no shared memory but its cars' [car+21Ch] - which is why
 * any car can be taken back: a SERIAL car runs in phase 2 at its place in the list, for real.
 * Phase 2, the caller (core 0), car by car in list order: a serial car's update as the loop runs it; a part's car: its
 * ring adds up to each draw's count - each into the real ring with the real count (only the words 0x18A505.. fills:
 * +00..+3C, +50..+64), a real flush (ctx+A0's vtbl+34h, 0x18A4D0's sequence) when the count reaches 40h, the logged
 * matrix lookup into the entry - then the draw: the frame copied to its serial address (pointer translated), the logged
 * matrix lookup, the light sample (0x1A8AF0's copy) and 0x18A1C0's fade blend on it, the draw object's vtbl+28h at the
 * draw's serial esp; after the car's last draw its remaining adds. The two caches' rows run here for real in serial
 * order, so they end as serially.
 * The join: every car's [car+21Ch] = the real context; ctx+A8..+B7 = the last car with state >= 0 (0x4ACC0's vec4, all
 * four lanes); ctx+A4 is phase 2's real count; eax / ecx / edx = the last car's return values.
 *
 * The dead stack: phase 2 writes the guest stack only where the serial loop writes it - the draws and the deferred
 * lookups / light samples at their serial esps with their serial frame words, the instances at their serial addresses,
 * and every real flush's dead stack put back afterwards (its serial esp is unknown when the add had no logged lookup).
 * So a word the serial loop does not write keeps its old value (code after the loop reads such words: vita_missedhit
 * stores the stale word at final esp-0x984 into 0x02E723CC); the words it writes may hold other values (other last
 * writers, or the old value) - the exception, with the non-GPR registers (xmm lanes, mm, x87 slots, fsw's condition
 * codes: phase 2's last writers), qualified by the poison runs (results/recchain22_vehpar.txt).
 * The whole frame serial (return 0, dpl_vehpar_serial[reason]): dpl_veh_par 0, no typed workers, fewer than 2 cars, a
 * listed car in state 2 (the player-like path: 0x1887B0 / 0x188FB0 write the context's view, which later cars read).
 * A car serial (dpl_vehpar_serial_cars): its tree's bound (the parts its walk can reach: a native count before the
 * fork) over what is left of a part's ring (guest memory: the bound must hold), or a fault in its part - its draw
 * queue full (host memory: the queue is not bounded beforehand) or a part-mode call from an unexpected site.
 * Switch: `int dpl_veh_par = 0;` (menu VEH PAR). Counters: dpl_vehpar_frames / _cars / _serial_cars / _draws / _adds /
 * _flushes / _lookups / _lights / _faults, dpl_vehpar_serial[reason].
 *
 * STAGE 2 (recchain 23, results/recchain23_vehpar2.txt; `int dpl_veh_par_jobs = 0;`, menu VEH PAR JOBS 0 / 1 / 2,
 * with VEH PAR on): 1 moves the ring flushes' culls and records to the parts, 2 the direct draws' lookups and culls
 * too (and their records where the native builds them). Phase 2 becomes
 *   2a (the caller): phase 2 as above, but each real flush becomes a JOB (the ring's 40h entries copied, the view, the
 *      flush's esp) and each draw a job (its instance's 0xB0 bytes after the lookup, light sample and fade blend, the
 *      draw object, its esp and instance address), in the serial order;
 *   2b (the parts, after phase 2's walk - their stacks are free then): the jobs, contiguous ranges in order balanced
 *      by weight (a flush ~ 64 records), each on a copy on the part's stack: a flush's cull natively and its listed
 *      pairs' records in the native builder's part mode, into a private arena at the bottom of the part's stack
 *      (src/dpl_radd_part.h); a draw's model lookup, DplCull unless flag 100h, and its record in part mode - or, a
 *      record the native does not build (a clone component it leaves to the typed chain, a record type 31h / 10h),
 *      the model kept for 2c;
 *   2c (the caller), the jobs in order: a built job is placed (the arena's allocations replayed from the real offset,
 *      the words rebased / renumbered, the +48h counts and the copies of unknown words replayed on the real arena, the
 *      queue appends, the flags, the tally), a flush's cull flag stores (+60h) going to the ring slots no later add
 *      rewrote; a culled draw whose record was not built calls 0x25F630 for real at the draw's serial esp (0x251A20's
 *      tail: no lookup, no cull); a job its part could not run or the placement cannot place runs for real at its
 *      serial esp (a flush on its entries put back into the ring for the call, the ring restored).
 * A frame with a serial or faulted car, and the jobs pending when a list is full, run as stage 1 / for real at once.
 * The dead stack: 2c's real calls write at their serial esps; the parts' records write no stack of the caller (the
 * exception covers the words the serial flushes and draws wrote). Counters dpl_vehpar_jobs / _jobs_real (flush jobs
 * placed / run for real), dpl_vehpar_djobs / _djobs_real (draw jobs done on the parts / run for real), _drecs (draws
 * culled on a part, record for real), _fstores / _fbacks (cull flag stores, kept in the ring), _drains. */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#if defined(XH_HARNESS)
#include <stdio.h>
#include <stdlib.h>
#endif
#include <stdio.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_guest.h"   /* (no DPL_GUEST_LOCALS: the driver reaches the parts' stacks as guest memory) */
#include "dpl_radd_part.h"   /* stage 2: the record builder's part mode */
#include "dpl_nearjob.h"     /* (M4, BA416) NEAR CARS IN THE CAR JOB: its fork, its work after the job's own, its join */

/* the port's typed parts (xita_retail/dpl/dpl_par.h; the harness's tests/t_par.c) */
typedef void (*dpl_par_typed_fn)(xctx *wc, void *ctx, unsigned part, unsigned parts);
typedef struct { const xctx *wc; uint32_t stack_limit, stack_base, esp0; } dpl_par_part_t;
unsigned dpl_par_typed_workers(void);
void dpl_par_run_typed(dpl_par_typed_fn fn, const xctx *c, void *ctx, unsigned parts);
const dpl_par_part_t *dpl_par_part(unsigned part);

#ifdef DPL_TICK_SPLIT_STUBS
void f_0018AA00(xctx *c);
#define VP_UPDATE f_0018AA00
#else
void xv_hle_DplT0018AA00Timed(xctx *restrict c);
#define VP_UPDATE xv_hle_DplT0018AA00Timed
#endif
void xv_hle_DplMatCache(xctx *restrict c);       /* (their part-mode entries call dpl_vehpar_matcache / _lightsample first) */
void xv_hle_DplLightSample2(xctx *restrict c);

int dpl_veh_par = 0;                               /* menu VEH PAR: the listed cars on typed parts (0: the serial loop) */
int dpl_veh_par_jobs = 0;                          /* menu VEH PAR JOBS: with VEH PAR, 1: the flushes' culls and records on the
                                                    * parts, 2: and the direct draws' (0: stage 1) */
uint32_t dpl_vehpar_jobs, dpl_vehpar_jobs_real, dpl_vehpar_drains;
uint32_t dpl_vehpar_djobs, dpl_vehpar_djobs_real;   /* draw jobs placed (or with nothing to add) / run for real */
uint32_t dpl_vehpar_frames, dpl_vehpar_cars, dpl_vehpar_serial_cars, dpl_vehpar_draws, dpl_vehpar_adds, dpl_vehpar_flushes,
         dpl_vehpar_lookups, dpl_vehpar_lights, dpl_vehpar_faults;
enum { VP_S_OFF, VP_S_WORKERS, VP_S_FEW, VP_S_STATE2, VP_S_N };
uint32_t dpl_vehpar_serial[VP_S_N];
uint32_t dpl_vehpar_car_serial[3];   /* why a car ran serially: 0 over its bound's node budget, 1 no part with room for
                                        its bound (the heaviest car with 256 KB part stacks), 2 a phase-1 fault */
uint32_t dpl_vehpar_sdrains;         /* stage 2: the jobs pending run for real before a serial car (its own call) */
#if defined(XH_HARNESS)
int dpl_vehpar_mut;    /* the test's mutants: 1 no +50..+64 copy, 2 a draw before its adds, 3 no deferred lookups, 4 no
                        * light samples, 5 no fade blend, 6 no +21Ch, 7 the first car's vec4, 8 no GPRs, 9 a flush at 3Fh,
                        * 10 a 70h frame, 11 a flush's dead stack kept */
#define VP_MUT(n) (dpl_vehpar_mut == (n))
#else
#define VP_MUT(n) 0
#endif

#define VP_PARTS 3u                                /* DPL_PAR_MAX */
#define VP_CARS 64u                                /* listed cars a frame (the list holds 8-byte entries) */
#define VP_CTX 0x290u
#define VP_FRAME 0xB0u                             /* the draw's instance as 0x251A20 reads it (+00..+AF: 0x70 / 0xA0 fail, 0xB0 passes) */
#define VP_RING_MAX 4096u                          /* private ring entries a part at most (its stack decides) */
#define VP_WALK_STACK 0x10000u                     /* a part's stack kept for the walks (deepest seen: ~0x2000) */
#define VP_DRAW_CAP 256u                           /* queued draws a part (the fixtures: <= 79 a frame; a full queue makes the car serial) */
#define VP_NODES 8192u                             /* tree nodes the pre-fork count visits at most */
#define VP_FLUSH_REACH 0x1A00u                     /* a flush's stack below its esp (0x250F80's static depth 0x1859) */
static uint32_t vp_flush_save[VP_FLUSH_REACH / 4u];

typedef struct {
    uint32_t ecx, esp_off, ptr_off;                /* the draw object; esp / instance relative to the car's entry esp */
    uint32_t adds;                                 /* the part's ring adds before it */
    uint32_t mkey, mesp;                           /* its deferred matrix lookup's key (0: none), the call's esp */
    uint32_t env, lesp, lpt, lout; uint8_t light;  /* its deferred light sample: the call's esp, point, local */
    uint8_t frame[VP_FRAME];
} vp_draw_t;
typedef struct {
    unsigned n, car[VP_CARS];                      /* its cars (list indices, in order) */
    uint32_t ctx, ring, m, dummy, car_esp, cap;    /* guest: the context copy, the private ring, the count base */
    unsigned nq, cur; vp_draw_t q[VP_DRAW_CAP];
    uint32_t mkey[VP_RING_MAX];                    /* the private ring's adds: their deferred matrix key (0: none) */
    uint32_t aesp[VP_RING_MAX];                    /* and the esp of that lookup = their 0x18A1C0's ebp - 144h (0: unknown) */
    uint32_t pend_key, pend_mesp, pend_env, pend_lesp, pend_lpt, pend_lout; uint8_t pend_light;
} vp_part_t;
typedef struct {                                   /* per listed car */
    uint8_t serial, fault;                          /* phase 2 runs it / its part's run is dropped */
    unsigned part, q0, q1;                          /* its draws in its part's queue */
    uint32_t a0, a1;                                /* its ring adds (private indices) */
    int32_t state;
    uint32_t vec4[4], eax, ecx, edx;
    uint32_t esp;                                   /* (F1) its update's entry esp */
} vp_car_t;
static vp_part_t vp_part[VP_PARTS + 1u];          /* (+1: F1 SPLIT WALKS' helper on worker 2, part 3) */
static vp_car_t vp_car[VP_CARS];
/* jobs: 0 stage 1, 1 the flushes as jobs, 2 and the draws (dpl_veh_par_jobs; F1's job: 2); vjob: F1's job builds them
 * (a full job list stops it: vj_full) */
static struct { uint32_t ctx, list, n, ring; int active, jobs, vjob; unsigned parts; uint32_t rb_lo, rb_n, rb_delta; } vp;
static void vj_full(void);
/* a placed draw frame's word (2c, the frame copied to the draw's esp for real): F1's join sets rb_lo / rb_n to the job's
 * part stack and rb_delta to the job-to-core-0 delta, so a word pointing into the job's stack (a saved ebp, a local's
 * address) becomes the core 0 address the serial loop has there; rb_n 0 (VEH PAR) keeps every word */
#if defined(XH_HARNESS)
uint32_t dpl_vehjob_rbcnt[3], dpl_vehjob_rb_r2;   /* (tests: the rebased words by where they pointed: [0] above R2 (the
                                                   *  frames), [1] into R2, [2] below it (phase 1's private rings)) */
uint32_t dpl_vehjob_rboff[0xB0u / 4u][3];         /* (tests: the same by the word's offset in the frame) */
uint32_t dpl_vehjob_rblive;                       /* (tests: a job-stack word in a placed frame when its draw / record runs) */
uint32_t dpl_vehjob_rbmiss, dpl_vehjob_rbmissoff[0xB0u / 4u];   /* (tests: a job-stack word at another offset, left as it
                                                                 * is; by offset) */
#endif
/* the words rebased: the frame's +68 / +6C / +A4 / +A8 / +AC only - 0x18A1C0's [ebp-78h] / [ebp-74h] / [ebp-3Ch] /
 * [ebp-38h] / [ebp-34h] above the instance [ebp-0E0h], slots 0x18A1C0 never writes: what the calls before it left at
 * that depth (saved frame pointers, a local's address), which 0x251A20 reads with its instance. Measured: the only
 * offsets with a job-stack word on the 8 frame fixtures (VehJobFrames, both draw modes); any other offset's word stays
 * as it is (a colour, a float or a count that falls in the stack's range is never moved) */
#define VP_RB_SLOTS ((1ull << (0x68u / 4u)) | (1ull << (0x6Cu / 4u)) | (1ull << (0xA4u / 4u)) | (1ull << (0xA8u / 4u)) | \
                     (1ull << (0xACu / 4u)))
#if defined(XH_HARNESS)
static inline uint32_t vp_rebase(uint32_t w, uint32_t o)
{
    if (w - vp.rb_lo >= vp.rb_n) return w;
    if (!((VP_RB_SLOTS >> (o >> 2)) & 1u)) { ++dpl_vehjob_rbmiss; ++dpl_vehjob_rbmissoff[o >> 2]; return w; }
    const unsigned r = w - dpl_vehjob_rb_r2 < 0x40u * 0x70u ? 1 : w >= dpl_vehjob_rb_r2 ? 0 : 2;   /* (R2: VP_RING_BYTES) */
    ++dpl_vehjob_rbcnt[r]; ++dpl_vehjob_rboff[o >> 2][r];
    return w + vp.rb_delta;
}
/* (any typed part's stack, not the job's only: a SPLIT WALKS helper's word left in a frame counts too) */
static inline int vp_rb_partword(uint32_t w)
{
    for (unsigned p = 1; p <= VP_PARTS; ++p) {
        const dpl_par_part_t *const pd = dpl_par_part(p);
        if (pd && w - pd->stack_limit < pd->stack_base - pd->stack_limit) return 1;
    }
    return 0;
}
#define VP_RB_LIVE(ptr) do { for (uint32_t o_ = 0; o_ < VP_FRAME; o_ += 4u) { const uint32_t w_ = vp_r32((ptr) + o_); \
                                 dpl_vehjob_rblive += w_ - vp.rb_lo < vp.rb_n || (VP_RB_SLOTS >> (o_ >> 2) & 1u && vp_rb_partword(w_)); } } while (0)
#else
static inline uint32_t vp_rebase(uint32_t w, uint32_t o)
{
    return ((VP_RB_SLOTS >> (o >> 2)) & 1u) && w - vp.rb_lo < vp.rb_n ? w + vp.rb_delta : w;
}
#define VP_RB_LIVE(ptr) ((void)0)
#endif

/* stage 2's jobs (2a appends, 2b builds the flush jobs on the parts, 2c places / runs them in order) */
#define VP_JOBS 512u
#define VP_JFLUSH 16u                              /* (the fixtures: 4-5 flushes a frame; full: the jobs so far for real) */
#define VP_JDRAW 480u
#define VP_RING_BYTES (0x40u * 0x70u)
/* (A8 PLACE ON WORKER) a job's (or half's) part side: pw bit 0 its words done, bit 1 its serials written from pred; its words' old
 * values in its part's log at [e0, e1), its serials' at [s0, s1) */
typedef struct { uint8_t pw; uint32_t pred, e0, e1, s0, s1; } vp_pwrec;
typedef struct {
    uint8_t kind, real;                            /* 1 a flush, 2 a draw; real: run for real in 2c */
    uint8_t cnt;                                   /* a flush: its entries (40h; F1's last flush of the loop: fewer) */
    uint8_t rec2;                                  /* a draw: culled on its part, its record for real in 2c (model) */
    uint32_t model;
    uint16_t part;                                 /* the part that built it */
    uint32_t view, esp, ptr, idx, pairs;           /* the flush's view / the draw object; the call's esp; the instance */
    rn_pmark m0, m1;                               /* its log in its part */
    uint8_t light;                                 /* F1: the draw's light sample deferred to its real run at the join */
    uint32_t lenv, lesp, lpt, lout;                /* (its env, the call's esp, the point, the local) */
    int8_t pst;                                    /* its placement staged by its part (1: blocks [pb0, pb1) of the part's
                                                    * rn_prep; -1 the placement would refuse it; 0 not staged) */
    uint32_t pb0, pb1;
    /* (recchain 2026-10-29) F1's split flush (dpl_vehjob_fsplit): split, its entries [0, cnt / 2) built as above (half
 * (the game's instructions are left out here)
     * runs the whole flush for real */
    uint8_t split;
    struct { rn_pmark m0, m1; uint16_t part; uint8_t real; int8_t pst; uint32_t pb0, pb1, pairs; vp_pwrec pwr; } hb;
    vp_pwrec pwr;                                  /* (A8 PLACE ON WORKER: what its part did of its placement ahead) */
    uint32_t lcar;                                 /* (T2.1 LAYOUT HITS: a draw's car, the job's 2a; 0 outside it) */
} vp_job_t;
#define VP_FJ_B 0x8000u                            /* a 2b entry's half B of its (split) flush */
#define VP_FJ_J(e) ((e) & 0x7FFFu)
static inline uint32_t vp_half_e0(const vp_job_t *J, unsigned b) { return b ? J->cnt / 2u : 0u; }
static inline uint32_t vp_half_n(const vp_job_t *J, unsigned b) { return !J->split ? J->cnt : b ? J->cnt - J->cnt / 2u : J->cnt / 2u; }
/* (recchain 2026-10-29) F1 2b's flushes in two halves (with 2+ parts): menu VEHICLE JOB SPLIT FLUSHES (0 / 1). Exact
 * against the unsplit job: a pair's records never read, write or point at an earlier pair's (measured: 0 in 2,607 pairs,
 * f1_check/mk_xpair.py), and the halves' logged operations are placed in the flush's order. */
int dpl_vehjob_fsplit = 0;
uint32_t dpl_vehjob_fsplits, dpl_vehjob_fsplit_real;   /* split flushes placed / run for real at the join (the split lost: */
uint32_t dpl_vehjob_fsplit_refused;                     /* of them a half refused at its build; the rest not staged / not fitting) */
static vp_job_t vp_job[VP_JOBS];
static unsigned vp_njob, vp_nflush, vp_ndraw;
static uint8_t vp_jring[VP_JFLUSH][VP_RING_BYTES];   /* a flush job's entries as the flush found them */
static uint32_t vp_jflag[VP_JFLUSH][0x40u];          /* their +60h after the part's cull */
static uint8_t vp_jframe[VP_JDRAW][VP_FRAME];
static uint8_t vp_jsave[VP_RING_BYTES];
static uint32_t vp_slot_job[0x40u];                  /* per ring slot: the jobs made before its last add */
static uint16_t vp_fj[VP_JOBS]; static unsigned vp_nfj;      /* 2b's jobs, in order (fixed before the fork) */
static unsigned vp_fk[VP_PARTS + 2u];                        /* (VEH PAR's split points: part p's range from vp_fk[p]) */
static uint32_t vp_pa_cur, vp_pa_lo, vp_pa_top;    /* (PLACE AHEAD: the span of the real arena, offsets from its base:
                                                * the parts' shared cursor, its start, its end) */
static int vp_pa_on;                               /* (PLACE AHEAD: this frame's vehicle job has its span) */
extern uint32_t dpl_vehjob_pa_jobs;
static unsigned vp_flo[VP_PARTS + 2u], vp_fhi[VP_PARTS + 2u];  /* part p takes vp_fj[vp_flo[p] .. vp_fhi[p]) (F1: the job's
                                                              * part need not come first: VEHICLE JOB WORKER) */
/* (P2 11-26) VEHICLE JOB STEAL - the run-time 2b boundary (menu "vjsteal" JOIN STEAL, "vjhsteal" HELPER STEAL; both default 0 =
 * these initializers). With either on and the frame stealable, each part's 2b range is a claim word vj_cw[part] =
 * (next << 16) | end: the part claims its front ascending (vj_claim_front, one CAS a job), a thief the range's LAST
 * unstarted job (vj_claim_tail, one CAS) and builds it alone. vp_built[k] = the part that claimed list place k, + 1. EXACT:
 * any split = any split (each job's records come from its own part and marks at the join). Counters dpl_vehjob_st[]:
 * [0] joins with a stealable job open, [1] of them with 2b still running (unstarted jobs left), [2] jobs core 0 stole, [3]
 * steals the skip rule refused, [4] jobs the parts stole, [5] core 0's microseconds past the parts' own end, [6] jobs
 * nobody claimed (run for real at the join; 0 unless forced), [7] frames not stealable with a steal on. */
int dpl_vehjob_jsteal = 0, dpl_vehjob_hsteal = 0;
uint32_t dpl_vehjob_st[8];
static volatile uint32_t vj_cw[VP_PARTS + 2u];
static uint8_t vj_cw_live[VP_PARTS + 2u];
static volatile int vj_cw_on;
static volatile uint8_t vp_built[VP_JOBS];
static int vp_keep[VP_PARTS + 2u];                /* (a thief's build: its arena kept from its earlier steals) */
#if defined(XH_HARNESS)
static unsigned vj_ownstop;                         /* (tests, XH_VJ_OWNSTOP=n: each part leaves its range's last n for the thieves) */
uint32_t dpl_vehjob_st_dbl;                         /* (tests: a place claimed twice) */
#endif
static int vj_claim_front(unsigned p, unsigned k)   /* part p's next job k: 1 its own */
{
    uint32_t w = __atomic_load_n(&vj_cw[p], __ATOMIC_ACQUIRE);
    for (;;) {
        const unsigned end = w & 0xFFFFu;
        if (k >= end || (w >> 16) != k) return 0;
#if defined(XH_HARNESS)
        if (vj_ownstop && end - k <= vj_ownstop) return 0;
#endif
        if (__atomic_compare_exchange_n(&vj_cw[p], &w, ((uint32_t)(k + 1u) << 16) | end, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
#if defined(XH_HARNESS)
            if (vp_built[k]) ++dpl_vehjob_st_dbl;
#endif
            vp_built[k] = (uint8_t)(p + 1u);
            return 1;
        }
    }
}
static rn_part vp_rn_[VP_PARTS];
/* a part's private arena tables: part 3 (F1's helper on worker 2, the port's inline layout) takes part 0's - F1 never
 * runs on part 0 and never beside VEH PAR, the only user of part 0's (250 KB a part) */
#define vp_rn(p) vp_rn_[(p) < VP_PARTS ? (p) : 0u]
static rn_prep vp_prep_[VP_PARTS];                   /* (2026-10-29) the parts' staged placements (part 3 as vp_rn) */
#define vp_prep(p) vp_prep_[(p) < VP_PARTS ? (p) : 0u]
uint32_t dpl_vehpar_pstaged, dpl_vehpar_pfull;       /* jobs placed from their part's staging; jobs its staging had no room for */
#if defined(XH_HARNESS)
uint64_t dpl_vehpar_jcyc[VP_JOBS];                   /* (tests: 2b's build of the job at vp_fj[k], host cycles) */
uint64_t dpl_vehpar_cyc[12];                         /* (tests: host cycles - the call, phase 1, 2a, 2b, 2c; 2c's flush
                                                       * placements, real flushes, draw placements, draw records
                                                       * for real, real draws; stage 1's flush calls, draw calls) */
#define VP_CYC0(v) const uint64_t v = __builtin_readcyclecounter()
#define VP_CYC1(v, i) (dpl_vehpar_cyc[i] += __builtin_readcyclecounter() - (v))
#else
#define VP_CYC0(v) do { } while (0)
#define VP_CYC1(v, i) do { } while (0)
#endif

static uint32_t vp_r32(uint32_t a) { return *(const xu32_u *)X_G(a); }
static uint16_t vp_r16(uint32_t a) { return *(const xu16_u *)X_G(a); }
static void vp_w32(uint32_t a, uint32_t v) { *(xu32_u *)X_GW(a) = v; }
/* spans: one translation per page-contiguous run (the per-dword accessors translate each word: with XV_CTX_XPT a call) */
static void vp_copy(uint32_t dst, uint32_t src, uint32_t n)
{
    while (n) {
        uint32_t k = 4096u - (dst & 0xFFFu);
        if (k > 4096u - (src & 0xFFFu)) k = 4096u - (src & 0xFFFu);
        if (k > n) k = n;
        memmove(X_GW(dst), X_G(src), k);
        dst += k; src += k; n -= k;
    }
}
static void vp_gread(void *dst, uint32_t a, uint32_t n) { x_guest_read(dst, a, n); }
static void vp_gwrite(uint32_t a, const void *src, uint32_t n) { x_guest_write(a, src, n); }

/* ---- the pre-fork bounds: the parts a state 0/1 car's walk can reach (0x18A710 from the model's first node: a node's
 * u16 at +0 = count << 12 | first part, its children u16 [node + 8 + 2 * s] for the context's selectors s = ctx+B8..
 * +C4, child k at nodes + 16 k). A part j of a node: id = [[model+4] + (first + j) * [model+10h]], skipped when its bit
 * is set in the car's bitset +14h; else 0x18A1C0 dispatches it once - the direct path only when id >= desc+0Ch and
 * not in [desc+12h, desc+14h) (desc = [car+4]), else (or when the fade test fails) a ring add. */
typedef struct { uint32_t car, nodes, ptab, stride, d0c, d12, d14, sel[4]; unsigned visits; uint32_t adds, draws; } vp_tree_t;
static int vp_bound_node(vp_tree_t *T, uint32_t node, unsigned depth)
{
    if (++T->visits > VP_NODES || depth > 64u) return 0;
    const uint32_t w = vp_r16(node), first = w & 0xFFFu, cnt = w >> 12;
    for (uint32_t j = 0; j < cnt; ++j) {
        const uint32_t id = vp_r32(T->ptab + (first + j) * T->stride);
        if (vp_r32(T->car + 0x14u + 4u * (id >> 5)) >> (id & 31u) & 1u) continue;
        ++T->adds;
        if (id >= T->d0c && !(id >= T->d12 && id < T->d14)) ++T->draws;
    }
    for (unsigned s = 0; s < 4u; ++s) {
        const uint32_t k = vp_r16(node + 8u + 2u * T->sel[s]);
        if (k && !vp_bound_node(T, T->nodes + 16u * k, depth + 1u)) return 0;
    }
    return 1;
}
/* 1 with *adds / *draws the bounds; 0: over the node budget */
static int vp_bound_car(uint32_t car, uint32_t ctx, uint32_t *adds, uint32_t *draws)
{
    vp_tree_t T;
    const uint32_t model = vp_r32(car + 0x0Cu), desc = vp_r32(car + 4u);
    T.car = car; T.nodes = vp_r32(model); T.ptab = vp_r32(model + 4u); T.stride = vp_r32(model + 0x10u);
    T.d0c = vp_r16(desc + 0x0Cu); T.d12 = vp_r16(desc + 0x12u); T.d14 = vp_r16(desc + 0x14u);
    for (unsigned s = 0; s < 4u; ++s) T.sel[s] = vp_r32(ctx + 0xB8u + 4u * s);
    T.visits = 0; T.adds = 0; T.draws = 0;
    const int ok = vp_bound_node(&T, T.nodes, 0);
    *adds = T.adds; *draws = T.draws;
#if defined(XH_HARNESS)
    if (getenv("XH_VP_BOUNDS")) printf("  VP car %08X: %u visits, bounds adds %u draws %u%s\n", car, T.visits, T.adds, T.draws, ok ? "" : " (over budget)");
#endif
    return ok;
}

/* ---- the part-mode entries (the rows call them first when c->par: DplRec251A20, DplMatCache, DplLightSample2) */
/* (M4 12-11) vp.active: 1, or - the job given up inside its walks - a bit 1 << par for each of ITS parts (par >= 2, so never 1): another
 * typed job that runs meanwhile is not taken for a walk */
static vp_part_t *vp_mine(const xctx *c)
{
    const int a = vp.active;
    return a && c->par && c->par <= VP_PARTS + 1u && (a == 1 || ((a >> c->par) & 1)) ? &vp_part[c->par - 1u] : NULL;
}
#if defined(XH_HARNESS)
extern int xh_par_job_mode; void xh_rt_hold(int where, unsigned part);
#define VJ_HOLD0(w, p) do { if (xh_par_job_mode == 2) xh_rt_hold((w), (p)); } while (0)
#else
#define VJ_HOLD0(w, p) ((void)0)
#endif
static void vp_fault(vp_part_t *P) { vp_car[P->car[P->cur]].fault = 1; }
 
int dpl_vehpar_draw(xctx *restrict c)
{
    vp_part_t *const P = vp_mine(c);
    if (!P) return 0;
    VJ_HOLD0(1, c->par - 1u);
    const uint32_t esp = c->r[4], ptr = vp_r32(esp + 4u);
    if (P->nq >= VP_DRAW_CAP) vp_fault(P);
    else {
        vp_draw_t *const d = &P->q[P->nq++];
        d->ecx = c->r[1]; d->esp_off = esp - P->car_esp; d->ptr_off = ptr - P->car_esp;
        d->adds = vp_r32(P->ctx + 0xA4u) - P->m;
        d->mkey = P->pend_key; d->mesp = P->pend_mesp;
        d->env = P->pend_env; d->lesp = P->pend_lesp; d->lpt = P->pend_lpt; d->lout = P->pend_lout; d->light = P->pend_light;
        vp_gread(d->frame, ptr, VP_FRAME);
    }
    P->pend_key = 0; P->pend_light = 0;
    c->r[0] = 0xBAD0E000u; c->r[2] = 0xBAD2E000u;
    c->r[4] = esp + 8u;
    return 1;
}
/* 0x12590 on a part (eax the cache, [esp+4] the part entry = the key, [esp+8] 0x14540's return into 0x18A1C0;
 * ret 4, eax the matrix): a dummy matrix, the key logged. */
int dpl_vehpar_matcache(xctx *restrict c)
{
    vp_part_t *const P = vp_mine(c);
    if (!P) return 0;
    VJ_HOLD0(6, c->par - 1u);
    const uint32_t esp = c->r[4], key = vp_r32(esp + 4u), site = vp_r32(esp + 8u);
    if (site == 0x0018A521u) {                     /* the ring path: the add it just reserved */
        const uint32_t i = vp_r32(P->ctx + 0xA4u) - P->m - 1u;
        if (i < P->cap) { P->mkey[i] = key; P->aesp[i] = esp - P->car_esp; }
        else { vp_fault(P); vp_w32(P->ctx + 0xA4u, P->m); }   /* (the ring guard: later adds stay inside the ring) */
    } else if (site == 0x0018A25Fu) { P->pend_key = key; P->pend_mesp = esp - P->car_esp; }   /* the direct path: the next draw */
    else vp_fault(P);
    c->r[0] = P->dummy;
    c->r[4] = esp + 8u;
    return 1;
}
 
int dpl_vehpar_lightsample(xctx *restrict c)
{
    vp_part_t *const P = vp_mine(c);
    if (!P) return 0;
    const uint32_t esp = c->r[4];
    P->pend_light = 1; P->pend_env = c->r[1];
    P->pend_lesp = esp - P->car_esp; P->pend_lpt = vp_r32(esp + 4u) - P->car_esp; P->pend_lout = vp_r32(esp + 8u) - P->car_esp;
    c->r[4] += 12u;
    return 1;
}
/* The ring guard on the other matrix path of a ring add (0x18A505: [edi+4] < 0 calls 0x12070, DplPartMatrix, instead of
 * 0x14540 -> 0x12590): DplPartMatrix's prologue calls it on a part (returns 0: the row runs). Every add passes one of the
 * two, after its entry is reserved and before its data is written, so with one entry of slack past P->cap an add past it
 * faults the car and puts the count back at the ring's start (the private ring cannot overflow; F1 relies on it - VEH
 * PAR's pre-fork bounds keep it from firing there). */
int dpl_vehpar_ringguard(xctx *restrict c)
{
    vp_part_t *const P = vp_mine(c);
    if (!P) return 0;
    const uint32_t i = vp_r32(P->ctx + 0xA4u) - P->m - 1u;
    if (i >= P->cap && i < 0x10000u) { vp_fault(P); vp_w32(P->ctx + 0xA4u, P->m); }
    return 0;
}
/* The wrapper ROWS (profile.json: 0x12590 DplMatCacheP, 0x1A8750 DplLightSample2P, stack_args 1 / 2 as the rows they
 * replace): on one of the vehicle loop's parts the part-mode path above, else the typed rows unchanged. They reach
 * every caller that calls by address - lifted code (0x14540 -> 0x12590), xv_call. Typed callers name the typed rows
 * (DPL_OWN_CALL(0x12590u, xv_hle_DplMatCache) in the native walk, DplLightSample's call of DplLightSample2), and the
 * port's dpl_par_hle runs the caller's fn, not the address's row: those need the one-line prologue of
 * results/vehpar/staged/dpl_vehpart_hle.c or dpl_par_hle choosing the profile's row for the address
 * (results/recchain22_vehpar.txt). */
void xv_hle_DplMatCacheP(xctx *restrict c)
{
    if (c->par && dpl_vehpar_matcache(c)) return;
    const uint32_t s_ = xv_cur_fn; xv_hle_DplMatCache(c); xv_cur_fn = s_;
}
void xv_hle_DplLightSample2P(xctx *restrict c)
{
    if (c->par && dpl_vehpar_lightsample(c)) return;
    const uint32_t s_ = xv_cur_fn; xv_hle_DplLightSample2(c); xv_cur_fn = s_;
}

/* ---- phase 1: a part's cars */
static void vp_part_run(xctx *wc, void *ctxp, unsigned part, unsigned parts)
{
    (void)ctxp; (void)parts;
    vp_part_t *const P = &vp_part[part];
    vp_copy(P->ctx, vp.ctx, VP_CTX);
    vp_w32(P->ctx + 0xA4u, P->m);
    wc->r[4] = P->dummy - 0x10u;
    for (unsigned j = 0; j < P->n; ++j) {
        vp_car_t *const K = &vp_car[P->car[j]];
        const uint32_t car = vp_r32(vp.list + 8u * P->car[j] + 4u);
        P->cur = j;
        K->part = part; K->q0 = P->nq; K->a0 = vp_r32(P->ctx + 0xA4u) - P->m;
        K->state = (int32_t)vp_r32(car + 0x10u);
        xctx *const c = wc;
        X_PUSH32(P->ctx);
        X_PUSH32(0x0018B95Fu);
        P->car_esp = c->r[4];
        c->r[1] = car;
        { const uint32_t s_ = xv_cur_fn; VP_UPDATE(c); xv_cur_fn = s_; }   /* (ret 4: the return address and the argument) */
        K->q1 = P->nq; K->a1 = vp_r32(P->ctx + 0xA4u) - P->m;
        for (unsigned l = 0; l < 4u; ++l) K->vec4[l] = vp_r32(P->ctx + 0xA8u + 4u * l);
        K->eax = c->r[0]; K->ecx = c->r[1]; K->edx = c->r[2];
    }
}

/* ---- phase 2 (the caller) */
static void vp_call(xctx *c, uint32_t target) { const uint32_t s_ = xv_cur_fn; xv_call(c, target); xv_cur_fn = s_; }
/* (P2 2026-11-05) VEHICLE JOB LATE JOIN's matrix memo. The shared cache 0x12590 (0xC5 slots by key mod 0xC5, each key an instance's address; matrix = 0x12210(key), the instance's own packed
 * words only, so a pure memo; keys reset only on a sector load, 0x14580) pins a slot it returns with an in-use bit until the next 0x18B8B0 clears them, so a returned slot is safe, and every caller
 * copies the 64 bytes at once. But a key whose slot is pinned by another key goes to ONE shared scratch matrix (+0x3140), and the copy is outside the lock: over a whole tick batch a tick's scratch copy could
 * read the job's matrix (a wrong contact), or the job's a tick's (a wrong draw). So in this mode the job never touches the shared cache: its own memo, on the worker, no lock, the same bytes; core 0 skips
 * the lock (dpl_vehjob_cache). Flushed when a chunk came or went since the last job (dpl_vl_chunk_gate). */
enum { VL_MC_N = 512u };                           /* (instance tables have a 16-byte stride; RAM: 34.8 KB) */
static struct { uint32_t key, m[16]; } vl_mc[VL_MC_N];
static uint32_t vl_mc_gen, vl_mc_seen;
static int vp_mc_private;                          /* the job is out in this mode */
uint32_t dpl_vehjob_mc_gets, dpl_vehjob_mc_hits;   /* (the job's; the 5 s line) */
void xv_hle_DplPartMatrixCompute(xctx *c);
#if defined(XH_HARNESS)
void (*dpl_vehjob_mchook)(xctx *c, int when, uint32_t key);   /* (tests: t_lod_vehlate.inc, the cache's calls and the forced orders) */
extern int dpl_vehjob_mut;
#define VL_MCHOOK(c, w, k) do { if (dpl_vehjob_mchook) dpl_vehjob_mchook((c), (w), (k)); } while (0)
#define VL_MC_SHARED (dpl_vehjob_mut == 45)        /* (tests: the job on the shared cache again) */
#else
#define VL_MCHOOK(c, w, k) ((void)0)
#define VL_MC_SHARED 0
#endif
static void vl_mc_get(xctx *c, uint32_t key, uint32_t dst, uint32_t esp)
{
    __typeof__(&vl_mc[0]) const e = &vl_mc[(key >> 4) & (VL_MC_N - 1u)];
    ++dpl_vehjob_mc_gets;
    if (e->key == key) ++dpl_vehjob_mc_hits;
    else {
        const xctx before = *c;
        const uint32_t out = (esp - 0x50u) & ~15u, sp = out - 0x20u;   /* (0x12590's frame: the result below the serial esp) */
        vp_w32(sp, 0x00012644u); vp_w32(sp + 4u, out);
        c->r[4] = sp; c->r[0] = key;
        { const uint32_t s_ = xv_cur_fn; xv_hle_DplPartMatrixCompute(c); xv_cur_fn = s_; }
        vp_gread(e->m, c->r[0], 0x40u);
        e->key = key;
        *c = before;
    }
    VL_MCHOOK(c, 2, key);
    vp_gwrite(dst, e->m, 0x40u);
}
/* the real matrix lookup for key as 0x14540 calls it from 0x18A1C0 (esp the serial entry esp, site its return), its 16
 * dwords into dst */
static void vp_mc_real(xctx *c, uint32_t key, uint32_t dst, uint32_t esp, uint32_t site)
{
    if (vp_mc_private && c->par && !VL_MC_SHARED) { vl_mc_get(c, key, dst, esp); ++dpl_vehpar_lookups; return; }
    const xctx before = *c;
    c->r[4] = esp;
    vp_w32(esp, 0x0001454Bu); vp_w32(esp + 4u, key); vp_w32(esp + 8u, site);
    c->r[0] = vp_r32(0x003F1384u);
#if defined(XH_HARNESS)
    if (vp_mc_private && c->par) VL_MCHOOK(c, 3, key);
#endif
    { const uint32_t s_ = xv_cur_fn; xv_hle_DplMatCache(c); xv_cur_fn = s_; }
#if defined(XH_HARNESS)
    if (vp_mc_private && c->par) VL_MCHOOK(c, 2, key);
#endif
    vp_copy(dst, c->r[0], 0x40u);
    *c = before;
    ++dpl_vehpar_lookups;
}
static float vp_f(uint32_t a) { const uint32_t w = vp_r32(a); float f; memcpy(&f, &w, 4); return f; }
static void vp_wf(uint32_t a, float f) { uint32_t w; memcpy(&w, &f, 4); vp_w32(a, w); }
/* the draw's light sample (0x1A8AF0: 0x1A8750 of the instance's +30h into a local, copied to +70 / +80 / +90, +A0 = 1)
 * and 0x18A1C0's fade blend (0x18A2F8..0x18A490), float for float, on the instance at inst */
static void vp_ls_real(xctx *c, uint32_t env, uint32_t inst, uint32_t esp, uint32_t point, uint32_t L)
{
    const xctx before = *c;
    c->r[4] = esp;                                 /* 0x1A8AF0's call: the serial esp, the point, the local */
    vp_w32(esp, 0x001A8B03u); vp_w32(esp + 4u, point); vp_w32(esp + 8u, L);
    c->r[1] = env;
    { const uint32_t s_ = xv_cur_fn; xv_hle_DplLightSample2(c); xv_cur_fn = s_; }
    *c = before;
    for (uint32_t o = 0; o < 0x10u; o += 4u) {
        vp_w32(inst + 0x70u + o, vp_r32(L + o)); vp_w32(inst + 0x80u + o, vp_r32(L + 0x20u + o)); vp_w32(inst + 0x90u + o, vp_r32(L + 0x10u + o));
    }
    vp_w32(inst + 0xA0u, 1u);
    ++dpl_vehpar_lights;
    if (VP_MUT(5)) return;
    const float t1 = vp_f(0x00310A24u), t2 = vp_f(0x00310A28u), f = vp_f(inst + 0x5Cu), x1 = t1 - t2;
    if (!(f > x1)) return;                         /* comiss f, x1; jbe (unordered too) */
    float t = (f - t2) / x1;
    const float one = vp_f(0x002FCB3Cu);
    if (t > one) t = one;                          /* comiss t, one; jbe */
    else if (0.0f > t) t = 0.0f;                   /* comiss 0, t; jbe */
    const float w = one - t;
    const uint32_t e = vp_r32(0x00339A78u);
    for (uint32_t k = 0; k < 4u; ++k) {
        const float ek = vp_f(e + 4u + 4u * k), d = (vp_f(inst + 0x70u + 4u * k) - ek) * w;
        vp_wf(inst + 0x70u + 4u * k, ek + d);
    }
    for (uint32_t k = 0; k < 4u; ++k) vp_wf(inst + 0x90u + 4u * k, vp_f(inst + 0x90u + 4u * k) * w);
}
/* ---- stage 2: the jobs */
/* the flush at its serial esp, for real, on the ring as it stands (0x18A4D0's call: the return 0x18A4E7, the ring, 40h;
 * its dead stack put back) */
static void vp_flush_real(xctx *c, uint32_t tgt, uint32_t esp, uint32_t cnt)
{
    const xctx before = *c;
    c->r[4] = esp;
    vp_w32(c->r[4], cnt == 0x40u ? 0x0018A4E7u : 0x0018B9F1u); vp_w32(c->r[4] + 4u, vp.ring); vp_w32(c->r[4] + 8u, cnt);
    c->r[1] = tgt;
    const uint32_t lo = c->r[4] - VP_FLUSH_REACH;
    vp_gread(vp_flush_save, lo, VP_FLUSH_REACH);
    vp_call(c, vp_r32(vp_r32(tgt) + 0x34u));
    if (!VP_MUT(11)) vp_gwrite(lo, vp_flush_save, VP_FLUSH_REACH);
    *c = before;
    ++dpl_vehpar_flushes;
}
/* a job's cull flag stores (+60h, pre -> post) onto the ring slots no add rewrote after job j */
uint32_t dpl_vehpar_fstores, dpl_vehpar_fbacks;     /* the jobs' cull flag stores, those that stay in the ring */
static void vp_flags_back(const uint8_t *pre, const uint32_t *post, unsigned j)
{
    for (uint32_t i = 0; i < 0x40u; ++i) {
        uint32_t f;
        memcpy(&f, pre + 0x70u * i + 0x60u, 4);
        if (post[i] == f) continue;
        ++dpl_vehpar_fstores;
        if (vp_slot_job[i] <= j && !VP_MUT(21)) { vp_w32(vp.ring + 0x70u * i + 0x60u, post[i]); ++dpl_vehpar_fbacks; }
    }
}
#if defined(XH_HARNESS)
extern uint32_t dpl_radd_part_why[4];
uint32_t dpl_vehpar_why[64][3], dpl_vehpar_nwhy;   /* (tests: the draw jobs' aborts: kind, address / line, state) */
/* (the game's instructions are left out here)
 * by the gate in both runs at every flush, with a visibility object on the view: XH_VP_TFLAGS=1 / 2) */
uint32_t dpl_vehpar_tflags;
void dpl_vehpar_tflags_apply(uint32_t ring)
{
    for (uint32_t i = 0; i < 0x40u; ++i) {
        const uint32_t a = ring + 0x70u * i + 0x60u, f = vp_r32(a);
        if (f) vp_w32(a, (f & ~0x100u) | (dpl_vehpar_tflags == 1u && i % 3u == 0u ? 0x20u : 0u));
    }
}
#endif
/* 2c: a culled draw's record for real - 0x251A20's tail at the draw's serial esp: its frame (the return 0x18A4AE, the
 * instance; its pushes ebx / esi / edi), then 0x25F630(instance, model, 0) on view+18h with the registers 0x251A20
 * gives it (ebx the view, esi the instance, edi the model), its return 0x251A78 */
uint32_t dpl_vehpar_drecs;                         /* draw jobs culled on a part whose record ran for real */
static void vp_draw_record_real(xctx *c, const vp_job_t *J)
{
    { uint8_t f_[VP_FRAME]; for (uint32_t o = 0; o < VP_FRAME; o += 4u) { uint32_t w; memcpy(&w, vp_jframe[J->idx] + o, 4); w = vp_rebase(w, o); memcpy(f_ + o, &w, 4); } vp_gwrite(J->ptr, f_, VP_FRAME); }
    VP_RB_LIVE(J->ptr);
    const xctx before = *c;
    const uint32_t E = J->esp;
    vp_w32(E, 0x0018A4AEu); vp_w32(E + 4u, J->ptr);
    vp_w32(E - 4u, before.r[3]); vp_w32(E - 8u, before.r[6]); vp_w32(E - 0xCu, before.r[7]);
    c->r[4] = E - 0x1Cu;
    vp_w32(E - 0x1Cu, 0x00251A78u); vp_w32(E - 0x18u, J->ptr); vp_w32(E - 0x14u, J->model); vp_w32(E - 0x10u, 0u);
    c->r[1] = J->view + 0x18u; c->r[3] = J->view; c->r[6] = J->ptr; c->r[7] = J->model;
    vp_call(c, VP_MUT(25) ? 0x00251A20u : 0x0025F630u);
    *c = before;
    ++dpl_vehpar_drecs;
}
#if defined(XH_HARNESS)
extern int dpl_vehjob_mut;                         /* (F1's mutant 7, below: a deferred light sample not run) */
#define VJ_MUT7 (dpl_vehjob_mut == 7)
#define VJ_SMUT(n) (dpl_vehjob_mut == (n))       /* (the split's mutants: 11 B placed before A, 12 B's flags not taken,
                                                  * 13 B built from A's entries, 14 no fit check; 15 the fit check
                                                  * fails - a valid outcome, the flush for real -, 16 that with A placed) */
#else
#define VJ_MUT7 0
#define VJ_SMUT(n) 0
#endif
/* (P2 2026-11-11, A8) VEHICLE JOB PLACE ON WORKER (results/staged_a8pw/README.txt; the host screen results/a8_step1_1111.txt): with
 * PLACE AHEAD, more of a job's placement on its part, exact. Each part, after its last build: every job of its range placed ahead
 * gets step B's word operations (INC / CPYR) and their plain bytes into the span (dpl_radd_part_ahead_words). The last part to
 * finish: with SERIAL ORDER, the serial words of every job placed ahead from the predicted counter - the vehicles' base plus the
 * jobs before it (dpl_radd_part_ahead_serials), up to the first job that will run for real or makes a real draw record (after
 * it the counter is not known). The join then only allocates, compares the counter with the prediction (equal: nothing more;
 * else the serial pass as before), and runs the queue appends / flags / tallies in order. Each span word the parts write keeps
 * its old value in its part's log: a job not placed ahead after all (the span voided, a job that does not fit, a split flush
 * for real, an abort) has its words put back first, so the arena ends byte for byte as without the switch.
 * `int dpl_vehjob_placeworker = 1;` (menu PLACE ON WORKER, PG_DBG, default 1: exact; 0 = the join's path as before), read at
 * the fork. Counters: dpl_vehjob_pw_jobs (jobs whose words the parts did), _ser (whose serials), _undone, _full (a part's log
 * full: that job's words at the join), dpl_radd_part_pw_hits / _misses (the join's compares). */
int dpl_vehjob_placeworker = 1;
uint32_t dpl_vehjob_pw_jobs, dpl_vehjob_pw_ser, dpl_vehjob_pw_undone, dpl_vehjob_pw_full;
static int vp_pw_on, vp_pw_ser_on;                 /* (latched at the fork: PLACE AHEAD's span on and the switch; SERIAL ORDER's base) */
static uint32_t vp_pw_ser0;
static uint32_t vp_pw_left;                        /* (the parts with a range still building: the last one does the serials) */
static uint32_t vp_pw_frames;                      /* (forks with the switch on: the tests' mutants 48 / 49) */
static rn_pwlog vp_pwlog[VP_PARTS + 1u];
#if defined(XH_HARNESS)
int dpl_vehjob_pwmut;                              /* (tests, XH_VJ_PWMUT=n, the job's runs: 40 the parts' prediction off by one
                                                    * -> the join's compare fails and its serial pass rewrites them (exact), 41 that
                                                    * and the miss trusted (the wrong serials kept), 42 the words again at the
                                                    * join, 43 no CPYR on the part, 44 no plain bytes on the part, 45 serials claimed
                                                    * but not written, 46 no undo when the span is voided, 47 no undo for a job that
                                                    * is not placed after all, 48 the words refused on every other job of a part, by
                                                    * frame (as a full log), 49 that with the v1 bookkeeping: only pw cleared, the refused job's old
                                                    * [e0, e1) kept - Recchain's 11-11 finding) */
#define VP_PWMUT(n) (dpl_vehjob_pwmut == (n))
#else
#define VP_PWMUT(n) 0
#endif
/* a job's (half's) part side cleared when it is made: every field (v1 cleared pw only, so a job whose words did not fit its part's
 * log - its serials still written - kept an old frame's [e0, e1) for its undo; Recchain's review, 11-11) */
#define VP_PW_CLEAR(r) do { if (VP_PWMUT(49)) (r).pw = 0; else (r) = (vp_pwrec){ 0 }; } while (0)
static void vp_pw_undo(uint16_t part, const vp_pwrec *r)
{
    if (!r->pw) return;
    if (!VP_PWMUT(47)) {
        dpl_radd_part_ahead_undo(&vp_pwlog[part], r->s0, r->s1);
        dpl_radd_part_ahead_undo(&vp_pwlog[part], r->e0, r->e1);
    }
    __atomic_add_fetch(&dpl_vehjob_pw_undone, 1u, __ATOMIC_RELAXED);
}
static void vp_pw_undo_all(void)
{
    if (!vp_pw_on) return;
    for (unsigned j = 0; j < vp_njob; ++j) {
        vp_pw_undo(vp_job[j].part, &vp_job[j].pwr); vp_job[j].pwr.pw = 0;
        if (vp_job[j].split) { vp_pw_undo(vp_job[j].hb.part, &vp_job[j].hb.pwr); vp_job[j].hb.pwr.pw = 0; }
    }
}
/* (P2 11-17) REBASE HOLE SKIP (src/dpl_lod_offload_hle.c, dpl_offload_hole_skip): a job placed ahead moves the arena's count
 * over its blocks and their pads (dpl_radd_part_place_ahead's step A) while its records stay in the span, so [base + the count
 * before, base + the count after) of the live block - a HOLE - is written by nothing in this join, and nothing points into it
 * (its records are the span's). The join lists the holes for the next prepare's rebase to skip: guest addresses, in order
 * (the count only grows in the join), adjacent ones merged; jobs placed otherwise (staged, whole, for real) write their records
 * between them. dpl_arena_hole_base = the live block at the join (0: no list); dpl_arena_hole_over = 1: they did not fit or
 * the block changed (no skip). ONE join's list for ONE prepare: cleared at the join's start, at every fork (with
 * dpl_arena_span) and at the fork's failure, consumed by the prepare, dropped by a frame without one (dpl_offload_noprep, a
 * failed prepare). Always kept (two loads and a few stores a job placed ahead); only the offload's switch reads it. */
#define DPL_ARENA_HOLES 64u
uint32_t dpl_arena_hole[DPL_ARENA_HOLES][2], dpl_arena_nhole, dpl_arena_hole_base, dpl_arena_hole_over;
static void vj_hole_clear(void) { dpl_arena_nhole = 0u; dpl_arena_hole_base = 0u; dpl_arena_hole_over = 0u; }
static void vj_hole_add(uint32_t u0, uint32_t u1)  /* (the arena's counts before / after a job placed ahead) */
{
    if (u1 <= u0 || dpl_arena_hole_over) return;
    const uint32_t base = vp_r32(0x003E5080u);
    if (!dpl_arena_hole_base) { dpl_arena_hole_base = base; dpl_arena_nhole = 0u; }
    else if (dpl_arena_hole_base != base) { dpl_arena_hole_over = 1u; return; }   /* (not expected: one block a join) */
    const uint32_t a = base + u0, e = base + u1;
    if (dpl_arena_nhole && dpl_arena_hole[dpl_arena_nhole - 1u][1] == a) { dpl_arena_hole[dpl_arena_nhole - 1u][1] = e; return; }
    if (dpl_arena_nhole == DPL_ARENA_HOLES) { dpl_arena_hole_over = 1u; return; }
    dpl_arena_hole[dpl_arena_nhole][0] = a; dpl_arena_hole[dpl_arena_nhole][1] = e; ++dpl_arena_nhole;
}
/* (P2 2026-12-11) VEHICLE JOB SPAN BUILD (menu; results/vehjob_span_1211/README.txt): with PLACE AHEAD's span, 2b builds each record where
 * it stays - no private copy, no byte states, no prep / preplace / second write - and the join only moves the arena's count and runs the
 * queue appends, flags and tallies in order (dpl_radd_part_place_span). A part takes the span in chunks off its shared cursor. A job
 * built so has pst 3; one that is refused, does not fit or loses the span runs for real, as today (a refused build's bytes stay in the
 * span, named by nothing). PLACE AHEAD's class: the same records at other addresses, in an order of the parts' making; not strictly
 * exact. `int dpl_vehjob_span` (default 1), read once at the fork; without a span (PLACE AHEAD off, or it did not fit) the frame builds
 * as before. */
#if defined(XH_HARNESS)
int dpl_vehjob_span = 0;
#else
int dpl_vehjob_span = 1;   /* the Vita: = the menu row's default 1 (12-14); the PC tests keep theirs and set it themselves */
#endif
static int vp_sb_on;                               /* (this frame's jobs build in the span: the parts latch it into pp->span) */
static uint32_t vp_sb_base;                        /* (the arena's base at the fork) */
/* 2c for one job (j its index) */
/* 2c: a built job's placement - from its part's staging, else the whole way */
static int vp_place(xctx *c, const vp_job_t *J)
{
    if (J->pst == 3) {                             /* (SPAN BUILD: the records are in place) */
        const uint32_t u0 = vp_r32(0x003E5088u);
        if (!dpl_radd_part_place_span(c, &vp_rn(J->part), &J->m0, &J->m1, J->pwr.pw, J->pwr.pred)) return 0;
        vj_hole_add(u0, vp_r32(0x003E5088u));      /* (HOLE SKIP, as below) */
        ++dpl_vehpar_pstaged; ++dpl_vehjob_pa_jobs;
        return 1;
    }
    if (J->pst == 2) {                             /* (PLACE AHEAD: its bytes placed on its part; the count, B, the serials) */
        const uint32_t u0 = vp_r32(0x003E5088u);   /* (HOLE SKIP: the count before step A) */
        if (J->pwr.pw) {                           /* (PLACE ON WORKER: its words / serials too) */
            unsigned pw = J->pwr.pw; uint32_t pred = J->pwr.pred;
            if (VP_PWMUT(41)) pw |= 4u;
            if (VP_PWMUT(42)) pw &= ~1u;
            if (!dpl_radd_part_place_ahead_pw(c, &vp_rn(J->part), &J->m0, &J->m1, &vp_prep(J->part), J->pb0, J->pb1, pw, pred)) {
                vp_pw_undo(J->part, &J->pwr);
                return 0;
            }
        } else if (!dpl_radd_part_place_ahead(c, &vp_rn(J->part), &J->m0, &J->m1, &vp_prep(J->part), J->pb0, J->pb1)) return 0;
        vj_hole_add(u0, vp_r32(0x003E5088u));      /* (HOLE SKIP: [u0, the count after) - its blocks and pads, never written) */
        ++dpl_vehpar_pstaged; ++dpl_vehjob_pa_jobs;
        return 1;
    }
    if (J->pst > 0) { ++dpl_vehpar_pstaged; return dpl_radd_part_place_prep(c, &vp_rn(J->part), &J->m0, &J->m1, &vp_prep(J->part), J->pb0, J->pb1); }
    if (J->pst < 0) { ++dpl_radd_part_unplaced; return 0; }
    return dpl_radd_part_place(c, &vp_rn(J->part), &J->m0, &J->m1);
}
/* (recchain) half B of a split flush as a job of its own, for vp_place */
static vp_job_t vp_half_b(const vp_job_t *J)
{
    vp_job_t B = *J;
    B.m0 = J->hb.m0; B.m1 = J->hb.m1; B.part = J->hb.part; B.pst = J->hb.pst; B.pb0 = J->hb.pb0; B.pb1 = J->hb.pb1;
    B.pairs = J->hb.pairs; B.real = J->hb.real; B.split = 0; B.pwr = J->hb.pwr;
    return B;
}
/* (recchain) 2c for a split flush: both halves built and staged, both fitting the real arena -> A placed, then B (the
 * flush's own order); 1 placed, 0 the flush runs for real (nothing written) */
static int vp_place_split0(xctx *c, const vp_job_t *J);
static int vp_place_split(xctx *c, const vp_job_t *J)
{
    const int r = vp_place_split0(c, J);
    if (!r) { vp_pw_undo(J->part, &J->pwr); vp_pw_undo(J->hb.part, &J->hb.pwr); }   /* (PLACE ON WORKER: the flush for real) */
    return r;
}
static int vp_place_split0(xctx *c, const vp_job_t *J)
{
    if (J->real || J->hb.real || J->pst <= 0 || J->hb.pst <= 0) return 0;
    uint32_t used = 0;
    if (VJ_SMUT(15)) return 0;                     /* (the test of a half that does not fit: the flush for real) */
    if (VJ_SMUT(16)) { vp_place(c, J); return 0; }   /* (its wrong form: A placed, then the flush for real) */
    if (J->pst == 3) {                             /* (SPAN BUILD: both halves; a frame's jobs are all built one way) */
        if (J->hb.pst != 3 || !dpl_radd_part_fit_span(c, &vp_rn(J->part), &J->m0, &J->m1, &used, 1) ||
            !dpl_radd_part_fit_span(c, &vp_rn(J->hb.part), &J->hb.m0, &J->hb.m1, &used, 0)) return 0;
    } else
    if (!VJ_SMUT(14) && (!dpl_radd_part_fit_prep(c, &vp_prep(J->part), J->pb0, J->pb1, &used, 1) ||
                         !dpl_radd_part_fit_prep(c, &vp_prep(J->hb.part), J->hb.pb0, J->hb.pb1, &used, 0))) return 0;
    const vp_job_t B = vp_half_b(J);
    if (VJ_SMUT(11)) { if (!vp_place(c, &B)) return 0; vp_place(c, J); return 1; }
    if (!vp_place(c, J)) return 0;                 /* (cannot fail after the fit check) */
    vp_place(c, &B);
    return 1;
}
static void vp_job_do(xctx *c, vp_job_t *J, unsigned j)
{
    if (J->kind == 1u) {
        const uint8_t *const R = vp_jring[J->idx];
        VP_CYC0(tp_);
        if (J->split) {
            if (vp_place_split(c, J)) {
                vp_flags_back(R, vp_jflag[J->idx], j);
                ++dpl_vehpar_jobs; ++dpl_vehjob_fsplits;
                VP_CYC1(tp_, 5);
                return;
            }
            ++dpl_vehjob_fsplit_real;
            if (J->real || J->hb.real) ++dpl_vehjob_fsplit_refused;
        } else
        if (!J->real && vp_place(c, J)) {
            vp_flags_back(R, vp_jflag[J->idx], j);
            ++dpl_vehpar_jobs;
            VP_CYC1(tp_, 5);
            return;
        }
        ++dpl_vehpar_jobs_real;                    /* for real: its entries in the ring for the call, the ring put back */
        uint32_t post[0x40u];
        vp_gread(vp_jsave, vp.ring, VP_RING_BYTES);
        vp_gwrite(vp.ring, R, VP_RING_BYTES);
        { VP_CYC0(tr_); vp_flush_real(c, J->view, J->esp, J->cnt); VP_CYC1(tr_, 6); }
        for (uint32_t i = 0; i < 0x40u; ++i) post[i] = vp_r32(vp.ring + 0x70u * i + 0x60u);
        vp_gwrite(vp.ring, vp_jsave, VP_RING_BYTES);
        vp_flags_back(R, post, j);
        return;
    }
    VP_CYC0(td_);
    if (!J->real && (!J->pairs || vp_place(c, J))) {
        ++dpl_vehpar_djobs;
        VP_CYC1(td_, 7);
        if (J->rec2) { VP_CYC0(tq_); vp_draw_record_real(c, J); VP_CYC1(tq_, 8); }
        return;
    }
    ++dpl_vehpar_djobs_real;
    { uint8_t f_[VP_FRAME]; for (uint32_t o = 0; o < VP_FRAME; o += 4u) { uint32_t w; memcpy(&w, vp_jframe[J->idx] + o, 4); w = vp_rebase(w, o); memcpy(f_ + o, &w, 4); } vp_gwrite(J->ptr, f_, VP_FRAME); }
    if (J->light && !VJ_MUT7) vp_ls_real(c, J->lenv, J->ptr, J->lesp, J->lpt, J->lout);   /* (F1: deferred to here) */
    VP_RB_LIVE(J->ptr);
    const xctx before = *c;
    c->r[4] = J->esp;
    vp_w32(J->esp, 0x0018A4AEu); vp_w32(J->esp + 4u, J->ptr);
    c->r[1] = J->view;
    { VP_CYC0(tw_); vp_call(c, vp_r32(vp_r32(J->view) + 0x28u)); VP_CYC1(tw_, 9); }
    *c = before;
    ++dpl_vehpar_draws;
}
/* 2b: a built job's placement staged on its part (the join then allocates, runs the ordered operations and writes) */
static void vp_stage(xctx *wc, const rn_part *pp, rn_prep *pr, vp_job_t *J)
{
    uint32_t b0 = 0, b1 = 0;
    if (pp->span) { J->pst = 3; J->pb0 = J->pb1 = 0; return; }   /* (SPAN BUILD: in place already) */
    const int s = VP_MUT(26) ? 2 : dpl_radd_part_prep(wc, pp, &J->m0, &J->m1, pr, &b0, &b1);
    J->pst = (int8_t)(s == 1 ? 1 : s == 0 ? -1 : 0); J->pb0 = b0; J->pb1 = b1;
    if (s == 2) __atomic_add_fetch(&dpl_vehpar_pfull, 1u, __ATOMIC_RELAXED);
    if (s == 1 && vp_pa_on &&                      /* (PLACE AHEAD: its bytes into the span now: pst 2) */
        dpl_radd_part_preplace(wc, pp, &J->m0, &J->m1, pr, b0, b1, &vp_pa_cur, vp_pa_top)) J->pst = 2;
}
/* (P2 2026-11-10, the join-work screen's step 1: results/f1_joinwork_screen_1110.txt) WHY A JOB RUNS FOR REAL at the join, on the
 * device. Counters only: one increment where a job is made real, and a store of 0 before each flush build; nothing else on the built
 * path. dpl_vehjob_rf[k], jobs made real: 0 a flush of another view kind (2a), 1 the late join's budget, 2 no part arena, 3 a flush not
 * tried, 4 a helper's range not built, 5 a flush's build refused, 6 a draw's build refused. A refused flush's site goes into its part's
 * table of 16 (kind, line, address, return address) with a count: the records' part mode (dpl_radd_part_refusal: kind 1 store / 2 read /
 * 3 copy / 4 abort / 6 component / 0 an abort without a site, e.g. the op log full; the line; the address page), else 7 the cull's tally
 * log full, 9 the cull's own refusal; a flush of another view kind is kind 8 (its [vtbl+34h], the vtable). Each table has one writer
 * (its part, by c->par); dpl_vehjob_refusals_fmt (the port's 5 s line) reads them, merges the parts and sorts there. */
uint32_t dpl_vehjob_rf[8];
extern uint32_t dpl_radd_part_refusal[8][4];       /* (dpl_radd_native_hle.c: a part's last refused build) */
extern int dpl_radd_part_arena;                    /* (dpl_radd_native_hle.c, JOIN WORK step 2: the arena's flags as the fork saw them) */
#define VJ_RF_SITES 16u
typedef struct { uint32_t kind, line, a, r, n; } vj_rf_site;
static vj_rf_site vj_rft[8][VJ_RF_SITES];
static uint32_t vj_rf_other[8];
static void vj_rf_add(unsigned p, uint32_t kind, uint32_t line, uint32_t a, uint32_t r)
{
    vj_rf_site *const T = vj_rft[p & 7u];
    for (unsigned i = 0; i < VJ_RF_SITES; ++i) {
        const uint32_t n = __atomic_load_n(&T[i].n, __ATOMIC_RELAXED);
        if (!n) { T[i].kind = kind; T[i].line = line; T[i].a = a; T[i].r = r; __atomic_store_n(&T[i].n, 1u, __ATOMIC_RELEASE); return; }
        if (T[i].kind == kind && T[i].line == line && T[i].a == a && T[i].r == r) { __atomic_add_fetch(&T[i].n, 1u, __ATOMIC_RELAXED); return; }
    }
    __atomic_add_fetch(&vj_rf_other[p & 7u], 1u, __ATOMIC_RELAXED);
}
static inline void vj_rf_count(unsigned k) { __atomic_add_fetch(&dpl_vehjob_rf[k], 1u, __ATOMIC_RELAXED); }
static inline void vj_rf_clear(const xctx *wc) { dpl_radd_part_refusal[wc->par & 7u][1] = 0; }
/* a flush whose build returned -1 (dpl_cull_part_flush): the records' refusal if they made one, else the cull's */
static void vj_rf_flush(const xctx *wc, const rn_part *pp)
{
    const unsigned p = wc->par & 7u;
    const uint32_t *const R = dpl_radd_part_refusal[p];
    vj_rf_count(5u);
    if (R[1]) vj_rf_add(p, R[0], R[1], R[0] == 5u ? R[2] : R[2] >> 12, R[3]);   /* (5: the real arena's state, whole) */
    else vj_rf_add(p, pp->refused & 0x80000000u ? 7u : 9u, 0u, 0u, 0u);
}
/* a flush of another view kind (2a, the job's part or core 0) */
static void vj_rf_view(const xctx *c, uint32_t tgt)
{
    vj_rf_count(0u);
    vj_rf_add(c->par, 8u, 0u, vp_r32(vp_r32(tgt) + 0x34u), vp_r32(tgt));
}
static int vl_over(void);                          /* (VEHICLE JOB LATE JOIN's budget, below) */
/* (PLACE ON WORKER) the serials of one job or half placed ahead, from *pred; *pred past its serials */
static void vp_pw_ser1(int8_t pst, uint16_t part, const rn_pmark *m0, const rn_pmark *m1, uint32_t pb0, uint32_t pb1, vp_pwrec *R,
                       uint32_t *pred)
{
    if (pst == 2) {
        rn_pwlog *const lg = &vp_pwlog[part];
        const uint32_t e0 = lg->n;
        const uint32_t wp = *pred + (VP_PWMUT(40) || VP_PWMUT(41));   /* (the tests' wrong prediction) */
        if (VP_PWMUT(45)) { R->pw |= 2u; R->pred = *pred; R->s0 = R->s1 = e0; }   /* (the test: claimed, not written) */
        else if (dpl_radd_part_ahead_serials(&vp_rn(part), m0, &vp_prep(part), pb0, pb1, wp, lg)) {
            R->pw |= 2u; R->pred = wp; R->s0 = e0; R->s1 = lg->n;
            __atomic_add_fetch(&dpl_vehjob_pw_ser, 1u, __ATOMIC_RELAXED);
        } else __atomic_add_fetch(&dpl_vehjob_pw_full, 1u, __ATOMIC_RELAXED);
    }
    if (pst == 3) {                                /* (SPAN BUILD: the part's list of serial words) */
        const rn_part *const pp = &vp_rn(part);
        const uint32_t wp = *pred + (VP_PWMUT(40) != 0);
        for (uint32_t i = m0->nserial; i < m1->nserial; ++i) vp_w32(pp->sera[i], wp + (i - m0->nserial));
        R->pw |= 2u; R->pred = wp; R->s0 = R->s1 = vp_pwlog[part].n;   /* (nothing to undo: no block is named unless it is placed) */
        __atomic_add_fetch(&dpl_vehjob_pw_ser, 1u, __ATOMIC_RELAXED);
    }
    *pred += m1->nserial - m0->nserial;
}
/* (PLACE ON WORKER) the last part, every part's builds done: the jobs' serials in the join's order. The counter at a job's
 * placement is the vehicles' base (SERIAL ORDER) plus the serials of the jobs placed before it; known up to a job that will run
 * for real (built or not) or makes a real draw record - the join compares anyway */
static void vp_pw_serials(void)
{
    uint32_t pred = vp_pw_ser0;
    for (unsigned j = 0; j < vp_njob; ++j) {
        vp_job_t *const J = &vp_job[j];
        if (J->real) break;
        if (J->kind == 1u && J->split) {
            if (J->hb.real || J->pst <= 0 || J->hb.pst <= 0) break;   /* (vp_place_split: for real) */
            vp_pw_ser1(J->pst, J->part, &J->m0, &J->m1, J->pb0, J->pb1, &J->pwr, &pred);
            vp_pw_ser1(J->hb.pst, J->hb.part, &J->hb.m0, &J->hb.m1, J->hb.pb0, J->hb.pb1, &J->hb.pwr, &pred);
            continue;
        }
        if (J->kind == 2u && !J->pairs) { if (J->rec2) break; continue; }   /* (no records; a real one after it) */
        if (J->pst < 0) break;                     /* (refused by its staging: for real at the join) */
        vp_pw_ser1(J->pst, J->part, &J->m0, &J->m1, J->pb0, J->pb1, &J->pwr, &pred);
        if (J->kind == 2u && J->rec2) break;       /* (its record for real after its placement) */
    }
}
/* (P2 11-17) 2b BY CLASS, with VEHICLE JOB TIMING (dpl_vehjob_tsplit; the port's 5 s line: dpl_vehjob_classes_fmt): each part's
 * microseconds and jobs, [0] the set-up (the last run's state map cleared), [1] flushes (halves included), [2] draws that record,
 * [3] draws that record nothing (culled), [4] jobs made real on the part (refused, the budget, no arena), [5] PLACE ON WORKER's
 * words and serials after the loop. Counters only: two clock reads a job, nothing with the switch off. Each part writes its row. */
uint64_t dpl_vehjob_cls_us[VP_PARTS + 1u][6];
uint32_t dpl_vehjob_cls_n[VP_PARTS + 1u][6];
extern int dpl_vehjob_tsplit;
static inline uint64_t vj_now(void);
static unsigned vj_cls(const vp_job_t *J, unsigned hb)
{
    if (hb ? J->hb.real : J->real) return 4u;
    if (J->kind == 2u) return J->pairs ? 2u : 3u;
    return 1u;
}
#define VJ_CLS_NOTE(part, c_, t_, t0_) do { dpl_vehjob_cls_us[(part)][(c_)] += (t_) - (t0_); ++dpl_vehjob_cls_n[(part)][(c_)]; } while (0)
/* 2b on part `part`: its share of the jobs that are not real, in order */
static void vp_job_run(xctx *wc, void *ctxp, unsigned part, unsigned parts)
{
    (void)ctxp;
    const dpl_par_part_t *const pd = dpl_par_part(part);
    rn_part *const pp = &vp_rn(part);
    const int ts_ = dpl_vehjob_tsplit && part <= VP_PARTS;   /* (2b BY CLASS) */
    uint64_t tc_ = ts_ ? vj_now() : 0u; unsigned kc_ = ~0u;
    const int keep_ = vp_keep[part];               /* (STEAL: a thief's next stolen job, after its earlier ones) */
    if (!keep_ && !pp->span) memset(pp->st, 0, pp->used);       /* (the last run's states; a SPAN BUILD run left none) */
    const uint32_t G = (pd->esp0 - 0x200u - VP_RING_BYTES) & ~15u, E = G - 0x10u, top = E - 0x8000u;
    const uint32_t sb_b_ = pp->base - pp->sbase, sb_c_ = pp->cap;   /* (SPAN BUILD: a thief's chunk so far) */
    pp->base = (pd->stack_limit + 0x100u + 15u) & ~15u;
    pp->cap = top > pp->base ? (top - pp->base) & ~15u : 0u;
    if (pp->cap > RN_PART_ARENA) pp->cap = RN_PART_ARENA;
    if (!keep_) { pp->used = 0; pp->nserial = 0; pp->nop = 0; pp->refused = 0; }
    pp->slo = pp->base + pp->cap; pp->shi = pd->stack_base; pp->sink = pp->slo + 0x10u;
    pp->span = (uint32_t)vp_sb_on;
    if (pp->span && pp->cap) {                     /* (SPAN BUILD: the store check's range empty until the part's first chunk; a thief's
                                                    * next job goes on in its chunk) */
        pp->sbase = vp_sb_base; pp->pcur = &vp_pa_cur; pp->ptop = vp_pa_top;
        if (!keep_) { pp->scur = pp->send = pp->nown = 0; }
        pp->base = pp->sbase + (keep_ ? sb_b_ : 0u); pp->cap = keep_ ? sb_c_ : 0u;
    } else if (!pp->cap) pp->span = 0;             /* (no stack room: the jobs for real, below) */
    rn_prep *const pr = &vp_prep(part);
    if (!keep_) { pr->nb = 0; pr->nsp = 0; }
    (void)parts;
#if defined(XH_HARNESS)
    uint64_t tk_ = __builtin_readcyclecounter(); unsigned kk_ = ~0u;   /* (tests: each job's build, dpl_vehpar_jcyc) */
#endif
    if (ts_) { const uint64_t t_ = vj_now(); VJ_CLS_NOTE(part, 0u, t_, tc_); tc_ = t_; }
    const int cw_ = vj_cw_on && vj_cw_live[part] && !keep_;   /* (STEAL: the range's front by claims) */
    for (unsigned k = vp_flo[part]; cw_ ? vj_claim_front(part, k) : k < vp_fhi[part]; ++k) {
        vp_job_t *const J = &vp_job[VP_FJ_J(vp_fj[k])];
        const unsigned hb = (vp_fj[k] & VP_FJ_B) != 0u;   /* (recchain) half B of a split flush */
        if (ts_) {                                 /* (2b BY CLASS: the last job's time, by its class now that it is built) */
            const uint64_t t_ = vj_now();
            if (kc_ != ~0u) VJ_CLS_NOTE(part, vj_cls(&vp_job[VP_FJ_J(vp_fj[kc_])], (vp_fj[kc_] & VP_FJ_B) != 0u), t_, tc_);
            tc_ = t_; kc_ = k;
        }
        VJ_HOLD0(2, part);
        if (vl_over()) { vj_rf_count(1u); if (hb) J->hb.real = 1; else J->real = 1; continue; }   /* (LATE JOIN's budget: for real at the join) */
#if defined(XH_HARNESS)
        { const uint64_t t_ = __builtin_readcyclecounter(); if (kk_ != ~0u) dpl_vehpar_jcyc[kk_] += t_ - tk_; tk_ = t_; kk_ = k; }
#endif
        if (!pp->cap && !pp->span) { vj_rf_count(2u); if (hb) J->hb.real = 1; else J->real = 1; continue; }
        if (J->split) {                            /* (recchain) a half: its entries of the ring copy, its own log */
            const uint32_t e0 = VJ_SMUT(13) && hb ? 0u : vp_half_e0(J, hb), n = vp_half_n(J, hb);
            vp_gwrite(G, vp_jring[J->idx], VP_RING_BYTES);
            const rn_pmark m0 = rn_part_mark(pp);
#if defined(XH_HARNESS)
            memset(dpl_radd_part_why, 0, sizeof dpl_radd_part_why);
#endif
            vj_rf_clear(wc);
            const int r = VP_MUT(22) ? -1 : dpl_cull_part_flush(wc, J->view, G + e0 * 0x70u, n, E, pp);
#if defined(XH_HARNESS)
            if (r < 0 && dpl_vehpar_nwhy < 64u) { memcpy(dpl_vehpar_why[dpl_vehpar_nwhy], dpl_radd_part_why, 12); ++dpl_vehpar_nwhy; }
#endif
            rn_pmark m0d = m0;
            if (r < 0) { vj_rf_flush(wc, pp); rn_part_drop(pp, &m0d); if (hb) J->hb.real = 1; else J->real = 1; continue; }
            const rn_pmark m1 = rn_part_mark(pp);
            uint32_t b0 = 0, b1 = 0;
            const int s = pp->span ? 3 : VP_MUT(26) ? 2 : dpl_radd_part_prep(wc, pp, &m0, &m1, pr, &b0, &b1);
            if (s == 2) __atomic_add_fetch(&dpl_vehpar_pfull, 1u, __ATOMIC_RELAXED);
            int8_t pst = (int8_t)(s == 3 ? 3 : s == 1 ? 1 : s == 0 ? -1 : 0);
            if (s == 1 && vp_pa_on &&              /* (PLACE AHEAD, as vp_stage) */
                dpl_radd_part_preplace(wc, pp, &m0, &m1, pr, b0, b1, &vp_pa_cur, vp_pa_top)) pst = 2;
            if (hb) { J->hb.m0 = m0; J->hb.m1 = m1; J->hb.part = (uint16_t)part; J->hb.pairs = (uint32_t)r; J->hb.pst = pst; J->hb.pb0 = b0; J->hb.pb1 = b1; }
            else { J->m0 = m0; J->m1 = m1; J->part = (uint16_t)part; J->pairs = (uint32_t)r; J->pst = pst; J->pb0 = b0; J->pb1 = b1; }
            const uint32_t f0 = vp_half_e0(J, hb), f1 = hb ? 0x40u : vp_half_e0(J, 1u);   /* (its entries' flags; B: to 40h) */
            if (!(VJ_SMUT(12) && hb)) for (uint32_t i = f0; i < f1; ++i) vp_jflag[J->idx][i] = vp_r32(G + 0x70u * i + 0x60u);
            continue;
        }
        if (J->kind == 2u) {                       /* a draw: its instance on the part's stack */
            vp_gwrite(G, vp_jframe[J->idx], VP_FRAME);
            J->m0 = rn_part_mark(pp);
#if defined(XH_HARNESS)
            memset(dpl_radd_part_why, 0, sizeof dpl_radd_part_why);
#endif
            const int r = VP_MUT(24) ? -1 : dpl_cull_part_draw(wc, J->view, G, E, pp, &J->model);
#if defined(XH_HARNESS)
            if (r < 0 && dpl_vehpar_nwhy < 64u) { memcpy(dpl_vehpar_why[dpl_vehpar_nwhy], dpl_radd_part_why, 12); ++dpl_vehpar_nwhy; }
#endif
            if (r < 0) { vj_rf_count(6u); rn_part_drop(pp, &J->m0); J->real = 1; continue; }
            J->m1 = rn_part_mark(pp); J->pairs = J->m1.nop != J->m0.nop; J->part = (uint16_t)part; J->rec2 = r == 2;
            if (J->pairs) vp_stage(wc, pp, pr, J);
            continue;
        }
        vp_gwrite(G, vp_jring[J->idx], VP_RING_BYTES);
        J->m0 = rn_part_mark(pp);
#if defined(XH_HARNESS)
        memset(dpl_radd_part_why, 0, sizeof dpl_radd_part_why);
#endif
        vj_rf_clear(wc);
        const int r = VP_MUT(22) ? -1 : dpl_cull_part_flush(wc, J->view, G, J->cnt, E, pp);
#if defined(XH_HARNESS)
        if (r < 0 && dpl_vehpar_nwhy < 64u) { memcpy(dpl_vehpar_why[dpl_vehpar_nwhy], dpl_radd_part_why, 12); ++dpl_vehpar_nwhy; }
#endif
        if (r < 0) { vj_rf_flush(wc, pp); rn_part_drop(pp, &J->m0); J->real = 1; continue; }
        J->m1 = rn_part_mark(pp); J->pairs = (uint32_t)r; J->part = (uint16_t)part;
        vp_stage(wc, pp, pr, J);
        for (uint32_t i = 0; i < 0x40u; ++i) vp_jflag[J->idx][i] = vp_r32(G + 0x70u * i + 0x60u);
    }
#if defined(XH_HARNESS)
    if (kk_ != ~0u) dpl_vehpar_jcyc[kk_] += __builtin_readcyclecounter() - tk_;
#endif
    if (ts_) {                                     /* (2b BY CLASS: the last job; then the tail below) */
        const uint64_t t_ = vj_now();
        if (kc_ != ~0u) VJ_CLS_NOTE(part, vj_cls(&vp_job[VP_FJ_J(vp_fj[kc_])], (vp_fj[kc_] & VP_FJ_B) != 0u), t_, tc_);
        tc_ = t_;
    }
    if (vp_pw_on) {                                /* (PLACE ON WORKER: this part's words; the last part, every job's serials) */
        rn_pwlog *const lg = &vp_pwlog[part];
        const unsigned slip = VP_PWMUT(43) ? 1u : VP_PWMUT(44) ? 2u : 0u;
        for (unsigned k = vp_flo[part]; k < vp_fhi[part]; ++k) {
            vp_job_t *const J = &vp_job[VP_FJ_J(vp_fj[k])];
            const unsigned hb = (vp_fj[k] & VP_FJ_B) != 0u;
            const int8_t pst = hb ? J->hb.pst : J->pst;
            if (pst < 2 || (hb ? J->hb.real : J->real)) continue;
            VJ_HOLD0(8, part);
            vp_pwrec *const R = hb ? &J->hb.pwr : &J->pwr;
            const uint32_t e0 = lg->n;
            if (pst == 3) { R->pw = 1u; R->e0 = R->e1 = e0; R->s0 = R->s1 = 0u; __atomic_add_fetch(&dpl_vehjob_pw_jobs, 1u, __ATOMIC_RELAXED); continue; }   /* (SPAN BUILD: no words left) */
            const int refuse = (VP_PWMUT(48) || VP_PWMUT(49)) && ((k + vp_pw_frames) & 1u);   /* (the tests' full log, every other job,
                                                                                               * alternating by frame) */
            if (!refuse && dpl_radd_part_ahead_words(pp, hb ? &J->hb.m0 : &J->m0, hb ? &J->hb.m1 : &J->m1, pr, hb ? J->hb.pb0 : J->pb0,
                                                     hb ? J->hb.pb1 : J->pb1, lg, slip)) {
                R->pw = 1u; R->e0 = e0; R->e1 = lg->n; R->s0 = R->s1 = 0u;
                __atomic_add_fetch(&dpl_vehjob_pw_jobs, 1u, __ATOMIC_RELAXED);
            } else {                               /* (its words at the join; an empty words range for its undo) */
                if (!VP_PWMUT(49)) { R->pw = 0u; R->e0 = R->e1 = e0; }
                __atomic_add_fetch(&dpl_vehjob_pw_full, 1u, __ATOMIC_RELAXED);
            }
        }
        if (__atomic_sub_fetch(&vp_pw_left, 1u, __ATOMIC_ACQ_REL) == 0u && vp_pw_ser_on) vp_pw_serials();
    }
    if (ts_) { const uint64_t t_ = vj_now(); VJ_CLS_NOTE(part, 5u, t_, tc_); }   /* (2b BY CLASS: PLACE ON WORKER's tail) */
}
/* the pending jobs: 2b on the parts (at_end: phase 2's walk is over, the parts' stacks are free), else every job for
 * real at once; then 2c in order */
static void vp_drain(xctx *c, int at_end)
{
    if (!vp_njob) return;
    ++dpl_vehpar_drains;
    vp_nfj = 0;
    uint32_t wsum = 0;
    for (unsigned j = 0; j < vp_njob; ++j) {
        if (!at_end) vp_job[j].real = 1;
        if (!vp_job[j].real) { vp_fj[vp_nfj++] = (uint16_t)j; wsum += vp_job[j].kind == 1u ? 64u : 1u; }
    }
    if (vp_nfj) {                                  /* contiguous ranges by weight (a flush ~ 64 records, a draw 1) */
        const unsigned parts = vp_nfj < vp.parts ? vp_nfj : vp.parts;
        uint32_t acc = 0; unsigned p = 1;
        vp_fk[0] = 0;
        for (unsigned k = 0; k < vp_nfj && p < parts; ++k) {
            acc += vp_job[vp_fj[k]].kind == 1u ? 64u : 1u;
            while (p < parts && acc * parts >= wsum * p) vp_fk[p++] = k + 1u;
        }
        while (p <= parts) vp_fk[p++] = vp_nfj;
        for (unsigned q = 0; q < parts; ++q) { vp_flo[q] = vp_fk[q]; vp_fhi[q] = vp_fk[q + 1u]; }
        VP_CYC0(t2b_);
        dpl_par_run_typed(vp_job_run, c, NULL, parts);
        VP_CYC1(t2b_, 3);
    }
    VP_CYC0(t2c_);
    for (unsigned j = 0; j < vp_njob; ++j) vp_job_do(c, &vp_job[j], VP_MUT(23) ? 0x7FFFFFFFu : j);
    VP_CYC1(t2c_, 4);
    vp_njob = vp_nflush = vp_ndraw = 0;
    memset(vp_slot_job, 0, sizeof vp_slot_job);
}
/* 2a: a flush becomes a job (the ring copied as the flush finds it) */
static void vp_flush_job(xctx *c, uint32_t tgt, uint32_t esp)
{
    if (vp_njob == VP_JOBS || vp_nflush == VP_JFLUSH) { if (vp.vjob) { vj_full(); return; } vp_drain(c, 0); }
    vp_job_t *const J = &vp_job[vp_njob++];
    J->kind = 1; J->view = tgt; J->esp = esp; J->ptr = 0; J->idx = vp_nflush++; J->pairs = 0; J->part = 0; J->cnt = 0x40u; J->pst = 0; J->split = 0;
    VP_PW_CLEAR(J->pwr);
    J->real = vp_r32(vp_r32(tgt) + 0x34u) != 0x00250F80u;   /* (another view kind's flush: for real) */
    if (J->real) vj_rf_view(c, tgt);
#if defined(XH_HARNESS)
    if (dpl_vehpar_tflags) dpl_vehpar_tflags_apply(vp.ring);
#endif
    vp_gread(vp_jring[J->idx], vp.ring, VP_RING_BYTES);
}
/* 2a: a draw becomes a job (its instance as the call would find it) */
static uint32_t vp_lh_car;                         /* (T2.1 LAYOUT HITS: the car vj_phase2 is on) */
static void vp_draw_job(xctx *c, uint32_t obj, uint32_t esp, uint32_t ptr)
{
    if (vp_njob == VP_JOBS || vp_ndraw == VP_JDRAW) { if (vp.vjob) { vj_full(); return; } vp_drain(c, 0); }
    vp_job_t *const J = &vp_job[vp_njob++];
    J->kind = 2; J->view = obj; J->esp = esp; J->ptr = ptr; J->idx = vp_ndraw++; J->pairs = 0; J->part = 0; J->cnt = 0; J->pst = 0; J->split = 0;
    VP_PW_CLEAR(J->pwr);
    J->light = 0;
    J->lcar = vp.vjob ? vp_lh_car : 0u;
    J->real = vp.jobs < 2 || vp_r32(vp_r32(obj) + 0x28u) != 0x00251A20u;
    vp_gread(vp_jframe[J->idx], ptr, VP_FRAME);
}

/* the part's adds [*a, to) into the real ring (esp_s: the stack phase 2 calls from) */
static void vp_adds(xctx *c, const vp_part_t *P, uint32_t *a, uint32_t to, uint32_t esp_s, uint32_t E)
{
    for (uint32_t i = *a; i < to; ++i) {
        uint32_t cnt = vp_r32(vp.ctx + 0xA4u);
        if (cnt == (VP_MUT(9) ? 0x3Fu : 0x40u) && vp.jobs) {   /* stage 2: the flush as a job */
            const uint32_t tgt = vp_r32(vp.ctx + 0xA0u);
            vp_w32(vp.ctx + 0xA4u, 0u);
            vp_flush_job(c, tgt, P->aesp[i] ? E + P->aesp[i] : esp_s - 12u);
            vp_w32(vp.ctx + 0xA4u, 0u);
            cnt = 0;
        } else if (cnt == (VP_MUT(9) ? 0x3Fu : 0x40u)) {   /* 0x18A4D0: count 0, ctx+A0's vtbl+34h(ring, 40h), count 0 */
            const uint32_t tgt = vp_r32(vp.ctx + 0xA0u);
            vp_w32(vp.ctx + 0xA4u, 0u);
            const xctx before = *c;
            c->r[4] = P->aesp[i] ? E + P->aesp[i] : esp_s - 12u;   /* (the add's 0x18A1C0 frame: ebp - 144h) */
            vp_w32(c->r[4], 0x0018A4E7u); vp_w32(c->r[4] + 4u, vp.ring); vp_w32(c->r[4] + 8u, 0x40u);
            c->r[1] = tgt;
            const uint32_t lo = c->r[4] - VP_FLUSH_REACH;  /* its dead stack put back after (the serial loop's is not) */
            vp_gread(vp_flush_save, lo, VP_FLUSH_REACH);
            { VP_CYC0(t1f_); vp_call(c, vp_r32(vp_r32(tgt) + 0x34u)); VP_CYC1(t1f_, 10); }
            if (!VP_MUT(11)) vp_gwrite(lo, vp_flush_save, VP_FLUSH_REACH);
            *c = before;
            vp_w32(vp.ctx + 0xA4u, 0u);
            cnt = 0;
            ++dpl_vehpar_flushes;
        }
        const uint32_t dst = vp.ring + cnt * 0x70u, src = P->ring + i * 0x70u;
        vp_copy(dst, src, 0x40u);                   /* the words 0x18A505.. fills */
        if (!VP_MUT(1)) vp_copy(dst + 0x50u, src + 0x50u, 0x18u);
        if (P->mkey[i] && !VP_MUT(3)) vp_mc_real(c, P->mkey[i], dst, E + P->aesp[i], 0x0018A521u);
        vp_w32(vp.ctx + 0xA4u, cnt + 1u);
        if (cnt < 0x40u) vp_slot_job[cnt] = vp_njob;
        ++dpl_vehpar_adds;
    }
    *a = to;
}

/* ---- the entry: c at the loop (the caller's esp before the update's two pushes), ctx the real context, list the
 * 8-byte entries, n of them. 1: the cars are updated (the caller skips its loop). */
static int vl_given(void);                         /* (below: a given-up vehicle job whose workers may still run) */
int dpl_vehpar_listed(xctx *restrict c, uint32_t ctx, uint32_t list, uint32_t n)
{
    VP_CYC0(t0_);
    if (!dpl_veh_par || vl_given()) { ++dpl_vehpar_serial[VP_S_OFF]; return 0; }   /* (M4-10, Physics: it would rewrite that job's tables, then wait for its worker without a limit) */
    const unsigned workers = dpl_par_typed_workers();
    if (!workers) { ++dpl_vehpar_serial[VP_S_WORKERS]; return 0; }
    if (n < 2u || n > VP_CARS) { ++dpl_vehpar_serial[VP_S_FEW]; return 0; }
    unsigned parts = 1u + workers; if (parts > VP_PARTS) parts = VP_PARTS; if (parts > n) parts = n;
    vp.parts = parts;
    /* the parts' guest layout (their stacks: the ring at the bottom, R = [0x310A20] (mod 70h); the context copy
     * below esp0; the walks below that) and capacity */
    vp.ring = vp_r32(0x00310A20u);
    for (unsigned p = 0; p < parts; ++p) {
        vp_part_t *const P = &vp_part[p];
        const dpl_par_part_t *const pp = dpl_par_part(p);
        const uint32_t lo = pp->stack_limit + 0x100u;
        P->ring = lo + (vp.ring % 0x70u + 0x70u - lo % 0x70u) % 0x70u;   /* (residues: no unsigned wrap) */
        if ((P->ring - vp.ring) % 0x70u || P->ring - vp.ring < 0x41u * 0x70u) { ++dpl_vehpar_serial[VP_S_WORKERS]; return 0; }
        P->m = (P->ring - vp.ring) / 0x70u;
        P->ctx = (pp->esp0 - 0x300u) & ~15u;
        P->dummy = P->ctx - 0x40u;
        const uint32_t top = P->dummy - 0x10u - VP_WALK_STACK;
        P->cap = top > P->ring ? (top - P->ring) / 0x70u : 0u;
        if (P->cap > VP_RING_MAX) P->cap = VP_RING_MAX;
        P->n = 0; P->nq = 0; P->cur = 0; P->pend_key = 0; P->pend_light = 0;
    }
    /* the cars: a state-2 car keeps the frame serial; bounds; greedy into the parts (list order inside each), a car
     * that fits nowhere serial */
    uint32_t load[VP_PARTS] = { 0 };
    unsigned in_parts = 0;
    for (uint32_t j = 0; j < n; ++j) {
        const uint32_t car = vp_r32(list + 8u * j + 4u);
        if ((int32_t)vp_r32(car + 0x10u) >= 2) { ++dpl_vehpar_serial[VP_S_STATE2]; return 0; }
    }
    for (uint32_t j = 0; j < n; ++j) {
        vp_car_t *const K = &vp_car[j];
        const uint32_t car = vp_r32(list + 8u * j + 4u);
        K->serial = 0; K->fault = 0;
        uint32_t b = 0, bd = 0;
        const int ok = (int32_t)vp_r32(car + 0x10u) < 0 || vp_bound_car(car, ctx, &b, &bd);
        unsigned best = parts;
        if (!ok) ++dpl_vehpar_car_serial[0];
        if (ok)
            for (unsigned p = 0; p < parts; ++p)
                if (load[p] + b <= vp_part[p].cap && (best == parts || load[p] < load[best])) best = p;
        if (best == parts) { if (ok) ++dpl_vehpar_car_serial[1]; K->serial = 1; continue; }
        vp_part[best].car[vp_part[best].n++] = j; load[best] += b; (void)bd; ++in_parts;
    }
    if (!in_parts) { dpl_vehpar_serial_cars += n; return 0; }
    for (unsigned p = 0; p < parts; ++p) { memset(vp_part[p].mkey, 0, sizeof(uint32_t) * vp_part[p].cap); memset(vp_part[p].aesp, 0, sizeof(uint32_t) * vp_part[p].cap); }
    /* phase 1 (an empty part runs nothing) */
    vp.ctx = ctx; vp.list = list; vp.n = n;
    vp.active = 1;
    VP_CYC0(t1_);
    dpl_par_run_typed(vp_part_run, c, NULL, parts);
    VP_CYC1(t1_, 1);
    vp.active = 0;
    /* phase 2: car by car in list order (stage 2: 2a, then the drain: 2b / 2c) */
    VP_CYC0(t2a_);
    const uint32_t E = c->r[4] - 8u;              /* the serial loop's update entry esp */
    vp.jobs = dpl_veh_par_jobs;        /* (a serial car no longer turns the frame's jobs off: they drain before it) */
    vp.vjob = 0;
    vp_njob = vp_nflush = vp_ndraw = 0;
    memset(vp_slot_job, 0, sizeof vp_slot_job);
    for (uint32_t j = 0; j < n; ++j) {
        vp_car_t *const K = &vp_car[j];
        if (K->fault) { K->serial = 1; ++dpl_vehpar_faults; ++dpl_vehpar_car_serial[2]; }
        if (K->serial) {                           /* the loop's own call, at the car's place */
            if (vp.jobs && vp_njob) { vp_drain(c, 0); ++dpl_vehpar_sdrains; }   /* the jobs so far, for real, first */
            const uint32_t car = vp_r32(list + 8u * j + 4u);
            K->state = (int32_t)vp_r32(car + 0x10u);
            X_PUSH32(ctx);
            X_PUSH32(0x0018B95Fu);
            c->r[1] = car;
            { const uint32_t s_ = xv_cur_fn; VP_UPDATE(c); xv_cur_fn = s_; }
            for (unsigned l = 0; l < 4u; ++l) K->vec4[l] = vp_r32(ctx + 0xA8u + 4u * l);
            K->eax = c->r[0]; K->ecx = c->r[1]; K->edx = c->r[2];
            ++dpl_vehpar_serial_cars;
            continue;
        }
        const vp_part_t *const P = &vp_part[K->part];
        uint32_t a = K->a0;
        for (unsigned q = K->q0; q < K->q1; ++q) {
            const vp_draw_t *const d = &P->q[q];
            const uint32_t esp_s = E + d->esp_off, ptr_s = E + d->ptr_off;
            if (!VP_MUT(2)) vp_adds(c, P, &a, d->adds, esp_s, E);
            for (uint32_t o = 0; o < (VP_MUT(10) ? 0x70u : VP_FRAME); o += 4u) { uint32_t w; memcpy(&w, d->frame + o, 4); vp_w32(ptr_s + o, w); }
            if (d->mkey && !VP_MUT(3)) vp_mc_real(c, d->mkey, ptr_s, E + d->mesp, 0x0018A25Fu);
            if (d->light && !VP_MUT(4)) vp_ls_real(c, d->env, ptr_s, E + d->lesp, E + d->lpt, E + d->lout);
            if (vp.jobs) vp_draw_job(c, d->ecx, esp_s, ptr_s);
            else {
                const xctx before = *c;
                c->r[4] = esp_s;
                vp_w32(esp_s, 0x0018A4AEu); vp_w32(esp_s + 4u, ptr_s);
                c->r[1] = d->ecx;
                { VP_CYC0(t1d_); vp_call(c, vp_r32(vp_r32(d->ecx) + 0x28u)); VP_CYC1(t1d_, 11); }
                *c = before;
                ++dpl_vehpar_draws;
            }
            if (VP_MUT(2)) vp_adds(c, P, &a, d->adds, esp_s, E);
        }
        vp_adds(c, P, &a, K->a1, E - 0x400u, E);
    }
    VP_CYC1(t2a_, 2);
    if (vp.jobs) vp_drain(c, 1);
    vp.jobs = 0;
    /* the join */
    if (!VP_MUT(6)) for (uint32_t j = 0; j < n; ++j) vp_w32(vp_r32(list + 8u * j + 4u) + 0x21Cu, ctx);
    if (VP_MUT(7)) { for (uint32_t j = 0; j < n; ++j)
        if (vp_car[j].state >= 0) { for (unsigned l = 0; l < 4u; ++l) vp_w32(ctx + 0xA8u + 4u * l, vp_car[j].vec4[l]); break; } }
    else for (uint32_t j = n; j-- > 0;)
        if (vp_car[j].state >= 0) { for (unsigned l = 0; l < 4u; ++l) vp_w32(ctx + 0xA8u + 4u * l, vp_car[j].vec4[l]); break; }
    if (!VP_MUT(8)) { c->r[0] = vp_car[n - 1u].eax; c->r[1] = vp_car[n - 1u].ecx; c->r[2] = vp_car[n - 1u].edx; }
    ++dpl_vehpar_frames; dpl_vehpar_cars += n;
    VP_CYC1(t0_, 0);
    return 1;
}

/* ==== F1 (physics, 2026-10-24): the vehicle loop's listed cars as ONE job beside the game update - NOT EXACT ===========
 * results/f1_vehjob.txt. With `dpl_veh_job` set, DplVehiclesTimed (dpl_frame_hle.c) hands its listed-car loop (the
 * unchecked path, where VEH PAR's dpl_vehpar_listed sits) to dpl_vehjob_listed: one asynchronous typed job
 * (dpl_par_start_typed, worker 0: core 3 in the port's layout) takes the cars, and core 0 finishes the vehicle manager
 * (the set-up calls, the player car and the checked path ran before, as always) and goes on with the game update's
 * other calls at once. Before the update's epilogue (DplUpdateTimed) dpl_vehjob_join waits for the job and places its
 * records after the update's others.
 * Why the listed cars only: VEH PAR's part mode is proved for them (RcVehPar: a part writes nothing shared but its
 * cars' [car+21Ch]); the set-up writes the context the cars read, and the player car (state 2) adds records outside
 * the ring and the draws (the queue word 0x813A8EDC) - those stay on core 0.
 * At the fork (core 0): the context copied onto the job's stack; the player car's pending ring adds ([ctx+A4] of them,
 * still in the real ring [0x310A20]) copied to the job's 2a ring R2 and the real count cleared, so the loop's tail
 * flushes nothing and the job's flush points fall where the serial loop's would; the cars noted (the list is on core
 * 0's stack, which it reuses at once).
 * The job: phase 1 (vj_cars: every car in part mode, VEH PAR's, on the copy - the count trick puts its ring adds in a
 * private ring; the draw, the matrix lookup and the light sample queued / deferred; the ring guard faults a car whose
 * adds would pass the ring - dpl_vehpar_matcache / _ringguard); 2a (vj_phase2: the adds into R2 from the player's
 * pending count, a flush at 40h as a flush job; the deferred lookups and light samples for real, under the cache lock;
 * the draws as draw jobs); the loop's last flush as a flush job of the count left; 2b (every job built on the job's
 * own stack: the native cull and the record builder's part mode into its private arena).
 * The cache lock: DplMatCache (0x12590) and DplLightSample2 (0x1A8750) are used by the update's other producers too
 * (0x196EB0 / 0x19BBD0 / the world 0x4DD40; 0x196980 / 0x199160 under 0x14540): while a job is live both rows take one
 * host spin lock (their prologue `if (dpl_vehjob_live && dpl_vehjob_cache(c, row)) return;`). Their order of use is
 * not the serial one.
 * The join (core 0): 2c - every job in order (vp_job_do: placed from the real arena offset, serials renumbered - AFTER
 * the records the update's other producers added meanwhile: the NOT EXACT part, the listed cars' records come later in
 * the arena and the queues, with higher serials; a job the job could not build runs for real at its serial esp moved
 * onto core 0's free stack, with a scratch ring there); every car's [car+21Ch] = the real context's address.
 * What the job writes in place: the two caches (under the lock) and the cars' [car+21Ch]; nothing else shared. The
 * real ring's buffer keeps the player car's entries (dead after the loop's last flush in the serial loop too).
 * Abort (a car faulted - a draw queue full, a part-mode call from an unexpected site, the ring guard -, or a full job
 * list): the join runs the listed cars serially on core 0, on the job's context copy, with the player's pending adds
 * put back into the real ring, then the loop's last flush - their records also after the update's others.
 * 2b's parts (2026-10-25, dpl_vehjob_parts 2 / 3): at the fork core 0 also starts HELD helper jobs on workers 1 / 2
 * (those free then; dpl_par_start_typed_held - the port's dpl_par.c, P2's patch), BEFORE the job. After 2a the job
 * splits 2b's list into contiguous ranges in job order (a job may read the records of the jobs before it in its own
 * part's arena), by last frame's build at each place (vj_weight: a job's part-mode log), publishes them and releases
 * the helpers (dpl_par_typed_release); each builds its range on its own part (vp_job_run, its own stack and arena -
 * part 3's tables are part 0's). The join waits for all (a held helper nobody released is released by the wait), runs
 * a range no helper built for real, then 2c as before. A helper never waits on its core: it sleeps until released.
 * The placed frames' rebase (vp_rebase): +68 / +6C / +A4 / +A8 / +AC only (see there).
 * No job (the frame serial, dpl_vehjob_serial[reason]): 0 the switch off or VEH PAR / VEH NATIVE on (the native walk
 * inlines 0x12070, which the ring guard needs), 1 no car or more than VP_CARS, 2 a listed car in state 2, 3 no worker
 * free or the job's stack too small.
 * Switch `int dpl_veh_job = 0;` (menu VEHICLES OWN CORE (NOT EXACT)), `int dpl_vehjob_parts = 1;` (menu VEHICLE JOB
 * PARTS). Counters dpl_vehjob_frames / _cars / _jobs / _jobs_real / _aborts / _lockwaits / _hmiss, dpl_vehjob_serial[4]. */
int dpl_veh_job = 0;
int dpl_vehjob_draws = 0;   /* 0 (default): the direct draws run for real at the join (core 0: their placement costs about
                            * what they cost, and building them on the job makes it 2.3-2.9x the serial loop, past the
                            * update's window); 1: their lookups, culls and records built on the job too, placed at the join.
                            * Menu VEHICLE JOB DRAWS (0 / 1). */
/* (2026-10-29) the worker the job runs on: 0 worker 0 (the port: core 3), 1 worker 1 (core 1); the helpers take the
 * others. Core 3 runs the same code 1.5-2x slower on the device (M7's AI job 2.8-4.0 ms vs ~1.85 on core 0; the sky
 * job's body 1.3-1.8 vs 1.25 ms on core 1): the A/B for F1's 1.9x. Menu VEHICLE JOB WORKER (0 / 1). */
int dpl_vehjob_worker = 0;
/* (P2 2026-11-05) VEHICLE JOB LATE JOIN (results/f1_latejoin_1105.txt): the job's join moves from the update's end to just
 * before the next frame's sort (dpl_vehjob_join_sort, DplRenderFrameTimed, before 0x24C1E0): frame k's records wait for frame
 * k+1's sort anyway, after the tick batch, so the job's window is the rest of the frame and the ticks. Core 0 goes on at once.
 * What the longer window needs:
 *  - The view pointer: the end of slot 3 ([339924] vtbl+18, 0x1E1130) clears the renderer's occlusion pointer (its +0x5C,
 *    vcall +B4 with 0) and the job reads it: with a job open the row leaves it set (dpl_vl_occ_gate) and the join makes the call.
 *    Nothing reads it between the clear and the next frame's set on the fixtures. The word's address comes from the object.
 *  - The stream: a chunk load (0x1D6720) or unload (0x1D6E60, 0x1D6F90), the only ways sectors, models and their tables come
 *    and go, the sector list's one writer (the manager's listener 0x18B1A0) and a restart's zeroed masks (0x18AF50) wait for the
 *    job's end (dpl_vl_chunk_gate, dpl_vehjob_sector_waits); so does any game heap free (dpl_vl_free_guard, dpl_vehjob_free_waits).
 *    Any context but the job's own parts waits, the stream's guest threads too. Those guards also join on the job's context (the join's own reads and +21C stores stay ahead of what goes);
 *    a free or a prop's taking joins only if the join would still read game data (an abort, a job for real). Otherwise the records stay for the sort.
 *  - A prop taken in the window (0x199160 sets the taken bit the job tests): it waits too (dpl_vl_prop_gate, dpl_vehjob_prop_waits),
 *    so the taken bit reads as at the fork; otherwise the prop's static draws go a frame before its body's first.
 *  - The matrix cache: the job has its own memo (vl_mc_get, above vp_mc_real). The light cache stays shared under the lock: 0x1A8750 returns a value and its links change only inside the call.
 *  - Leaving the race: a job forks only when dpl_ticks_unsafe is 0 (pause, menus, level changes: the frame serial,
 *    dpl_vehjob_late_unsafe); DplClockFire and DplStateStep (a pending transition) join it at once, and so do the port's menu
 *    requests that call the game (dpl_vehjob_late_sync, dpl_vehjob_guard_joins); a frame that reaches the next vehicle loop
 *    without a sort joins there.
 *  - No silent wait: the job stops at its budget (VL_BUDGET_US: its walks abort, its last jobs run for real at the join), the
 *    wait has a 2 s watchdog: a [fail] line, the job given up and the sectors run serially on core 0 for the frame's draws, the
 *    row off from then on.
 * Off (default) or no job open: one load at each of those places, the same HLE log and bodies. Parts: as the row, 1 is the
 * mode's default (2 parts do not change core 0). The draws always build on the job here. */
int dpl_vehjob_late = 0;
volatile int dpl_vehjob_late_open;                 /* a late job is forked and not joined (the rows' one load) */
uint32_t dpl_vehjob_sector_waits, dpl_vehjob_free_waits, dpl_vehjob_prop_waits, dpl_vehjob_guard_joins, dpl_vehjob_notdone, dpl_vehjob_over,
         dpl_vehjob_late_unsafe, dpl_vehjob_late_fails, dpl_vehjob_late_clears;
uint32_t dpl_vehjob_lock_max_us;                   /* the longest cache lock wait so far (the port's line clears it) */
uint32_t dpl_vehjob_hold_max_us[2];                /* (P2 11-26 D-LCSPIN) the longest hold a waiter saw: [0] core 0 held, [1] a part (the port's line clears it) */
uint64_t dpl_vehjob_lock_us, dpl_vehjob_guard_us;
void (*dpl_vehjob_log)(const char *line);          /* the port's logger (as dpl_f4_log); [fail] lines */
#define VL_BUDGET_US 250000u
#define VL_WATCHDOG_US 2000000u
static struct {
    int now;                                       /* (dpl_vehjob_join is the late one's) */
    volatile int done;                             /* the job has ended */
    volatile int hdone[2];                         /* its helpers have */
    int dead;                                      /* given up: this job is not waited for, the row off until vl_recover */
    int paired;                                    /* (P2 11-27) the given-up job's workers paired, the row left off */
    int occ;                                       /* the view pointer's clear deferred ... */
    uint32_t occ_obj, occ_clears;                  /* ... and its object; clears seen in this window */
    const xctx *c0;                                /* core 0's context at the fork */
    int late;                                      /* (M4 12-11) this job was forked under LATE JOIN: the job's own copy of "c0 is set" - the
                                                    * join clears c0, a given-up job runs on past it */
} vl;
/* (M4 12-11) GIVEN UP: a watchdog gave the job up and its workers are not paired yet, so they may still run. Until vl_recover has seen
 * every part's end, core 0 leaves alone what they read and write (results: experiments/m4_pipeline/watchdog_span/README.txt) */
static int vl_given(void) { return vl.dead && !vl.paired; }
#if defined(XH_HARNESS)
extern int xh_par_job_mode; int xh_rt_stuck(void); void xh_rt_hold(int where, unsigned part);   /* (tests/t_par.c: mode 2, the jobs on real threads) */
#define VJ_HOLD(w, p) do { if (xh_par_job_mode == 2) xh_rt_hold((w), (p)); } while (0)   /* (1 a walk's draw, 2 a 2b job, 3 a 2a draw, 4 in the cache lock, 5 past it, 6 a walk's add, 7 a part's start, 8 PLACE ON WORKER's tail) */
#define VJ_GIVEN(n) (vl_given() && dpl_vehjob_mut != (n) && dpl_vehjob_mut != 77)   /* (mutants 70..76, 78: one piece of the fix off; 77 all) */
#else
#define VJ_HOLD(w, p) ((void)0)
#define VJ_GIVEN(n) vl_given()
#endif
static inline uint64_t vj_now(void);
#if defined(XH_HARNESS)
#define VL_LATE_US(t0) (xh_par_job_mode == 2 ? xh_rt_stuck() : vj_now() - (t0) > VL_WATCHDOG_US)   /* (real threads: a part held = 2 s gone) */
#else
#define VL_LATE_US(t0) (vj_now() - (t0) > VL_WATCHDOG_US)
#endif
/* (2026-10-29) phase 1's walks over the job AND its helpers (with VEHICLE JOB PARTS 2 / 3): the cars in contiguous
 * list ranges, one a part; each helper walks its range, then holds itself again (the port's dpl_par_typed_rehold:
 * asleep after JOB WORKER SPIN's spin) until the job's 2a has read every part's walks; the job waits for the helpers'
 * walks on its own core. 2a reads each car's queue and ring from its own part; a helper car's draw frames take its
 * stack's words (VP_RB_SLOTS) to the job's stack at the same depth below the car's entry - every car enters at the
 * same esp on its part - so the join's rebase sees them as the job's. Menu VEHICLE JOB SPLIT WALKS (0 / 1).
 * (P2 11-17) Also under LATE JOIN (before: refused there). The late join's waits cover the helpers: vl_wait / the guards spin on
 * vl_ended (the job's done and every started helper's hdone); the join pairs the second holds after vl_wait; the watchdog
 * releases a re-held helper; rel2 is taken atomically (the job and the watchdog). The walks defer their matrix lookups and
 * light samples to 2a on the job, so the late mode's private matrix memo (vl_mc, no lock) stays the job's alone. */
int dpl_vehjob_walksplit = 0;
uint32_t dpl_vehjob_walks;                         /* (frames walked over 2+ parts) */
/* the ranges by last frame's walk per car (the list changes order: kept by car): 8 + 4 a direct draw + 1 a ring add -
 * the near cars, which draw directly, walk their parts in detail and cost the most */
static struct { uint32_t car, w; } vj_wlast[VP_CARS];
static unsigned vj_wlast_n;
static uint32_t vj_wweight(uint32_t car)
{
    for (unsigned i = 0; i < vj_wlast_n; ++i) if (vj_wlast[i].car == car) return vj_wlast[i].w;
    return 24u;
}
#if defined(XH_HARNESS)
uint32_t dpl_vehjob_wtrans, dpl_vehjob_wleft;      /* (tests: helper-stack words taken to the job's stack; at other offsets, left) */
uint64_t dpl_vehjob_wcyc[4];                       /* (tests: this frame's walk cycles by part) */
#endif
int dpl_vehjob_parts = 1;   /* 2b's parts: 1 the job alone; 2 / 3 also helper jobs on workers 1 / 2 (the port: cores 1 /
                            * 2; worker 2 only in the inline layout), each building a range of 2b's jobs on its own part.
                            * Fewer when the port has fewer workers or one is busy at the fork. Menu VEHICLE JOB PARTS
                            * (1 / 2 / 3). */
extern int dpl_veh_native;                         /* (dpl_vehsw_hle.c, VEH NATIVE) */
uint32_t dpl_vehjob_frames, dpl_vehjob_aborts, dpl_vehjob_cars, dpl_vehjob_jobs, dpl_vehjob_jobs_real, dpl_vehjob_serial[4];
uint32_t dpl_vehjob_flskips;                       /* the flushes not tried on the job (vj_run's 2b) */
uint32_t dpl_vehjob_hmiss;                         /* a helper's range not built (run for real at the join) */
#if defined(XH_HARNESS)
int dpl_vehjob_fltry = 8;                          /* (tests: 0 the flushes always tried, -1 never) */
#else
#define dpl_vehjob_fltry 8
#endif
static struct { unsigned ago; int skip; } vj_fl;   /* (the job's own: the last tried frame's flushes all refused) */
volatile uint32_t dpl_vehjob_lockwaits;
volatile int dpl_vehjob_live;                      /* a job may run: the cache rows take the lock */
int dpl_par_start_typed(unsigned wi, dpl_par_typed_fn fn, const xctx *c, void *ctx);
void dpl_par_typed_wait(void);
/* (dpl_par.h, F1 2b's helpers: an async typed job started held - its worker runs nothing until a release, which any
 * thread may call; the game thread's wait releases it first if nobody did) */
int dpl_par_start_typed_held(unsigned wi, dpl_par_typed_fn fn, const xctx *c, void *ctx);
void dpl_par_typed_release(unsigned wi);
int dpl_par_typed_busy(unsigned wi);
void dpl_par_typed_wait_on(unsigned wi);
/* (dpl_par.h, F1 SPLIT WALKS: a running async typed job's second hold on its own worker, until a rerelease - counted, either
 * order; a job's spin step while it waits for others on its core. 0 on the device; the harness's model returns 1 = return
 * now, run again from the start later) */
int dpl_par_typed_rehold(unsigned wi);
void dpl_par_typed_rerelease(unsigned wi);
int dpl_par_typed_yield(void);

/* the cache lock: 1 when it ran the row under the lock (the row's own call inside sees its context as the owner) */
static volatile int vj_lock_word;
static xctx *volatile vj_lock_owner;
static volatile uint32_t vj_lock_wt0;              /* (D-LCSPIN) a waiter's arrival, us | 1 (0: no waiter since the last release) */
static inline uint64_t vj_now(void);
static int vl_lock_dead(xctx *restrict c);
/* (M4, NEAR CARS IN THE CAR JOB: the light cells copied with no cell half filled; core 0, no context. 0: not free within 2 ms, not taken) */
int dpl_vehjob_cells_lock(void)
{
    if (!__atomic_exchange_n(&vj_lock_word, 1, __ATOMIC_ACQUIRE)) return 1;
    const uint64_t t0 = vj_now();
    while (__atomic_exchange_n(&vj_lock_word, 1, __ATOMIC_ACQUIRE)) if (vj_now() - t0 > 2000u) return 0;
    return 1;
}
void dpl_vehjob_cells_unlock(void) { __atomic_store_n(&vj_lock_word, 0, __ATOMIC_RELEASE); }
__attribute__((noinline)) static void vj_hold_note(const xctx *restrict c)   /* (D-LCSPIN: the holder's release, a waiter stamped) */
{
    const uint32_t w_ = __atomic_exchange_n(&vj_lock_wt0, 0u, __ATOMIC_RELAXED);
    if (!w_) return;
    const uint32_t d_ = (uint32_t)vj_now() - (w_ & ~1u);
    uint32_t *const m_ = &dpl_vehjob_hold_max_us[c->par ? 1 : 0];
    if (d_ > *m_) *m_ = d_;
}
/* PH-21 LOCK HOLD TIMER (Physics 12-15, ADD96 BA49 + BA51; paper results/par2prio_paper_1215 s6). Behind DECOMP TIMERS (dpl_veh_split,
 * 0 at boot; the menu's ap_timers sets it), default off: off, a part's hold costs one load of the switch and one branch more.
 * On, each hold a PART takes (c->par != 0: the job is part 1, the 2b helpers 2 / 3; core 0's holds are not timed) reads the
 * clocks twice at its enter (after the lock is taken) and twice at its exit (before it is released): the wall clock (vj_now)
 * and the holder's own thread info (sceKernelGetThreadInfo: runClocks, threadPreemptCount, intrPreemptCount) = 4 reads a
 * hold, two of them syscalls, all inside the hold (a timed hold is that much longer), plus two plain loads of the light code's
 * cell counters (BA51: H2's cell builds). No read in any per-car path outside a hold. A hold of 1 ms or more is "long"; one whose
 * preemption counts rose is "preempted" (H1: wall - run = the time off the core); one with a cell fill inside is H2's.
 * One writer a word: slot k is written only by the thread running part k (one at a time: a part index belongs to one worker
 * a frame, and the join orders frames); the line (dpl_vehjob_lt_line, the port's 5 s block on the game thread) only reads
 * the slots and writes vj_lt_epoch; a slot clears its own maxima when it sees a new epoch. */
#if defined(XH_HARNESS)
uint32_t dpl_vehjob_lt_test;                       /* (tests: the switch, or XH_VJ_LT=1; the device reads DECOMP TIMERS) */
int dpl_vehjob_lt_line(char *buf, unsigned cap);
static void vj_lt_atexit(void) { char b[1024]; if (dpl_vehjob_lt_line(b, sizeof b)) printf("[veh job] light cache lock holds (XH_VJ_LT): %s\n", b); }
static int vj_lt_env(void)
{
    static int on = -1;
    if (on < 0) { on = getenv("XH_VJ_LT") != NULL; if (on) atexit(vj_lt_atexit); }
    return on;
}
#define VJ_LT_ON() (dpl_vehjob_lt_test || vj_lt_env())
#else
extern uint32_t dpl_veh_split;                     /* DECOMP TIMERS (dpl_vehsplit_hle.c) */
#define VJ_LT_ON() (dpl_veh_split)
#endif
int dpl_vehjob_locktimer = 1;                      /* (the port's weak test: this file has the line) */
#define VJ_LT_SLOTS 4u
#define VJ_LT_LONG_US 1000u
#define VJ_LT_KEEP 4u                              /* the long holds kept a slot a block (their details on the line) */
/* (BA51) cell builds inside a hold: the light code's own counters, counted while dpl_veh_split (= DECOMP TIMERS) is set
 * (dpl_vehpart_hle.c: 0x1A6920 DplLightCell's calls, 0x1A5F50's calls = a cell (re)filled). Read before and after the row: the
 * difference is the holder's (core 0's light samples take the same lock while the job is live; another path into those two
 * functions at the same time would add to it - an upper bound; the counters are plain increments). */
extern uint32_t dpl_vehpart_lightcell, dpl_vehpart_lightfill;
typedef struct { uint32_t wall, run, pre, fill, cell; } vj_lt_long_t;   /* wall us, run us, preemptions (thread + interrupt), fills, cells */
typedef struct {
    uint32_t epoch;                                /* the line's epoch the block fields belong to */
    uint32_t holds, longs, long_pre, long_fill, reads, fails, mat;   /* since boot: holds, long ones, of them preempted / with a fill, ... */
    uint32_t max_wall, max_run, max_pre, max_fill, max_cell, max_mat;   /* the longest hold this block (max_mat: the matrix row's) */
    uint32_t nlong;                                /* long holds this block (the first VJ_LT_KEEP kept) */
    vj_lt_long_t lh[VJ_LT_KEEP];
    uint32_t f3_corners, f3_hits, f3_stale;        /* (F3, since boot) the light rows' corner cells in the window, their table hits, the stale ones */
    uint32_t pad_[10];                             /* (192 bytes: three cache lines a slot) */
} vj_lt_t;
static vj_lt_t vj_lt[VJ_LT_SLOTS] __attribute__((aligned(64)));
static volatile uint32_t vj_lt_epoch;              /* (written by the line only) */
typedef struct { uint64_t wall, run; uint32_t tpre, ipre; int ok; } vj_lt_mark_t;
static void vj_lt_mark(vj_lt_mark_t *m);           /* (after vj_now) */
__attribute__((noinline)) static void vj_lt_row(xctx *restrict c, void (*row)(xctx *restrict))
{
    vj_lt_mark_t a, b;
    const uint32_t f0 = dpl_vehpart_lightfill, c0 = dpl_vehpart_lightcell;
    vj_lt_mark(&a);
    { const uint32_t s_ = xv_cur_fn; row(c); xv_cur_fn = s_; }
    vj_lt_mark(&b);
    const uint32_t fl = dpl_vehpart_lightfill - f0, ce = dpl_vehpart_lightcell - c0;
    vj_lt_t *const s = &vj_lt[c->par < VJ_LT_SLOTS ? c->par : VJ_LT_SLOTS - 1u];
    const uint32_t ep = __atomic_load_n(&vj_lt_epoch, __ATOMIC_RELAXED);
    if (s->epoch != ep) { s->max_wall = s->max_run = s->max_pre = s->max_fill = s->max_cell = s->max_mat = s->nlong = 0; s->epoch = ep; }
    const uint32_t m = row == xv_hle_DplMatCache;
    ++s->holds; s->reads += 4u; s->mat += m;
    if (!a.ok || !b.ok) { ++s->fails; return; }
    const uint32_t w = (uint32_t)(b.wall - a.wall), r = (uint32_t)(b.run - a.run), pr = (b.tpre - a.tpre) + (b.ipre - a.ipre);
    if (w >= VJ_LT_LONG_US) {
        ++s->longs; s->long_pre += pr != 0u; s->long_fill += fl != 0u;
        if (s->nlong < VJ_LT_KEEP) { vj_lt_long_t *const e = &s->lh[s->nlong]; e->wall = w; e->run = r; e->pre = pr; e->fill = fl; e->cell = ce; }
        ++s->nlong;
    }
    if (w > s->max_wall || !s->max_wall) { s->max_wall = w; s->max_run = r; s->max_pre = pr; s->max_fill = fl; s->max_cell = ce; s->max_mat = m; }
}
/* F3 STALE HITS (Physics 12-15, ADD96 BA54; paper results/s1_lightcache_1215 part 4). Behind DECOMP TIMERS too (VJ_LT_ON), on every
 * light row that takes the lock (core 0's: slot 0; a part's: its slot - one writer each, as above). Under the lock, at the row's
 * entry: the cells 0x1A8750 -> 0x1A7750 -> 0x1A6920 will look up (the same guards: a light or the pending byte; 0x1A5270's window
 * around the origin; 0x1A7750's count and its region test against E+0x18..0x20; the base cell = floor(pos * [0x2FCBA8]) per axis
 * in single precision, as the game's mulss / fmul + fstp; the 8 corners = base + {0,1}^3; each corner inside the origin's window),
 * and for each its table byte: none, a HIT (the slot holds that cell), or STALE (the slot holds another cell or none: the look-up
 * returns another cell's light). Read-only (guest loads; no game write). Taken at the row's entry: a miss on an earlier corner may
 * change the table before a later corner's look-up (an approximation of at most a corner a row). Off: nothing (the same branch). */
static uint8_t vj_f3_r8(uint32_t a) { return *(const uint8_t *)X_G(a); }
typedef struct { int32_t x, y, z; uint32_t idx; } vj_cell_t;
static uint32_t vj_cell_idx(int32_t x, int32_t y, int32_t z)   /* 0x1A5D20 */
{
    return (uint32_t)((((z + 100000) % 31) * 7 + ((y + 100000) % 7)) * 31 + ((x + 100000) % 31));
}
/* the corners 0x1A8750 -> 0x1A7750 will look up with 0x1A6920 (each inside the origin's window), for the point P on env E:
 * 0 when the row looks none up (no light and no pending byte, the base cell outside 0x1A5270's window, no light, or outside
 * 0x1A7750's region: the default cell) */
static unsigned vj_corners(uint32_t E, uint32_t P, vj_cell_t *o)
{
    if (!vp_r32(E + 0x3F8u) && !vj_f3_r8(E + 0x960u)) return 0;
    const float k = vp_f(0x002FCBA8u), px = vp_f(P), py = vp_f(P + 4u), pz = vp_f(P + 8u);
    const int32_t ox = (int32_t)vp_r32(E + 0x28u), oy = (int32_t)vp_r32(E + 0x2Cu), oz = (int32_t)vp_r32(E + 0x30u);
    volatile float mx = px * k, my = py * k, mz = pz * k;   /* (rounded to single, as the game stores them) */
    const int32_t bx = (int32_t)__builtin_floor((double)mx), by = (int32_t)__builtin_floor((double)my), bz = (int32_t)__builtin_floor((double)mz);
    { const int32_t dx = bx - ox, dy = by - oy, dz = bz - oz;   /* 0x1A5270 */
      if ((dx < 0 ? -dx : dx) > 15 || (dy < 0 ? -dy : dy) > 3 || (dz < 0 ? -dz : dz) > 15) return 0; }
    if (!vp_r32(E + 0x3F8u)) return 0;             /* 0x1A7764 */
    {   const float z0 = 0.0f, a = px - vp_f(E + 0x18u), b = py - vp_f(E + 0x1Cu), d = pz - vp_f(E + 0x20u);
        const float aa = a > z0 ? a : z0 - a, ab = b > z0 ? b : z0 - b, ad = d > z0 ? d : z0 - d;
        const float r1 = vp_f(0x002FCC98u) - aa, r2 = vp_f(0x002E892Cu) - ab, r3 = vp_f(0x002FCC98u) - ad;
        if (z0 > r1 || z0 > r2 || z0 > r3) return 0; }   /* 0x1A77E0..0x1A77F9: the default cell, no look-up */
    unsigned n = 0;
    for (unsigned q = 0; q < 8u; ++q) {            /* (0x1A78D2..0x1A799A's order: x, then y, then z) */
        const int32_t x = bx + (int32_t)(q & 1u), y = by + (int32_t)(q >> 1 & 1u), z = bz + (int32_t)(q >> 2);
        const int32_t dx = x - ox, dy = y - oy, dz = z - oz;
        if ((dx < 0 ? -dx : dx) > 15 || (dy < 0 ? -dy : dy) > 3 || (dz < 0 ? -dz : dz) > 15) continue;   /* (0x1A6920: the default cell) */
        o[n].x = x; o[n].y = y; o[n].z = z; o[n].idx = vj_cell_idx(x, y, z); ++n;
    }
    return n;
}
__attribute__((noinline)) static void vj_f3_check(xctx *restrict c)
{
    const uint32_t E = c->r[1];
    vj_cell_t cl[8];
    const unsigned n = vj_corners(E, vp_r32(c->r[4] + 4u), cl);
    if (!n) return;
    const int32_t ox = (int32_t)vp_r32(E + 0x28u), oy = (int32_t)vp_r32(E + 0x2Cu), oz = (int32_t)vp_r32(E + 0x30u);
    vj_lt_t *const s = &vj_lt[c->par < VJ_LT_SLOTS ? c->par : VJ_LT_SLOTS - 1u];
    for (unsigned i = 0; i < n; ++i) {
        ++s->f3_corners;
        const uint32_t t = vj_f3_r8(E + 0x316Cu + cl[i].idx);
        if (t == 0xFFu) continue;
        ++s->f3_hits;
        const uint32_t sl = E + 0x964u + 0x28u * t;
        if (t >= 255u || !vj_f3_r8(sl + 0x24u) || ox + (int8_t)vj_f3_r8(sl + 0x1Cu) != cl[i].x || oy + (int8_t)vj_f3_r8(sl + 0x1Du) != cl[i].y
            || oz + (int8_t)vj_f3_r8(sl + 0x1Eu) != cl[i].z) ++s->f3_stale;
    }
}
/* PH-23 LIGHT CACHE SPLIT = S1 + F1 (Physics 12-15, ADD96 BA54; paper results/s1_lightcache_1215). Menu LIGHT CACHE SPLIT,
 * `int dpl_vehjob_lcsplit = 0;` 0 / 1, default 0 until a device A/B. Off: one load in each of the two paths below, the rest as R465.
 *  F1: core 0's 0x1A8600 (the env's MOVE: SHIFT 0x1A5D70 / FLUSH 0x1A5340 / the light list's rebuild 0x1A84A0, tick 0x134E50 slot 9,
 *      dpl_frame_hle.c) runs under the cache lock (dpl_vehjob_cache, as core 0's light samples) and counts vj_lc_gen up twice. While
 *      the job is live it can no longer move the cache under a fill (the corrupt tables of the side snapshots). Not live, or the job
 *      given up with the lock held: it runs as before (dpl_vehjob_f1_unlocked), still counted.
 *  S1: the job's light row (its own context, c->par = vj.part + 1; not a 2b helper's; 0x1A8750 through dpl_vehjob_cache) splits its hold. Under the lock: the corners it will look
 *      up (vj_corners); none missing = the row runs now (dpl_vehjob_s1_fast). Some missing: it copies the env's header (E+0..0x37)
 *      and light list (count <= 16, else the row now: s1_big) and the move count, and releases the lock. Outside it: each missing
 *      cell is filled into a private record by the game's own fill, 0x1A5F50 on the COPIES then 0x1A50E0 (the cell's contents are
 *      a pure function of the cell, the origin and the light list: the paper's part 3, 510 / 510), on the job's stack below its
 *      esp (VJ_S1_REACH, put back after, as the flush's reach). Locked again, the four re-checks: the move count, the origin + the
 *      id word, the count (any changed: the row fills under the lock as before, s1_retry); per cell the table (inserted
 *      meanwhile: s1_late) and the victim taken now (the LRU end, as 0x1A6920). An insert is 0x1A6920's miss path with the fill
 *      done: evict the victim (its table byte 0xFF, in use 0), its +8..+0x1E and +0x20..+0x24 written as 0x1A50E0 writes them, in
 *      use 1, its table byte, the MRU end. Then the row runs under the lock and finds them. The light values are the serial ones;
 *      only which cells stay resident differs (it did already).
 * Counters: s1_* written by the job's thread only, f1_* by core 0 only. */
int dpl_vehjob_lcsplit = 0;
uint32_t dpl_vehjob_s1_rows, dpl_vehjob_s1_fast, dpl_vehjob_s1_split, dpl_vehjob_s1_cells, dpl_vehjob_s1_inserts, dpl_vehjob_s1_late,
    dpl_vehjob_s1_retry, dpl_vehjob_s1_big;
uint32_t dpl_vehjob_f1_moves, dpl_vehjob_f1_unlocked;
static volatile uint32_t vj_lc_gen;                /* (F1) 2 a move: written by core 0, read under the lock */
#if defined(XH_HARNESS)
void (*dpl_vehjob_gap_hook)(xctx *c, int gap);     /* (tests: the held-gap rig, results/staged_s1f1_1215/test) */
#define VJ_GAP(c, n) do { if (dpl_vehjob_gap_hook) dpl_vehjob_gap_hook((c), (n)); } while (0)
int dpl_vehjob_s1_mut;                             /* (tests: planted faults - 1 no move / origin / id / count re-check, 2 no table re-check) */
#define VJ_S1_MUT(b) (dpl_vehjob_s1_mut & (b))
#else
#define VJ_GAP(c, n) ((void)0)
#define VJ_S1_MUT(b) 0
#endif
#define VJ_S1_REACH 0x1000u                        /* the job's stack below its esp the fills use (the flush's reach is 0x1A00) */
#define VJ_S1_MAXL 16u
static uint32_t vj_s1_save[VJ_S1_REACH / 4u];
static uint8_t vj_s1_rec[8][0x28], vj_s1_hdr[0x38], vj_s1_list[VJ_S1_MAXL * 0x30u];
void xv_hle_DplLight5F50(xctx *restrict c); void xv_hle_DplLight50E0(xctx *restrict c);
static unsigned vj_job_par(void);                  /* (below vj: the job's c->par = its part + 1) */
int dpl_vehjob_cache(xctx *restrict c, void (*row)(xctx *restrict));
static void vj_w8(uint32_t a, uint8_t v) { *(uint8_t *)X_GW(a) = v; }
static void vj_s1_run(xctx *restrict c, void (*row)(xctx *restrict));   /* (below: the row under the lock, timed as PH-21's) */
static void vj_s1_unlock(xctx *restrict c)
{
    vj_lock_owner = NULL;
    if (__atomic_load_n(&vj_lock_wt0, __ATOMIC_RELAXED)) vj_hold_note(c);
    __atomic_store_n(&vj_lock_word, 0, __ATOMIC_RELEASE);
    VJ_HOLD(5, c->par - 1u);
}
static void vj_s1_lock(xctx *restrict c)          /* (a part's take: as dpl_vehjob_cache's, which never gives up for a part) */
{
    if (__atomic_exchange_n(&vj_lock_word, 1, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&dpl_vehjob_lockwaits, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&vj_lock_wt0, (uint32_t)vj_now() | 1u, __ATOMIC_RELAXED);
        while (__atomic_exchange_n(&vj_lock_word, 1, __ATOMIC_ACQUIRE)) {}
    }
    vj_lock_owner = c;
    VJ_HOLD(4, c->par - 1u);
}
/* (called holding the lock; returns holding it) */
__attribute__((noinline)) static void vj_s1_row(xctx *restrict c, void (*row)(xctx *restrict))
{
    const uint32_t E = c->r[1];
    vj_cell_t cl[8];
    unsigned mi[8], nm = 0;
    const unsigned n = vj_corners(E, vp_r32(c->r[4] + 4u), cl);
    ++dpl_vehjob_s1_rows;
    for (unsigned i = 0; i < n; ++i) if (vj_f3_r8(E + 0x316Cu + cl[i].idx) == 0xFFu) mi[nm++] = i;
    const uint32_t cnt = vp_r32(E + 0x3F8u);
    if (!nm) { ++dpl_vehjob_s1_fast; vj_s1_run(c, row); return; }
    if (cnt > VJ_S1_MAXL) { ++dpl_vehjob_s1_big; vj_s1_run(c, row); return; }
    /* under the lock: the copies */
    const uint32_t g0 = __atomic_load_n(&vj_lc_gen, __ATOMIC_ACQUIRE), id0 = vp_r32(E + 0x34u);
    const uint32_t ox = vp_r32(E + 0x28u), oy = vp_r32(E + 0x2Cu), oz = vp_r32(E + 0x30u);
    vp_gread(vj_s1_hdr, E, 0x38u);
    if (cnt) vp_gread(vj_s1_list, E + 0x38u, cnt * 0x30u);
    vj_s1_unlock(c);
    VJ_GAP(c, 1);
    /* outside it: the fills, on the copies, on the job's stack below its esp */
    const xctx before = *c;
    const uint32_t lo = before.r[4] - VJ_S1_REACH;
    const uint32_t stk = lo + 0x700u, Ec = lo + 0x700u, Lc = lo + 0x740u, pos = lo + 0xA40u, out = lo + 0xA60u, rec = lo + 0xAA0u;
    vp_gread(vj_s1_save, lo, VJ_S1_REACH);
    vp_gwrite(Ec, vj_s1_hdr, 0x38u);
    if (cnt) vp_gwrite(Lc, vj_s1_list, cnt * 0x30u);
    const float cs = vp_f(0x002FCB44u), one = vp_f(0x002FCB3Cu);
    for (unsigned j = 0; j < nm; ++j) {
        const vj_cell_t *const q = &cl[mi[j]];
        VJ_GAP(c, 2);
        vp_wf(pos, (float)q->x * cs); vp_wf(pos + 4u, (float)q->y * cs); vp_wf(pos + 8u, (float)q->z * cs); vp_wf(pos + 12u, one);   /* (0x1A6A19..) */
        c->r[1] = Ec; c->r[4] = stk - 0x14u;
        vp_w32(stk - 0x14u, 0x001A6A92u); vp_w32(stk - 0x10u, pos); vp_w32(stk - 0x0Cu, out); vp_w32(stk - 8u, Lc); vp_w32(stk - 4u, Lc + cnt * 0x30u);
        { const uint32_t s_ = xv_cur_fn; xv_hle_DplLight5F50(c); xv_cur_fn = s_; }
        *c = before;
        c->r[1] = rec + 0x28u * j; c->r[4] = stk - 8u;
        vp_w32(stk - 8u, 0x001A6A9Du); vp_w32(stk - 4u, out);
        { const uint32_t s_ = xv_cur_fn; xv_hle_DplLight50E0(c); xv_cur_fn = s_; }
        *c = before;
        vp_gread(vj_s1_rec[j], rec + 0x28u * j, 0x28u);
    }
    vp_gwrite(lo, vj_s1_save, VJ_S1_REACH);
    VJ_GAP(c, 3);
    vj_s1_lock(c);
    /* locked again: the four re-checks, then the inserts */
    if (!VJ_S1_MUT(1) && (__atomic_load_n(&vj_lc_gen, __ATOMIC_ACQUIRE) != g0 || vp_r32(E + 0x34u) != id0 || vp_r32(E + 0x3F8u) != cnt
        || vp_r32(E + 0x28u) != ox || vp_r32(E + 0x2Cu) != oy || vp_r32(E + 0x30u) != oz)) { ++dpl_vehjob_s1_retry; vj_s1_run(c, row); return; }
    for (unsigned j = 0; j < nm; ++j) {
        const vj_cell_t *const q = &cl[mi[j]];
        if (!VJ_S1_MUT(2) && vj_f3_r8(E + 0x316Cu + q->idx) != 0xFFu) { ++dpl_vehjob_s1_late; continue; }
        const uint32_t v = vp_r32(E + 0x3168u);    /* the victim: the LRU end (0x1A69AD) */
        if (vj_f3_r8(v + 0x24u)) {                 /* (0x1A69B9..0x1A6A11) */
            const int32_t vx = (int32_t)ox + (int8_t)vj_f3_r8(v + 0x1Cu), vy = (int32_t)oy + (int8_t)vj_f3_r8(v + 0x1Du), vz = (int32_t)oz + (int8_t)vj_f3_r8(v + 0x1Eu);
            vj_w8(E + 0x316Cu + vj_cell_idx(vx, vy, vz), 0xFFu);
            vj_w8(v + 0x24u, 0u);
        }
        for (unsigned o = 8u; o < 0x1Fu; ++o) vj_w8(v + o, vj_s1_rec[j][o]);   /* (0x1A50E0's writes: +8..+0x1E, +0x20..+0x24) */
        for (unsigned o = 0x20u; o < 0x25u; ++o) vj_w8(v + o, vj_s1_rec[j][o]);
        vj_w8(v + 0x24u, 1u);
        vj_w8(E + 0x316Cu + q->idx, (uint8_t)((v - E - 0x964u) / 0x28u));
        const uint32_t first = vp_r32(E + 0x3164u);   /* the MRU end (0x1A6ABD..0x1A6AE2) */
        if (first != v) {
            vp_w32(vp_r32(v + 4u), vp_r32(v));
            vp_w32(vp_r32(v) + 4u, vp_r32(v + 4u));
            vp_w32(v, first);
            const uint32_t sent = vp_r32(first + 4u);
            vp_w32(v + 4u, sent);
            vp_w32(sent, v);
            vp_w32(vp_r32(v) + 4u, v);
        }
        ++dpl_vehjob_s1_inserts;
    }
    ++dpl_vehjob_s1_split; dpl_vehjob_s1_cells += nm;
    vj_s1_run(c, row);
}
/* F1: core 0's call of 0x1A8600 (dpl_frame_hle.c, tick slot 9) */
void f_001A8600(xctx *c);
static void vj_f1_row(xctx *restrict c)
{
    __atomic_add_fetch(&vj_lc_gen, 1u, __ATOMIC_SEQ_CST);
    { const uint32_t s_ = xv_cur_fn; f_001A8600(c); xv_cur_fn = s_; }
    __atomic_add_fetch(&vj_lc_gen, 1u, __ATOMIC_SEQ_CST);
}
void dpl_vehjob_move(xctx *restrict c)
{
    if (!dpl_vehjob_lcsplit) { const uint32_t s_ = xv_cur_fn; f_001A8600(c); xv_cur_fn = s_; return; }
    ++dpl_vehjob_f1_moves;
    if (dpl_vehjob_cache(c, vj_f1_row)) return;
    ++dpl_vehjob_f1_unlocked;
    vj_f1_row(c);
}
/* the line's text (after "[veh job] light cache split in 5 s: "); 0 = off or nothing to say */
int dpl_vehjob_lcs_line(char *buf, unsigned cap)
{
    static uint32_t p[10];
    const uint32_t v[10] = { dpl_vehjob_s1_rows, dpl_vehjob_s1_fast, dpl_vehjob_s1_split, dpl_vehjob_s1_cells, dpl_vehjob_s1_inserts,
                             dpl_vehjob_s1_late, dpl_vehjob_s1_retry, dpl_vehjob_s1_big, dpl_vehjob_f1_moves, dpl_vehjob_f1_unlocked };
    uint32_t d[10];
    for (unsigned i = 0; i < 10u; ++i) { d[i] = v[i] - p[i]; p[i] = v[i]; }
    if (!buf || cap < 2u || !dpl_vehjob_lcsplit) return 0;
    snprintf(buf, cap, "job light rows %u: all cells cached %u, split %u (cells filled outside the lock %u, inserted %u, inserted meanwhile %u), "
             "refilled under the lock %u (moved meanwhile %u, too many lights %u); moves under the lock %u of %u",
             (unsigned)d[0], (unsigned)d[1], (unsigned)d[2], (unsigned)d[3], (unsigned)d[4], (unsigned)d[5], (unsigned)(d[6] + d[7]),
             (unsigned)d[6], (unsigned)d[7], (unsigned)(d[8] - d[9]), (unsigned)d[8]);
    return 1;
}
/* ---- LIGHT CACHE PRIVATE (PH-27, Physics 12-16; ADD96 BA90 / BA95 / BA98; host replay decomp/results/ph27_replay_1216).
 * Switch dpl_vehjob_lcpriv (menu default 0). On, the JOB's light rows (0x1A8750 on the job's own part: c->par == vj.part + 1)
 * run on a PRIVATE env E' instead of the shared light cell cache E = [0x339A78], with no lock. Core 0's side is unchanged
 * (its rows lock as today while the job is live; the 2b helpers' rows keep the shared, locked path). It overrides LIGHT CACHE
 * SPLIT for the job's rows.
 * Why it is exact: a cell's light is a pure function of the header (ambient words, mode, camera words E+0x18..0x24, origin, set
 * id, light list + count, pool, E+0x960) and the cell (step 1a: 510 / 510), so the cache's residency changes only which cells are
 * filled. The job's samples must see the header as the serial vehicle loop does: core 0 copies E+0..0x963 to E' AT THE FORK
 * (MOVE, tick slot 9, runs inside the late-join window, so a later read would see the next tick's camera: BA91's defect).
 * E' lives in the PORT's guest block dpl_lcpriv_guest (0x4C00 bytes, 16-aligned, never touched by the game). It is built
 * once from a copy of E whose slot LRU links are REBASED into E' (the list is absolute pointers - slot +0 next, +4 prev, node
 * E+0x3164, victim E+0x3168 - and the look-up 0x1A6920 relinks on every look-up, hits too), its cells emptied (FLUSH's
 * effect). Then cells are KEPT across windows and flushed on the job's side when the origin / set id / light list key changes.
 * The job's first private row of a window checks the block: no header word may point into E, every link must point into E'
 * ([fail] lines; the window then takes the locked path and the block is rebuilt at the next fork).
 * After each private row, words left in the registers and in the dead stack below the job's esp (the callees' saved esi = the
 * env) that point into E' are put back to the same offset in E, so the row leaves what the shared row leaves. */
int dpl_vehjob_lcpriv = 0;                          /* (menu: LIGHT CACHE PRIVATE, default 0) */
uint32_t dpl_lcpriv_guest = 0;                      /* (the Port's guest block for E'; 0 = none: the switch does nothing) */
#define VJ_LCP_HDR 0x964u
#define VJ_LCP_BLK 0x4BB8u                          /* (0x316C + 31 x 7 x 31 table bytes, rounded up, + 4) */
#define VJ_LCP_REACH 0x1000u                        /* (the dead stack the row's callees use: VJ_S1_REACH) */
uint32_t dpl_vehjob_lcp_forks, dpl_vehjob_lcp_builds, dpl_vehjob_lcp_flushes, dpl_vehjob_lcp_rows, dpl_vehjob_lcp_shared_rows, dpl_vehjob_lcp_job_shared,
         dpl_vehjob_lcp_fills[2], dpl_vehjob_lcp_fail_hdr, dpl_vehjob_lcp_fail_link, dpl_vehjob_lcp_fail_noblk, dpl_vehjob_lcp_fallback,
         dpl_vehjob_lcp_putback, dpl_vehjob_lcp_overlap;   /* (overlap: a private row entered while another context was inside one:
                                                     *  must stay 0 - one block, one job; [fail]) */
uint32_t dpl_vehjob_lcp_mut;                        /* (tests only, planted faults: 1 no header copy at the fork (a stale header);
                                                     *  2 no link rebase; 4 the job reads the header (camera words ...) from the shared E
                                                     *  at each row instead of the fork's copy; 8 no link guard) */
static uint32_t vj_lcp_key[5], vj_lcp_built, vj_lcp_E0, vj_lcp_Ep, vj_lcp_par;   /* (par: the job's c->par this window) */
static volatile uint32_t vj_lcp_win, vj_lcp_chk;    /* (this window: private rows on; the job's first row checks the block) */
static xctx *volatile vj_lcp_in;
static void vj_lcp_keyof(uint32_t E, uint32_t *k)
{
    k[0] = vp_r32(E + 0x28u); k[1] = vp_r32(E + 0x2Cu); k[2] = vp_r32(E + 0x30u); k[3] = vp_r32(E + 0x34u);
    uint32_t h = 2166136261u; const uint32_t n = vp_r32(E + 0x3F8u);
    h = (h ^ n) * 16777619u;
    for (uint32_t o = 0; o < (n > 20u ? 20u : n) * 0x30u; o += 4u) h = (h ^ vp_r32(E + 0x38u + o)) * 16777619u;
    k[4] = h;
}
static void vj_lcp_empty(uint32_t Ep)              /* (FLUSH 0x1A5340's effect on the cells: table bytes 0xFF, slots not in use) */
{
    for (uint32_t i = 0; i < 31u * 7u * 31u; ++i) vj_w8(Ep + 0x316Cu + i, 0xFFu);
    for (uint32_t k = 0; k < 255u; ++k) vj_w8(Ep + 0x964u + 0x28u * k + 0x24u, 0u);
}
/* core 0, at the fork (before the job is live) */
/* a [fail] line through the port's logger (as vl_say; the harness prints it too) */
static void vj_lcp_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vj_lcp_say(const char *fmt, ...)
{
    char line[200];
    va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    if (dpl_vehjob_log) dpl_vehjob_log(line);
#if defined(XH_HARNESS)
    printf("%s\n", line);
#endif
}
static void vj_lcp_fork(unsigned par)
{
    vj_lcp_win = 0;
    if (vl_given()) { vj_lcp_built = 0; return; }   /* (a given-up job's worker may still run a row on E': leave it alone) */
    {   static uint32_t gu_;                        /* (a give-up since the last fork: the re-fork after vl_recover - whose workers */
        if (gu_ != dpl_vehjob_late_fails) { gu_ = dpl_vehjob_late_fails; vj_lcp_built = 0; }   /*  have ended - builds E' anew) */
    }
    vj_lcp_par = par;
    const uint32_t Ep = dpl_lcpriv_guest, E = vp_r32(0x00339A78u);
    if (!Ep || (Ep & 15u)) { if (!dpl_vehjob_lcp_fail_noblk++) vj_lcp_say("[fail] [veh job] LIGHT CACHE PRIVATE on, but the Port's guest block dpl_lcpriv_guest is %08X: off", Ep); return; }
    if (!E) return;
    if (!vj_lcp_built || E != vj_lcp_E0 || Ep != vj_lcp_Ep) {
        vp_copy(Ep, E, VJ_LCP_BLK);
        vj_lcp_empty(Ep);
        if (!(dpl_vehjob_lcp_mut & 2u)) {
            const uint32_t d = Ep - E;
            for (uint32_t k = 0; k < 255u; ++k)
                for (uint32_t o = 0; o < 8u; o += 4u) { const uint32_t a = Ep + 0x964u + 0x28u * k + o, v = vp_r32(a); if (v - E < VJ_LCP_BLK) vp_w32(a, v + d); }
            for (uint32_t o = 0x3164u; o < 0x316Cu; o += 4u) { const uint32_t v = vp_r32(Ep + o); if (v - E < VJ_LCP_BLK) vp_w32(Ep + o, v + d); }
        }
        vj_lcp_keyof(Ep, vj_lcp_key);
        vj_lcp_built = 1; vj_lcp_E0 = E; vj_lcp_Ep = Ep; ++dpl_vehjob_lcp_builds;
    } else if (!(dpl_vehjob_lcp_mut & 1u)) vp_copy(Ep, E, VJ_LCP_HDR);
    ++dpl_vehjob_lcp_forks;
    vj_lcp_chk = 1;
    vj_lcp_win = 1;
}
/* the job, its first private row of a window: the block's checks, then the key (a flush on a change) */
static int vj_lcp_check(void)
{
    const uint32_t Ep = vj_lcp_Ep, E = vj_lcp_E0;
    for (uint32_t o = 0; o < VJ_LCP_HDR; o += 4u)
        if (vp_r32(Ep + o) - E < VJ_LCP_BLK) {
            if (!dpl_vehjob_lcp_fail_hdr++) vj_lcp_say("[fail] [veh job] LIGHT CACHE PRIVATE: header word +%X = %08X points into the shared env %08X: this window locked, rebuilt at the next fork", o, vp_r32(Ep + o), E);
            return 0;
        }
    if (!(dpl_vehjob_lcp_mut & 8u)) for (uint32_t k = 0; k < 256u; ++k) {   /* (the 255 slots' links, and the list node E'+0x3164 / +0x3168) */
        const uint32_t a = k < 255u ? Ep + 0x964u + 0x28u * k : Ep + 0x3164u;
        for (uint32_t o = 0; o < 8u; o += 4u)
            if (vp_r32(a + o) - Ep >= VJ_LCP_BLK) {
                if (!dpl_vehjob_lcp_fail_link++) vj_lcp_say("[fail] [veh job] LIGHT CACHE PRIVATE: link %08X = %08X points outside E' %08X: this window locked, rebuilt at the next fork", a + o, vp_r32(a + o), Ep);
                return 0;
            }
    }
    uint32_t k[5]; vj_lcp_keyof(Ep, k);
    if (memcmp(k, vj_lcp_key, sizeof k)) { vj_lcp_empty(Ep); memcpy(vj_lcp_key, k, sizeof k); ++dpl_vehjob_lcp_flushes; }
    return 1;
}
/* the job's light row on E' (1: done); 0 = not this path */
static int vj_lcp_row(xctx *restrict c, void (*row)(xctx *restrict))
{
    const uint32_t E = c->r[1], Ep = vj_lcp_Ep;
    if (E != vj_lcp_E0) return 0;                   /* (another env: not the cache) */
    if (__atomic_exchange_n(&vj_lcp_chk, 0, __ATOMIC_ACQ_REL) && !vj_lcp_check()) {
        vj_lcp_win = 0; vj_lcp_built = 0; ++dpl_vehjob_lcp_fallback; return 0;
    }
    {   vj_cell_t cl[8];                            /* (the fills it will make: corners whose private table byte is empty) */
        const unsigned n = vj_corners(Ep, vp_r32(c->r[4] + 4u), cl);
        for (unsigned i = 0; i < n; ++i) if (vj_f3_r8(Ep + 0x316Cu + cl[i].idx) == 0xFFu) ++dpl_vehjob_lcp_fills[1];
    }
    ++dpl_vehjob_lcp_rows;
    if (dpl_vehjob_lcp_mut & 4u) vp_copy(Ep, E, VJ_LCP_HDR);   /* (planted: the header read live, not at the fork) */
    c->r[1] = Ep;
    {   xctx *const o_ = __atomic_exchange_n(&vj_lcp_in, c, __ATOMIC_ACQ_REL);
        if (o_ && o_ != c && !dpl_vehjob_lcp_overlap++)
            vj_lcp_say("[fail] [veh job] LIGHT CACHE PRIVATE: two contexts in private rows at once (par %u and %u): one block, one job broken", (unsigned)o_->par, (unsigned)c->par); }
    { const uint32_t s_ = xv_cur_fn; row(c); xv_cur_fn = s_; }
    __atomic_store_n(&vj_lcp_in, (xctx *)NULL, __ATOMIC_RELEASE);
    /* (put back: what the shared row leaves - the env's address, not E''s) */
    const uint32_t d = Ep - E;
    for (unsigned r = 0; r < 8u; ++r) if (r != 4u && c->r[r] - Ep < VJ_LCP_BLK) { c->r[r] -= d; ++dpl_vehjob_lcp_putback; }
    for (uint32_t a = c->r[4] - VJ_LCP_REACH; a < c->r[4]; a += 4u) {
        const uint32_t v = vp_r32(a);
        if (v - Ep < VJ_LCP_BLK) { vp_w32(a, v - d); ++dpl_vehjob_lcp_putback; }
    }
    return 1;
}
#if defined(XH_HARNESS)
void dpl_vehjob_lcp_testfork(unsigned par) { vj_lcp_fork(par); }   /* (tests: the fork's step alone, for a job context with this par) */
void dpl_vehjob_lcp_testreset(void) { vj_lcp_built = 0; vj_lcp_win = 0; }
#endif
/* the line's text (after "[veh job] light cache private in 5 s: "); 0 = off */
int dpl_vehjob_lcp_line(char *buf, unsigned cap)
{
    static uint32_t p[12];
    const uint32_t v[12] = { dpl_vehjob_lcp_forks, dpl_vehjob_lcp_builds, dpl_vehjob_lcp_flushes, dpl_vehjob_lcp_rows, dpl_vehjob_lcp_shared_rows,
                             dpl_vehjob_lcp_fills[0], dpl_vehjob_lcp_fills[1], dpl_vehjob_lcp_fallback, dpl_vehjob_lcp_fail_hdr,
                             dpl_vehjob_lcp_fail_link, dpl_vehjob_lcp_putback, dpl_vehjob_lcp_job_shared };
    uint32_t d[12];
    for (unsigned i = 0; i < 12u; ++i) { d[i] = v[i] - p[i]; p[i] = v[i]; }
    if (!dpl_vehjob_lcpriv || !buf || cap < 2u) return 0;
    snprintf(buf, cap, "fork copies %u, private builds (rebased) %u, flushes %u; job rows private %u, shared %u; helpers' rows shared %u; fills core 0 %u, "
             "job %u; windows locked after a failed check %u (header word into E %u, link outside E' %u, overlaps %u; totals); put back %u; block %08X",
             (unsigned)d[0], (unsigned)d[1], (unsigned)d[2], (unsigned)d[3], (unsigned)d[11], (unsigned)d[4], (unsigned)d[5], (unsigned)d[6], (unsigned)d[7],
             (unsigned)v[8], (unsigned)v[9], (unsigned)dpl_vehjob_lcp_overlap, (unsigned)d[10], (unsigned)dpl_lcpriv_guest);
    return 1;
}
int dpl_vehjob_cache(xctx *restrict c, void (*row)(xctx *restrict))
{
    if (!dpl_vehjob_live || vj_lock_owner == c || vj_lcp_in == c) return 0;
    if (dpl_vehjob_lcpriv && row == xv_hle_DplLightSample2) {   /* (LIGHT CACHE PRIVATE) */
        if (c->par && vj_lcp_win && c->par == vj_lcp_par && vj_lcp_row(c, row)) return 1;
        if (c->par) { if (c->par != vj_job_par()) ++dpl_vehjob_lcp_shared_rows;   /* (a helper's / another part's row) */
                      else ++dpl_vehjob_lcp_job_shared; }   /* (the job's row in a window that is not private: forked OFF (the switch set
                                                     *  mid-window: private from the next fork), locked after a failed check, another env) */
        else if (vj_lcp_win) {                      /* (core 0's fills while the job is live: its corners empty in E) */
            vj_cell_t cl[8]; const unsigned n = vj_corners(c->r[1], vp_r32(c->r[4] + 4u), cl);
            for (unsigned i = 0; i < n; ++i) if (vj_f3_r8(c->r[1] + 0x316Cu + cl[i].idx) == 0xFFu) ++dpl_vehjob_lcp_fills[0];
        }
    }
#if defined(XH_HARNESS)
    if (xh_par_job_mode == 2) { if (vp_mc_private && row == xv_hle_DplMatCache) return 0; }   /* (real threads: the device's line below; the
                                                                                       * branches here reset the owner under a holder) */
    else if (vp_mc_private && row == xv_hle_DplMatCache && !VL_MC_SHARED && !c->par) {   /* (tests: core 0's gets, the forced order) */
        VL_MCHOOK(c, 0, 0u);
        vj_lock_owner = c; { const uint32_t s_ = xv_cur_fn; row(c); xv_cur_fn = s_; } vj_lock_owner = NULL;
        VL_MCHOOK(c, 1, 0u);
        return 1;
    }
    if (xh_par_job_mode != 2 && vp_mc_private && row == xv_hle_DplMatCache && !c->par) {                    /* (mutant 45: the same, with the lock) */
        VL_MCHOOK(c, 0, 0u);
        (void)__atomic_exchange_n(&vj_lock_word, 1, __ATOMIC_ACQUIRE);
        vj_lock_owner = c; { const uint32_t s_ = xv_cur_fn; row(c); xv_cur_fn = s_; } vj_lock_owner = NULL;
        __atomic_store_n(&vj_lock_word, 0, __ATOMIC_RELEASE);
        VL_MCHOOK(c, 1, 0u);
        return 1;
    }
#else
    if (vp_mc_private && row == xv_hle_DplMatCache) return 0;   /* (LATE JOIN: the job has its own memo, core 0 is alone here) */
#endif
    if (__atomic_exchange_n(&vj_lock_word, 1, __ATOMIC_ACQUIRE)) {
        if (!c->par && vl_given()) return 0;       /* (given up with the lock held: unlocked, no second 2 s) */
        __atomic_add_fetch(&dpl_vehjob_lockwaits, 1u, __ATOMIC_RELAXED);
        const uint64_t t0_ = vj_now();
        __atomic_store_n(&vj_lock_wt0, (uint32_t)t0_ | 1u, __ATOMIC_RELAXED);   /* (D-LCSPIN: this waiter's arrival) */
        for (uint32_t n_ = 1u; __atomic_exchange_n(&vj_lock_word, 1, __ATOMIC_ACQUIRE); ++n_)
            if (!(n_ & 0xFFFFu) && VL_LATE_US(t0_) && vl_lock_dead(c)) return 0;   /* (LATE JOIN: no silent block) */
        if (!c->par) {                             /* (LATE JOIN's line: core 0's waits, the cost the host cannot see) */
            const uint32_t d_ = (uint32_t)(vj_now() - t0_);
            dpl_vehjob_lock_us += d_; if (d_ > dpl_vehjob_lock_max_us) dpl_vehjob_lock_max_us = d_;
        }
    }
    vj_lock_owner = c;
    if (c->par) VJ_HOLD(4, c->par - 1u);
    if (VJ_LT_ON() && row == xv_hle_DplLightSample2) vj_f3_check(c);   /* (F3: DECOMP TIMERS only) */
    if (dpl_vehjob_lcsplit && c->par && c->par == vj_job_par() && row == xv_hle_DplLightSample2) vj_s1_row(c, row);   /* (PH-23 S1: returns holding the lock) */
    else vj_s1_run(c, row);
    vj_lock_owner = NULL;
    if (__atomic_load_n(&vj_lock_wt0, __ATOMIC_RELAXED)) vj_hold_note(c);   /* (D-LCSPIN: one load uncontended) */
    __atomic_store_n(&vj_lock_word, 0, __ATOMIC_RELEASE);
    if (c->par) VJ_HOLD(5, c->par - 1u);
    return 1;
}
static void vj_s1_run(xctx *restrict c, void (*row)(xctx *restrict))
{
    if (c->par && VJ_LT_ON()) vj_lt_row(c, row);   /* (PH-21: DECOMP TIMERS only) */
    else { const uint32_t s_ = xv_cur_fn; row(c); xv_cur_fn = s_; }
}

static struct {
    uint32_t ctx0, e0;                             /* core 0: the real context; the serial loop's update entry esp */
    uint32_t ej, r2, c0;                           /* the job: its cars' entry esp, its 2a ring; the player's pending adds */
    unsigned part, n;
    uint32_t car[VP_CARS];
    int abort, forked;
    unsigned np, hw[2], hp[2];                     /* 2b's parts (the job's and the helpers'); the helpers' workers, parts */
    int walking;                                   /* (M4 12-11) given up while a part is inside a car's walk: the listed cars are left alone */
    int hok[2], hran[2], fl;                       /* a helper started / ran its range; the flushes tried this frame */
    volatile int pub;                              /* the job fixed 2b's jobs and ranges (the helpers' start) */
    /* F1 SPLIT WALKS (dpl_vehjob_walksplit): phase 1's cars over the job and its helpers - part p walks the cars
     * [wc0[p], wc1[p]); a helper walks, marks hwalked, holds itself again (dpl_par_typed_rehold) until the job's 2a is
     * done (rel2: its rerelease posted, once); jstage: the job's own stage (the harness runs it again from its start) */
    int walk, jstage, rel2[2];
    unsigned jw, wc0[VP_PARTS + 1u], wc1[VP_PARTS + 1u];
    uint32_t ser0, serR;                           /* (SERIAL ORDER: the vehicles' base at the fork; the reservation, 0 off) */
    uint32_t pa0, paR, paf0;                       /* (PLACE AHEAD: the span's offset, its size (0 off); misfits at the fork) */
    volatile int hwalked[2];
} vj;
static unsigned vj_job_par(void) { return vj.part + 1u; }
static uint8_t vj_prefix[VP_RING_BYTES];           /* the player's pending ring entries (the abort's serial path) */
static uint8_t vj_ctxsave[VP_CTX];                 /* the context as the fork found it (the abort's serial path) */
static void vj_full(void) { vj.abort = 1; }
#if defined(XH_HARNESS)
uint64_t dpl_vehjob_cyc[10];  /* (tests: host cycles - the fork on core 0, the job, its phase 1, 2a, 2b, the join on core 0,
                               *  core 0 from the fork's return to the join's wait: the job's window with XH_VJ_MODE 3;
                               *  the helpers' 2b [7] / [8]; the job from its start to the helpers' release [9]) */
static uint64_t vj_tfork;
#define VJ_CYC0(v) const uint64_t v = __builtin_readcyclecounter()
#define VJ_CYC1(v, i) (dpl_vehjob_cyc[i] += __builtin_readcyclecounter() - (v))
#define VJ_TFORK() (vj_tfork = __builtin_readcyclecounter())
#define VJ_TWAIT() (dpl_vehjob_cyc[6] += __builtin_readcyclecounter() - vj_tfork)
#else
#define VJ_CYC0(v) do { } while (0)
#define VJ_CYC1(v, i) do { } while (0)
#define VJ_TFORK() ((void)0)
#define VJ_TWAIT() ((void)0)
#endif
#if defined(XH_HARNESS)
int dpl_vehjob_mut;   /* the test's mutants: 1 the player's pending adds not handed over, 2 no +21Ch at the join, 3 the jobs
                       * not moved to core 0's stack, 4 no last flush, 5 the jobs placed last first, 6 the placed frames'
                       * job-stack words not rebased, 7 a draw's deferred light sample not run, 8 a helper's range neither
                       * built nor run for real (the join's check off), 21 SPLIT WALKS: a helper car's frame words not moved to the job's
 * stack, 22 SPLIT WALKS: no rerelease (the harness: a [fail] line, the helpers' ranges to the join) */
#define VJ_MUT(n) (dpl_vehjob_mut == (n))
#else
#define VJ_MUT(n) 0
#endif

/* phase 1 on the job: every car in part mode, in list order, on the context copy */
static void vj_walk(xctx *restrict c, unsigned part, unsigned j0, unsigned j1)
{
    vp_part_t *const P = &vp_part[part];
    memset(P->mkey, 0, sizeof(uint32_t) * P->cap); memset(P->aesp, 0, sizeof(uint32_t) * P->cap);   /* (here, not at the fork: off core 0) */
    vp_w32(P->ctx + 0xA4u, P->m);
    c->r[4] = P->dummy - 0x10u;
    for (unsigned j = j0; j < j1 && !vj.abort; ++j) {
        vp_car_t *const K = &vp_car[j];
        const uint32_t car = vj.car[j];
        if (vl_over()) { __atomic_store_n(&vj.abort, 1, __ATOMIC_RELAXED); break; }   /* (LATE JOIN's budget: serially at the join) */
        K->serial = 0; K->fault = 0;
        P->car[j - j0] = j; P->n = j - j0 + 1u; P->cur = j - j0;
        K->part = part; K->q0 = P->nq; K->a0 = vp_r32(P->ctx + 0xA4u) - P->m;
#if defined(XH_HARNESS)
        if (getenv("XH_VJ_FORCEABORT") && (unsigned)atoi(getenv("XH_VJ_FORCEABORT")) == j) { vj.abort = 1; break; }
#endif
        if (K->a0 >= P->cap) { vj.abort = 1; break; }
        K->state = (int32_t)vp_r32(car + 0x10u);
        X_PUSH32(P->ctx);
        X_PUSH32(0x0018B95Fu);
        P->car_esp = c->r[4]; K->esp = c->r[4];
        c->r[1] = car;
        { const uint32_t s_ = xv_cur_fn; VP_UPDATE(c); xv_cur_fn = s_; }   /* (ret 4: the return address and the argument) */
        K->q1 = P->nq; K->a1 = vp_r32(P->ctx + 0xA4u) - P->m;
        for (unsigned l = 0; l < 4u; ++l) K->vec4[l] = vp_r32(P->ctx + 0xA8u + 4u * l);
        K->eax = c->r[0]; K->ecx = c->r[1]; K->edx = c->r[2];
        if (K->fault || K->a1 > P->cap) __atomic_store_n(&vj.abort, 1, __ATOMIC_RELAXED);
    }
}

/* F1 SPLIT WALKS: a car walked on a helper - its draw frame's words into that helper's stack (VP_RB_SLOTS) moved
 * to the job's stack at the same depth below the car's entry (vj.ej there, K->esp on the helper) */
static void vj_frame_put(const vp_car_t *K, uint32_t ptr_s, const uint8_t *frame)
{
    const dpl_par_part_t *const pd = K->part != vj.part ? dpl_par_part(K->part) : NULL;
    if (!pd || VJ_MUT(21)) { vp_gwrite(ptr_s, frame, VP_FRAME); return; }
    uint8_t f[VP_FRAME];
    memcpy(f, frame, VP_FRAME);
    for (uint32_t o = 0; o < VP_FRAME; o += 4u) {
        uint32_t w; memcpy(&w, f + o, 4);
        if (w - pd->stack_limit >= pd->stack_base - pd->stack_limit) continue;
        if (!((VP_RB_SLOTS >> (o >> 2)) & 1u)) {
#if defined(XH_HARNESS)
            ++dpl_vehjob_wleft;
#endif
            continue;
        }
        w += vj.ej - K->esp; memcpy(f + o, &w, 4);
#if defined(XH_HARNESS)
        ++dpl_vehjob_wtrans;
#endif
    }
    vp_gwrite(ptr_s, f, VP_FRAME);
}

/* 2a on the job: from the player's pending count, the cars' adds into R2 (flushes as jobs), the deferred calls for
 * real, the draws as jobs; then the loop's last flush as a job */
static void vj_phase2(xctx *restrict c)
{
    vp_part_t *const P = &vp_part[vj.part];
    vp.ctx = P->ctx; vp.ring = vj.r2; vp.jobs = dpl_vehjob_draws || vl.late ? 2 : 1; vp.vjob = 1;
    vp_njob = vp_nflush = vp_ndraw = 0;
    memset(vp_slot_job, 0, sizeof vp_slot_job);
    vp_w32(P->ctx + 0xA4u, vj.c0);
    for (unsigned j = 0; j < vj.n && !vj.abort; ++j) {
        const vp_car_t *const K = &vp_car[j];
        const vp_part_t *const PK = &vp_part[K->part];   /* (its walk's part: F1 SPLIT WALKS) */
        vp_lh_car = vj.car[j];
        const uint32_t E = vj.ej;                  /* (every car as if it entered on the job's stack: K->esp there) */
        uint32_t a = K->a0;
        for (unsigned q = K->q0; q < K->q1 && !vj.abort; ++q) {
            const vp_draw_t *const d = &PK->q[q];
            const uint32_t esp_s = E + d->esp_off, ptr_s = E + d->ptr_off;
            VJ_HOLD(3, vj.part);
            vp_adds(c, PK, &a, d->adds, esp_s, E);
            vj_frame_put(K, ptr_s, d->frame);
            if (d->mkey) vp_mc_real(c, d->mkey, ptr_s, E + d->mesp, 0x0018A25Fu);
            /* a draw that runs for real at the join (the default: dpl_vehjob_draws 0) takes its light sample there, on
             * core 0 in job order, right before the draw: the light sample's cache 0x1A8750, which the update's other
             * producers use too, is then never used on the job (no lock, a fixed order) */
            const int late = d->light && (vp.jobs < 2 || vp_r32(vp_r32(d->ecx) + 0x28u) != 0x00251A20u);
            if (d->light && !late) vp_ls_real(c, d->env, ptr_s, E + d->lesp, E + d->lpt, E + d->lout);
            const unsigned n0_ = vp_njob;
            vp_draw_job(c, d->ecx, esp_s, ptr_s);
            if (late && vp_njob > n0_) {
                vp_job_t *const Jd = &vp_job[vp_njob - 1u];
                Jd->light = 1; Jd->lenv = d->env; Jd->lesp = E + d->lesp; Jd->lpt = E + d->lpt; Jd->lout = E + d->lout;
            }
        }
        vp_adds(c, PK, &a, K->a1, E - 0x400u, E);
    }
    const uint32_t cnt = vp_r32(P->ctx + 0xA4u);
    if (cnt && !vj.abort && !VJ_MUT(4)) {         /* the loop's tail: [ctx+A0]'s vtbl+34h(ring, count) */
        const unsigned n0 = vp_njob;
        vp_flush_job(c, vp_r32(P->ctx + 0xA0u), vj.ej + 8u - 12u);   /* (its esp: the loop's, the count, the ring and
                                                                         * the return address pushed) */
        if (vp_njob > n0) vp_job[n0].cnt = (uint8_t)cnt;
        vp_w32(P->ctx + 0xA4u, 0u);
    }
}

/* 2b's split weights: a job's build costs about 50 + its part-mode log's operations in the host's units (flushes
 * 0.06 - 1.9M cycles, draws 10 - 30K: the frame fixtures' release bench) - so the job at place k of 2b's list weighs
 * what the job at that place built last frame (same kind; the join notes it), else a flush 600 and a draw 15 */
static uint16_t vj_wl[VP_JOBS]; static uint8_t vj_wk[VP_JOBS]; static unsigned vj_wn;
static uint32_t vj_weight(unsigned k, unsigned kind)
{
    return k < vj_wn && vj_wk[k] == kind ? vj_wl[k] : kind == 1u ? 600u : 15u;
}
/* (2026-10-30) VEHICLE JOB SERIAL ORDER - the vehicles' records keep the serials the serial run gives them. The draw-list
 * sort (std::sort over 0x255D3C's order) breaks equal keys - and orders pass 0x16 entirely - by the record's serial
 * [rec+0xC] (the allocators 0x24D13E / 0x24D0AF: [0x3E50A0]++). In the serial run the vehicle loop's records are numbered
 * before every record the rest of the update adds; with the job those producers run in its window and the vehicles'
 * records were numbered at the join, after them - an equal-key pair could draw the other way round. `int
 * dpl_vehjob_serorder = 1;` (menu VEHICLE JOB SERIAL ORDER): at the fork core 0 keeps the counter as the vehicles' base
 * and moves it on by a reservation (twice last frame's vehicle count, at least 2048: a busy frame adds ~460-600), so the window's records number after
 * it; at the join every vehicle job - placed or run for real, and an abort's serial run - runs with the counter at the
 * vehicles' own cursor, then the counter goes back. The vehicles' serials are then the serial run's (the same records in
 * the same order from the same base); the window's are larger by the unused rest (gaps: only the order is ever
 * compared). A reservation too small (counted: dpl_vehjob_ser_over) doubles the next one; that frame's vehicles past it
 * share serials with window records (equal ids: the sort's order between them is its own). 0: as before. */
int dpl_vehjob_serorder = 1;
uint32_t dpl_vehjob_ser_over, dpl_vehjob_ser_last;   /* (overflows; the last frame's vehicle record count) */
#define VJ_REC_SERIAL 0x003E50A0u
static uint32_t vj_ser_res = 2048u;

/* (2026-10-30) VEHICLE JOB PLACE AHEAD - the join's byte copy on the parts. The join placed each built job's records
 * on the real arena: allocate (A), the ordered operations (B), the blocks' bytes with their pointers rebased and serials
 * renumbered (C, ~60 % of the placement). C does not depend on order once the blocks' addresses are known, so at the
 * fork core 0 takes a span off the top of the arena (its capacity lowered by last frame's vehicle bytes and a quarter,
 * at least 4 KB more - VJ_PA_MIN without a last frame; the capacity goes back at the next frame's vehicle loop, after
 * the arena's reset; the draw-pass offload learns of it through dpl_arena_span), and the parts
 * place their staged jobs there right after their builds, from a shared cursor (dpl_radd_part_preplace: the blocks'
 * addresses, their plain and pointer bytes). The join keeps the rest: in job order each such job moves the arena's
 * count as its placement would have (so every later allocation - the rest of the frame's, whose addresses the render
 * frame hands to D3D - lands where it lands without PLACE AHEAD), runs the ordered operations and writes the serial
 * words (dpl_radd_part_place_ahead). A job that does not fit the span is placed at the join as before; jobs for real
 * likewise. The span is taken only when the arena is set up, not full, and twice last frame's use at its join (the
 * frame's whole use with the vehicles' bytes counted: the fixtures add 5-7 KB after the join), 64 KB and the span fit
 * - not without a last frame (else the frame as before: counted, dpl_vehjob_pa_refused; a frame that outgrows that
 * would find the arena full sooner than without the switch). Layout only: the vehicles' records at
 * other addresses (as F1's join places them already), the same bytes, order and serials, every other allocation where
 * it was. `int dpl_vehjob_placeahead = 0;` (menu VEHICLE JOB PLACE AHEAD, default off). */
int dpl_vehjob_placeahead = 0;
uint32_t dpl_vehjob_pa_frames, dpl_vehjob_pa_refused, dpl_vehjob_pa_jobs, dpl_vehjob_pa_res, dpl_vehjob_pa_used;
extern uint32_t dpl_radd_part_ahead_full;
#define VJ_PA_USED  0x003E5088u                    /* (the arena: used, capacity, full byte, ready byte - dpl_alloc_hle.c) */
#define VJ_PA_CAP   0x003E5084u
#define VJ_PA_FULL  0x003E5094u
#define VJ_PA_READY 0x003E5098u
#define VJ_PA_MIN   0x40000u                       /* (the fixtures' vehicles: 0x27000-0x2C000 a frame) */
#define VJ_PA_SLACK 0x10000u                       /* (the guard's margin over twice last frame's use) */
static uint32_t vj_pa_last, vj_pa_lastend;         /* (last frame's vehicle bytes placed ahead; its arena use at the join) */
static uint32_t vj_pa_cap0;                        /* (the arena's capacity before the span came off it; 0: nothing to put back) */
/* for the draw-pass offload (src/dpl_lod_offload_hle.c, its prepare after the join): [0] the arena's true capacity while
 * the span is off it (0: no span), [1] / [2] the span's used part this frame (guest addresses) - the offload sizes its
 * blocks from [0] and rebases the span's records' view pointers as the block's own */
uint32_t dpl_arena_span[3];
uint32_t dpl_vehjob_pa_full;                       /* (frames whose arena was full by the join with a span off it) */
uint32_t dpl_vehjob_pa_void;                       /* (frames whose span was voided at the join: the arena re-set in the window) */

/* (2026-10-30) VEHICLE JOB BALANCE - the parts' shares by each worker's measured speed. The device's cores do not run
 * the parts alike (r353: core 3 ~0.74x core 1; with PARTS 3 helper 1 19.8 ms against the job's 10.8 and helper 2's 5.4),
 * so equal shares by weight leave one part the critical path. `int dpl_vehjob_balance = 1;` (menu VEHICLE JOB
 * BALANCE): 0 equal shares by weight, as before; 1 each part's share of 2b's ranges and of SPLIT WALKS' cars in
 * proportion to its worker's speed - weight built a microsecond, last frames smoothed (vj_spd: x 0.75 + the frame's
 * x 0.25), measured by the timers each part already reads (no new clock read). A worker not measured yet takes its
 * seed (dpl_vehjob_seed: the port's layout - worker 0 core 3 74, workers 1 / 2 cores 1 / 2 100), and while any part of
 * the frame lacks a measurement all of them use their seeds (one scale). Exact either way: the ranges only decide which
 * part builds a job, each in its own arena (the gates compare every split). */
int dpl_vehjob_balance = 1;
uint32_t dpl_vehjob_seed[3] = { 74u, 100u, 100u };   /* (per worker: relative speed, %) */
/* (P2 11-26) VEHICLE JOB CORE-1 SHARE, menu "vjc1" (25..150 step 25; default 100 = this initializer): with BALANCE on,
 * worker 1's 2b speed (the port: core 1, the render thread's core) times this %: below 100 its 2b range is cut smaller and
 * the other parts' larger, above 100 the reverse. 100: today's split exactly. 2b only (vj_targets kind 0, on the job's worker); SPLIT WALKS' split
 * is not touched. Every part keeps at least half an equal share (the floor below), so at 25 worker 1 still gets ~1/4 of
 * 2b with PARTS 2. EXACT at any value: the ranges only decide which part builds a job. */
int dpl_vehjob_c1share = 25;
static float vj_spd[2][3];                        /* [0] 2b, [1] walks: per worker, weight a us (0: not measured) */
float dpl_vehjob_share[2][3];                     /* (the 5 s line: each worker's last share, 2b / walks) */
/* this frame's per-part weight given and microseconds taken: [0] 2b, [1] walks */
static uint32_t vj_pw[2][VP_PARTS + 1u];
static uint64_t vj_pus[2][VP_PARTS + 1u];
static float vj_speed(unsigned kind, unsigned w, int seeds)
{
    if (!dpl_vehjob_balance || w > 2u) return 1.0f;
#if defined(XH_HARNESS)
    {   /* (tests: XH_VJ_SPEED="a,b,c" - the seeds, per worker) */
        static int got; static uint32_t sd[3];
        if (!got) { got = 1; const char *e = getenv("XH_VJ_SPEED");
            if (e) { sscanf(e, "%u,%u,%u", &sd[0], &sd[1], &sd[2]); memcpy(dpl_vehjob_seed, sd, sizeof sd); } }
    }
#endif
    if (!seeds && vj_spd[kind][w] > 0.0f) return vj_spd[kind][w];
    return (float)(dpl_vehjob_seed[w] ? dpl_vehjob_seed[w] : 1u);
}
/* the cumulative targets for n parts on workers wk[0..n): cum[s] = the share of parts 0..s-1 (cum[0] = 0) */
static void vj_targets(unsigned kind, const unsigned *wk, unsigned n, float *cum)
{
    int seeds = 0;
    for (unsigned s = 0; s < n; ++s) if (!(vj_spd[kind][wk[s] < 3u ? wk[s] : 0u] > 0.0f)) seeds = 1;
    float sp[4], sum = 0.0f;
    for (unsigned s = 0; s < n; ++s) { sp[s] = vj_speed(kind, wk[s], seeds); sum += sp[s]; }
#if defined(XH_HARNESS)
    {   /* (tests: XH_VJ_C1SHARE=N - CORE-1 SHARE's %) */
        static int got;
        if (!got) { got = 1; const char *e = getenv("XH_VJ_C1SHARE"); if (e) dpl_vehjob_c1share = atoi(e); }
    }
#endif
    if (kind == 0u && dpl_vehjob_c1share != 100 && dpl_vehjob_c1share > 0) {   /* (CORE-1 SHARE: worker 1's 2b speed scaled) */
        sum = 0.0f;
        for (unsigned s = 0; s < n; ++s) { if (wk[s] == 1u) sp[s] *= (float)dpl_vehjob_c1share * 0.01f; sum += sp[s]; }
    }
    {   /* every part at least half an equal share: one never starves, so its speed keeps being measured */
        const float fl = 0.5f * sum / (float)n;
        float s2 = 0.0f;
        for (unsigned s = 0; s < n; ++s) { if (sp[s] < fl) sp[s] = fl; s2 += sp[s]; }
        sum = s2;
    }
    cum[0] = 0.0f;
    for (unsigned s = 0; s < n; ++s) {
        cum[s + 1u] = cum[s] + sp[s] / sum;
        if (wk[s] < 3u) dpl_vehjob_share[kind][wk[s]] = sp[s] / sum;
    }
}
/* the join: each part's weight a microsecond into its worker's speed (parts that did nothing, or a clock of 0, skip) */
static void vj_speed_note(void)
{
    for (unsigned kind = 0; kind < 2u; ++kind)
        for (unsigned p = 1; p <= VP_PARTS; ++p) {
            if (!vj_pw[kind][p] || !vj_pus[kind][p]) continue;
            const unsigned w = p - 1u;             /* (part 1 + w is worker w's) */
            if (w > 2u) continue;
            const float r = (float)vj_pw[kind][p] / (float)vj_pus[kind][p];
            vj_spd[kind][w] = vj_spd[kind][w] > 0.0f ? vj_spd[kind][w] * 0.75f + r * 0.25f : r;
        }
    memset(vj_pw, 0, sizeof vj_pw); memset(vj_pus, 0, sizeof vj_pus);
}

/* (the join, every part done: each 2b job's log as next frame's weight; a job for real - refused - weighs its try) */
static void vj_weights_note(void)
{
    for (unsigned k = 0; k < vp_nfj; ++k) {
        const vp_job_t *const J = &vp_job[VP_FJ_J(vp_fj[k])];
        const unsigned hb = (vp_fj[k] & VP_FJ_B) != 0u;   /* (recchain: a split flush's half B weighs its own log) */
        const uint32_t ops = hb ? (J->hb.real ? 0u : J->hb.m1.nop - J->hb.m0.nop) : J->real ? 0u : J->m1.nop - J->m0.nop;
        vj_wk[k] = J->kind; vj_wl[k] = (uint16_t)((J->kind == 1u ? 50u : 10u) + (ops < 60000u ? ops : 60000u));
    }
    vj_wn = vp_nfj;
}

/* the helpers go (any thread: the job once 2b's ranges are fixed, or with none - an abort) */
static void vj_release(void)
{
    for (unsigned k = 0; k + 1u < vj.np; ++k) if (vj.hok[k]) dpl_par_typed_release(vj.hw[k]);
}
/* every helper on: released (held still: with SPLIT WALKS it walks, unless the frame aborted, then reholds) and, with
 * SPLIT WALKS, rereleased once (the rehold's pair: posted before or after it) - by the job once 2b's ranges are fixed,
 * its aborts, the fork's failure, and the join after the job (whatever the job did not post) */
static void vj_release_all(void)
{
    for (unsigned k = 0; k + 1u < vj.np; ++k) {
        if (!vj.hok[k]) continue;
        dpl_par_typed_release(vj.hw[k]);
        /* (P2 11-17, SPLIT WALKS under LATE JOIN: the job and the join's watchdog may both get here - rel2 taken atomically, so the
         * counting second release is posted once; a second post would let next frame's rehold return before its 2a) */
        if (vj.walk && !VJ_MUT(22) && !__atomic_exchange_n(&vj.rel2[k], 1, __ATOMIC_ACQ_REL)) dpl_par_typed_rerelease(vj.hw[k]);
    }
}

/* the job (worker 0's context: part 1) */
/* F1's timing for the port's 5 s line (dpl_menu.c's vehicle-job line; microseconds on the device, 0 in the harness):
 * sums since boot - [0] fork -> the job's start (its latency on the worker), [1] the job (start -> end), [2] the fork
 * -> the join (the window the update gives it), [3] the join's wait for the job (the part of [1] past the window),
 * [4] the join's own work after the wait (2c: placements, the jobs for real), [5] the frames timed. A frame's wait
 * > 0 means the job is longer than its window: [3] / [5] is what core 0 loses a frame. */
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
static inline uint64_t vj_now(void) { return sceKernelGetProcessTimeWide(); }
#else
#if defined(XH_HARNESS)
static inline uint64_t vj_now(void)   /* (tests: XH_VJ_CLOCK=1 - host cycles / 1000, so VEHICLE JOB BALANCE's speeds are measured) */
{
    static int on = -1;
    if (on < 0) on = getenv("XH_VJ_CLOCK") != NULL;
    return on ? __builtin_readcyclecounter() / 1000u : 0u;
}
#else
static inline uint64_t vj_now(void) { return 0; }
#endif
#endif
/* (PH-21) a lock hold timer's mark: the wall clock and the holder's own thread clocks */
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
static void vj_lt_mark(vj_lt_mark_t *m)
{
    SceKernelThreadInfo ti;
    memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
    m->wall = vj_now();
    m->ok = sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) >= 0;
    m->run = (uint64_t)ti.runClocks; m->tpre = ti.threadPreemptCount; m->ipre = ti.intrPreemptCount;
}
#else
static void vj_lt_mark(vj_lt_mark_t *m)            /* (host: the wall clock as the run clock, no preemption counts) */
{
    m->wall = vj_now(); m->run = m->wall; m->tpre = 0; m->ipre = 0; m->ok = 1;
}
#endif
uint64_t dpl_vehjob_us[6];
/* (2026-10-29) the job's phases and the join's 2c by class, microseconds summed since boot (0 in the harness), for the
 * 5 s line: [0] phase 1 (the cars' walks in part mode), [1] 2a, [2] 2b on the job, [3] / [4] 2b on helper 1 / 2, [5] the
 * join's flush placements, [6] its flushes for real, [7] its draw placements (with their records for real), [8] its draws
 * for real, [9] the frames. [5]-[8] only with dpl_vehjob_tsplit (two clock reads a job: ~50 a frame; menu VEHICLE JOB
 * TIMING 0 / 1). */
uint64_t dpl_vehjob_us2[12];   /* ([10] / [11]: helper 1 / 2's walks, F1 SPLIT WALKS) */
int dpl_vehjob_tsplit = 0;
static volatile uint64_t vj_t_fork, vj_t_start, vj_t_end;
static void vj_run_body(xctx *wc, void *ctxp, unsigned part, unsigned parts);
#if defined(XH_HARNESS)
void (*dpl_vehjob_jobhook)(xctx *wc, int start);   /* (tests: t_lod_vehlate.inc, XH_LJ_RW) */
void (*dpl_vehjob_joinhook)(xctx *c);              /* (tests: the join's end, t_lod_vehlate.inc's XH_VJ_ARFLIP=4) */
void (*dpl_vehjob_forkhook)(void);
#endif
static void vj_run(xctx *wc, void *ctxp, unsigned part, unsigned parts)
{
    vj_t_start = vj_now();
#if defined(XH_HARNESS)
    if (dpl_vehjob_jobhook) dpl_vehjob_jobhook(wc, 1);
#endif
    vj_run_body(wc, ctxp, part, parts);
#if defined(XH_HARNESS)
    if (dpl_vehjob_jobhook) dpl_vehjob_jobhook(wc, 0);
#endif
    const uint64_t te_ = vj_now();
    dpl_nearjob_job();                             /* (M4: the near cars core 0 handed over, if any; the cache lock still in force) */
    if (VJ_MUT(70) || VJ_MUT(77) ? vl.c0 != NULL : vl.late) {    /* (LATE JOIN: the stream's guards see it; alone, the ticks skip the cache lock from here) */
        if (vj.np == 1u) __atomic_store_n(&dpl_vehjob_live, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&vl.done, 1, __ATOMIC_RELEASE);
    }
    vj_t_end = te_;                                /* (the job's own end: BALANCE's speeds; the near cars have their own line) */
}
/* (P2 11-26 STEAL) the victim for a thief on part `self` (0: core 0) whose speed is `my` (weight a us): the live range
 * with the most predicted time left; its last unstarted place into *j and its word into *w0. 1 a victim the skip rule
 * allows, 0 none (or refused: *refused = 1). The rule: weight(j) / my <= weight(the victim's other unstarted) / its speed. */
static int vj_st_pick(unsigned self, float my, int force, unsigned *vp, unsigned *j, uint32_t *w0, int *refused)
{
    float best = -1.0f; unsigned bp = 0, bj = 0; uint32_t bw = 0; float brest = 0.0f, bwj = 0.0f, bsv = 0.0f;
    for (unsigned q = 1; q < VP_PARTS; ++q) {
        if (!vj_cw_live[q] || q == self) continue;
        const uint32_t w = __atomic_load_n(&vj_cw[q], __ATOMIC_ACQUIRE);
        const unsigned nx = w >> 16, end = w & 0xFFFFu;
        if (end <= nx) continue;
        uint32_t rest = 0;
        for (unsigned i = nx; i + 1u < end; ++i) rest += vj_weight(i, vp_job[VP_FJ_J(vp_fj[i])].kind);
        const float sv = vj_spd[0][q - 1u] > 0.0f ? vj_spd[0][q - 1u] : 0.0f;
        const float t = sv > 0.0f ? (float)rest / sv : (float)rest;
        if (t > best) { best = t; bp = q; bj = end - 1u; bw = w; brest = (float)rest; bsv = sv;
                        bwj = (float)vj_weight(end - 1u, vp_job[VP_FJ_J(vp_fj[end - 1u])].kind); }
    }
    if (best < 0.0f) return 0;
    if (!force && !(my > 0.0f && bsv > 0.0f && bwj / my <= brest / bsv)) { *refused = 1; return 0; }
    *vp = bp; *j = bj; *w0 = bw;
    return 1;
}
/* the thief's claim of place j at the tail of part q's word w0: 1 its own (the word one shorter) */
static int vj_claim_tail(unsigned q, unsigned j, uint32_t w0, unsigned thief)
{
    uint32_t w = w0;
    if ((w & 0xFFFFu) != j + 1u || (w >> 16) > j) return 0;
    if (!__atomic_compare_exchange_n(&vj_cw[q], &w, (w & 0xFFFF0000u) | j, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
#if defined(XH_HARNESS)
    if (VJ_MUT(51) && j > 0u) --j;                 /* (mutant 51: the wrong place built - one claimed twice, one never) */
    if (vp_built[j]) ++dpl_vehjob_st_dbl;
#endif
    vp_built[j] = (uint8_t)(thief + 1u);
    return 1;
}
static float vj_spd0;                              /* (STEAL: core 0's weight a us as a thief; 0 not measured) */
static uint64_t vj_st_us0;                         /* (this frame's microseconds of core 0's steals) */
static volatile uint64_t vj_th_end[2];             /* (each helper's end: core 0's overrun) */
static int vj_st_force(void)
{
#if defined(XH_HARNESS)
    static int f = -1; if (f < 0) f = getenv("XH_VJ_STEALALL") != NULL; return f;
#else
    return 0;
#endif
}
/* HELPER STEAL: part `part` (the job's or a helper's) has ended its range - it takes the others' tails on its own part,
 * its arena kept; us2 its timing slot (dpl_vehjob_us2: 2 the job's, 3 / 4 the helpers') */
static void vj_part_steal(xctx *wc, unsigned part, unsigned us2)
{
    if (!dpl_vehjob_hsteal || !__atomic_load_n(&vj_cw_on, __ATOMIC_ACQUIRE) || part >= VP_PARTS) return;
    const unsigned w = part - 1u;
    const float my = w < 3u ? vj_spd[0][w] : 0.0f;
    const int force = vj_st_force();
    for (;;) {
        unsigned q, j; uint32_t w0; int refused = 0;
        if (!vj_st_pick(part, my, force, &q, &j, &w0, &refused)) { if (refused) __atomic_add_fetch(&dpl_vehjob_st[3], 1u, __ATOMIC_RELAXED); return; }
        if (!vj_claim_tail(q, j, w0, part)) continue;
        const uint64_t u_ = vj_now();
        vp_keep[part] = !VJ_MUT(50); vp_flo[part] = j; vp_fhi[part] = j + 1u;
        vp_job_run(wc, NULL, part, 1u);
        vp_keep[part] = 0;
        const uint64_t d_ = vj_now() - u_;
        dpl_vehjob_us2[us2] += d_; vj_pus[0][part] += d_;
        __atomic_add_fetch(&dpl_vehjob_st[4], 1u, __ATOMIC_RELAXED);
    }
}
static void vj_run_body(xctx *wc, void *ctxp, unsigned part, unsigned parts)
{
    (void)ctxp; (void)parts;
    VJ_HOLD(7, part);
    if (part != vj.part || wc->par != part + 1u) { vj.abort = 1; vj_release_all(); return; }
    VJ_CYC0(tj_);
    if (!vj.jstage) {
        vp.active = 1; __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* (before its first look at abort: the join's order, reversed) */
        if (vj.walk) vj_release();                 /* (SPLIT WALKS: the helpers walk their cars now) */
        const uint64_t u0_ = vj_now();
        { VJ_CYC0(t1_); vj_walk(wc, part, vj.wc0[part], vj.wc1[part]); VJ_CYC1(t1_, 2);
#if defined(XH_HARNESS)
          dpl_vehjob_wcyc[part] += __builtin_readcyclecounter() - t1_;
#endif
        }
        { const uint64_t d_ = vj_now() - u0_; dpl_vehjob_us2[0] += d_; vj_pus[1][part] = d_; }
        vj.jstage = 1;
    }
    if (vj.walk)                                   /* (the helpers' walks: spun for on the job's own core) */
        for (unsigned k = 0; k + 1u < vj.np; ++k)
            while (vj.hok[k] && !__atomic_load_n(&vj.hwalked[k], __ATOMIC_ACQUIRE))
                if (dpl_par_typed_yield()) { VJ_CYC1(tj_, 1); VJ_CYC1(tj_, 9); return; }   /* (the harness: run again later) */
    const uint64_t u1_ = vj_now();
    vp.active = 0;                                 /* (the part-mode entries off: 2a's own calls run the rows) */
    if (vj.abort) { vj_release_all(); return; }
    { VJ_CYC0(t2_); vj_phase2(wc); VJ_CYC1(t2_, 3); }
    const uint64_t u2_ = vj_now(); dpl_vehjob_us2[1] += u2_ - u1_;
    if (vj.abort) { vj_release_all(); return; }
    /* 2b: every job not real. The flushes only while they build: in real frames the native often refuses every one (a
     * record it leaves to the typed chain) and the try is lost work on the job, so after a frame whose flushes all
     * refused they run for real at the join without a try, but every dpl_vehjob_fltry-th frame */
    const int fl = dpl_vehjob_fltry >= 0 && (!dpl_vehjob_fltry || !vj_fl.skip || ++vj_fl.ago >= (unsigned)dpl_vehjob_fltry);
    vj.fl = fl;
    vp_nfj = 0;
    uint32_t wsum = 0;
    for (unsigned j = 0; j < vp_njob; ++j) {
        vp_job_t *const J = &vp_job[j];
        if (J->real) continue;
        if (J->kind == 1u && !fl) { J->real = 1; ++dpl_vehjob_flskips; vj_rf_count(3u); continue; }
        vp_fj[vp_nfj++] = (uint16_t)j; wsum += vj_weight(vp_nfj - 1u, J->kind);
        /* (recchain) a flush in two halves: entries [0, cnt / 2) at this place, the rest at the next (2b's B entry) */
        J->split = (uint8_t)(dpl_vehjob_fsplit && vj.np > 1u && J->kind == 1u && J->cnt >= 2u && vp_nfj < VP_JOBS);
        if (J->split) {
            J->hb.real = 0; J->hb.pst = 0; J->hb.pairs = 0; J->hb.part = 0; VP_PW_CLEAR(J->hb.pwr);
            vp_fj[vp_nfj++] = (uint16_t)(j | VP_FJ_B); wsum += vj_weight(vp_nfj - 1u, J->kind);
        }
    }
    /* the ranges: contiguous, in job order (a job may read the records of the jobs before it in its own part's arena),
     * by weight (vj_weight: last frame's build at that place) - the first to this part, the next to the helpers in
     * part order (an unused part between them gets an empty range) */
    const unsigned np = vj.np;
    unsigned ps[3] = { part, 0u, 0u }, b[4] = { 0u, vp_nfj, vp_nfj, vp_nfj };
    for (unsigned k = 0; k + 1u < np; ++k) ps[k + 1u] = vj.hp[k];
    {   /* (VEHICLE JOB BALANCE: part s's share in proportion to its worker's speed; equal shares with the switch off) */
        unsigned wk[3] = { 0u, 0u, 0u }; float cum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        for (unsigned s = 0; s < np; ++s) wk[s] = ps[s] - 1u;
        vj_targets(0u, wk, np, cum);
        uint32_t acc = 0; unsigned s = 1;
        for (unsigned k = 0; k < vp_nfj && s < np; ++k) {
            acc += vj_weight(k, vp_job[VP_FJ_J(vp_fj[k])].kind);
            while (s < np && (dpl_vehjob_balance ? (double)acc >= (double)wsum * cum[s] : acc * np >= wsum * s)) b[s++] = k + 1u;
        }
    }
    memset(vp_flo, 0, sizeof vp_flo); memset(vp_fhi, 0, sizeof vp_fhi);
    for (unsigned s = 0; s < np; ++s) {
        vp_flo[ps[s]] = b[s]; vp_fhi[ps[s]] = b[s + 1u];
        uint32_t w = 0;
        for (unsigned k = b[s]; k < b[s + 1u]; ++k) w += vj_weight(k, vp_job[VP_FJ_J(vp_fj[k])].kind);
        vj_pw[0][ps[s]] = w;                       /* (this frame's weight for part ps[s]: its speed at the join) */
    }
    {   /* (P2 11-26 STEAL: each range a claim word - its part claims its front, thieves its tail) */
        int ok_ = (dpl_vehjob_jsteal || dpl_vehjob_hsteal) && !vp_pw_on && vp_nfj <= 0xFFFFu;
        for (unsigned k = 0; k < vp_nfj && ok_; ++k) if (vp_job[VP_FJ_J(vp_fj[k])].split) ok_ = 0;
        for (unsigned q = 0; q < np && ok_; ++q) if (!ps[q] || ps[q] >= VP_PARTS) ok_ = 0;   /* (part 3: part 0's tables, the thief's) */
        memset(vj_cw_live, 0, sizeof vj_cw_live);
        if (ok_) {
            for (unsigned k = 0; k < vp_nfj; ++k) vp_built[k] = 0;
            for (unsigned q = 0; q < np; ++q) { vj_cw[ps[q]] = (b[q] << 16) | b[q + 1u]; vj_cw_live[ps[q]] = 1; }
        } else if (dpl_vehjob_jsteal || dpl_vehjob_hsteal) ++dpl_vehjob_st[7];
        __atomic_store_n(&vj_cw_on, ok_, __ATOMIC_RELEASE);
    }
#if defined(XH_HARNESS)
    memset(dpl_vehpar_jcyc, 0, sizeof dpl_vehpar_jcyc);
    if (getenv("XH_VJ_SPLIT")) {                   /* (tests, XH_VJ_SPLIT: 2b's list and its ranges) */
        printf("  [vj split] %u jobs, weight %u, parts %u:", vp_nfj, wsum, np);
        for (unsigned k = 0; k < vp_nfj; ++k) {
            const vp_job_t *const J = &vp_job[VP_FJ_J(vp_fj[k])];
            printf(" %s%c%u%s", k == b[1] || k == b[2] ? "| " : "", J->kind == 1u ? 'F' : 'D', J->kind == 1u ? vp_half_n(J, (vp_fj[k] & VP_FJ_B) != 0u) : 0u,
                   J->split ? (vp_fj[k] & VP_FJ_B ? "b" : "a") : "");
        }
        printf("\n");
    }
#endif
#if defined(XH_HARNESS)
    if (vj.walk) {                                 /* (tests: the walks ran side by side - the job's path waits for the longest) */
        uint64_t mw = 0;
        for (unsigned q = 0; q <= VP_PARTS; ++q) if (dpl_vehjob_wcyc[q] > mw) mw = dpl_vehjob_wcyc[q];
        if (mw > dpl_vehjob_wcyc[part]) { dpl_vehjob_cyc[9] += mw - dpl_vehjob_wcyc[part]; dpl_vehjob_cyc[1] += mw - dpl_vehjob_wcyc[part]; }
    }
#endif
    VJ_CYC1(tj_, 9);
    {   /* (PLACE ON WORKER: the parts with a range; the last to finish its builds writes the serials) */
        unsigned nl = 0;
        for (unsigned s = 0; s < np; ++s) nl += b[s] < b[s + 1u];
        __atomic_store_n(&vp_pw_left, nl, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&vj.pub, 1, __ATOMIC_RELEASE);
    vj_release_all();
    if (vp_flo[part] < vp_fhi[part]) { const uint64_t u3_ = vj_now(); VJ_CYC0(t3_); vp_job_run(wc, NULL, part, 1u); VJ_CYC1(t3_, 4);
        const uint64_t d_ = vj_now() - u3_; dpl_vehjob_us2[2] += d_; vj_pus[0][part] = d_; }
    vj_part_steal(wc, part, 2u);                   /* (P2 11-26 HELPER STEAL: the others' tails) */
    VJ_CYC1(tj_, 1);
}

/* ---- VEHICLE JOB LATE JOIN (above, with the switch) ---- */
void dpl_vehjob_join(xctx *restrict c);
static int vl_ended(void);
static void vl_say(const char *what)
{
    char line[160];
    snprintf(line, sizeof line, "[fail] [veh job] %s: job %d, %u cars", what, vl.done, vj.n);
    if (dpl_vehjob_log) dpl_vehjob_log(line);
#if defined(XH_HARNESS)
    printf("  %s\n", line);
#endif
}
/* every part of the job has ended; 0: the watchdog (a [fail] line, the job given up, the row off) */
static int vl_wait(void)
{
    if (vl.dead) return 0;
#if defined(XH_HARNESS)
    {   static int m5x_;                           /* (tests: mutants 53 / 54 - the device's 2 s watchdog, once: no wait, the helpers
                                                    * released; 53 with vl_recover, 54 without it - the old hole) */
        if ((VJ_MUT(53) || VJ_MUT(54)) && !m5x_) {
            m5x_ = 1; vj_release_all();
            vl.dead = 1; vl.paired = 0; ++dpl_vehjob_late_fails; __atomic_store_n(&dpl_vehjob_live, 0, __ATOMIC_RELEASE);
            vl_say("the join's 2 s watchdog (forced, as the device's)");
            return 0;
        }
    }
    if (VJ_MUT(43)) {                              /* (tests: a job that never ends: it runs now, its results are not used) */
        if (vj.walk) { dpl_par_typed_wait_on(vj.jw); vj_release_all(); }   /* (SPLIT WALKS: the second holds paired, as the join) */
        dpl_par_typed_wait();
        vl.dead = 1; ++dpl_vehjob_late_fails; __atomic_store_n(&dpl_vehjob_live, 0, __ATOMIC_RELEASE);
        vl_say("the join's watchdog (forced)");
        return 0;
    }
    if (xh_par_job_mode != 2) {
    dpl_par_typed_wait();                          /* (the harness's jobs run here) */
    return 1;
    }
#endif
    const uint64_t t0 = vj_now();
    for (uint32_t n = 0;; ++n) {
        if (vl_ended()) return 1;
        if (!(n & 0x3FFu) && VL_LATE_US(t0)) {
            __atomic_store_n(&vj.abort, 1, __ATOMIC_SEQ_CST);   /* (first: a helper let go before the job began must not walk) */
            vj_release_all();                      /* (P2 11-17 SPLIT WALKS: a helper re-held after its walks wakes - the job had not
                                                    * published, so it finds nothing and ends - instead of keeping its worker asleep;
                                                    * P2 11-27: every held helper, so vl_recover can pair them all) */
            vl.dead = 1; vl.paired = 0; ++dpl_vehjob_late_fails;   /* (dpl_vehjob_live stays: the cache lock holds while the job may run) */
            vl_say("the join's 2 s watchdog");
            return 0;
        }
    }
}
/* core 0 has spun 2 s on the cache lock with a late job out: a [fail] line, the job given up as at the join's watchdog; the row runs unlocked (1) */
static int vl_lock_dead(xctx *restrict c)
{
    if (c->par || !vl.c0) return 0;
    __atomic_store_n(&vj.abort, 1, __ATOMIC_SEQ_CST);
    vj_release_all();                              /* (P2 11-27: as the join's watchdog) */
    vl.dead = 1; vl.paired = 0; ++dpl_vehjob_late_fails;
    vl_say("the cache lock's 2 s watchdog");
    return 1;
}
static int vl_over(void)
{
    if (!vl.late) return 0;                        /* (the job's copy: a given-up job is past its budget, so it builds nothing more) */
#if defined(XH_HARNESS)
    if (VJ_MUT(44)) { ++dpl_vehjob_over; return 1; }
#endif
    if (vj_now() - vj_t_fork <= VL_BUDGET_US) return 0;
    __atomic_add_fetch(&dpl_vehjob_over, 1u, __ATOMIC_RELAXED);
    return 1;
}
static int vl_ended(void)
{
    int all = __atomic_load_n(&vl.done, __ATOMIC_ACQUIRE);
    for (unsigned k = 0; k + 1u < vj.np && all; ++k) all = !vj.hok[k] || __atomic_load_n(&vl.hdone[k], __ATOMIC_ACQUIRE);
    return all;
}
/* (P2 11-27) LATE JOIN WATCHDOG RECOVERY: a job given up at a watchdog, once it has ended (every part's own flag:
 * non-blocking), has its workers paired - dpl_par_typed_wait returns at once, tasync / busy clear - and the row comes
 * back; at most VL_RECOVER times a session, then it stays off. A [fail] line each time. Called at each fork try. */
#define VL_RECOVER 3u
uint32_t dpl_vehjob_recovers;
static void vl_recover(void)
{
    if (!vl.dead || vl.paired) return;
#if defined(XH_HARNESS)
    if (VJ_MUT(54)) return;                        /* (tests: the old hole) */
    if (xh_par_job_mode == 2)
#endif
    if (!vl_ended()) return;                       /* (every part has flagged its end: the waits below return at once) */
    dpl_par_typed_wait_on(vj.jw);                  /* (the given-up job's own workers only - no other job joined here; the harness
                                                    * runs a job at its wait: "ended by now") */
    for (unsigned k = 0; k + 1u < vj.np; ++k) if (vj.hok[k]) dpl_par_typed_wait_on(vj.hw[k]);
    vp.active = 0; vp.vjob = 0; vp.jobs = 0;       /* (what the join left to the given-up job) */
    vp_njob = vp_nflush = vp_ndraw = 0;
    vp_mc_private = 0; __atomic_store_n(&dpl_vehjob_live, 0, __ATOMIC_RELEASE);
    vl.paired = 1;
    if (dpl_vehjob_recovers >= VL_RECOVER) { vl_say("given-up job ended: workers freed, the vehicle job stays serial (3 recoveries)"); return; }
    ++dpl_vehjob_recovers; vl.dead = 0; vl.paired = 0;
    vl_say("given-up job ended: workers freed, LATE JOIN forks the vehicle job again");
}
/* the join still has work on game data: an abort's serial sectors, a job it runs for real (a flush, a draw) */
static int vl_core0_work(void)
{
    if (vj.abort || vl.dead) return 1;
    for (unsigned k = 0; k + 1u < vj.np; ++k) if (!vj.hran[k]) return 1;
    for (unsigned j = 0; j < vp_njob; ++j) if (vp_job[j].real || vp_job[j].hb.real) return 1;
    return 0;
}
static void vl_join(xctx *restrict c);
/* the game (any context but the job's own parts) waits for the job's end before something the job reads goes. Then the records stay for the sort, unless join is set or the join would still read game data
 * (vl_core0_work): then it joins now, on the job's context only, while what it reads is still there. *n and dpl_vehjob_guard_us: the waits that found it running */
/* (P2 11-28, A3 GUARD SITES; Port vehjob_full_1127 ADV C2 / A3) the guards by site, for the per-site skip / defer that comes after:
 * a site = the gate's kind (C a chunk row's entry gate, P the prop row's, F a game heap free, S a sync: DplClockFire / DplStateStep)
 * and the game's caller, [esp] at the gate (the return address into the function that called the row, the free or the clock).
 * Per site: its waits (the job still running), its early joins, and core 0's microseconds in both (the wait + the join's own work).
 * Only with menu GUARD SITES on (dpl_vehjob_gsites, PG_DBG, default 0 = this initializer): off, one load at each guard. Read-only:
 * one guest load at esp, no game write; the HLE log is the same. The port's 5 s line prints and clears it (dpl_vehjob_gs_line).
 * Guards run on any non-part context, so the table is under a byte lock (rare path: 2-4 joins in 5 s on the device). */
int dpl_vehjob_gsites = 0;
enum { VL_GS_N = 64u };
typedef struct { uint32_t ret, waits, joins; uint8_t kind; uint64_t us; } vl_gs_t;
static vl_gs_t vl_gs[VL_GS_N];
static unsigned char vl_gs_lk;
uint32_t dpl_vehjob_gs_lost;                       /* (pairs a full table dropped since the last line) */
static void vl_gs_note(char kind, uint32_t ret, int waited, int joined, uint64_t us)
{
    while (__atomic_test_and_set(&vl_gs_lk, __ATOMIC_ACQUIRE)) { }
    unsigned h = (ret * 2654435761u ^ (uint32_t)(unsigned char)kind * 40503u) & (VL_GS_N - 1u), i = 0;
    for (; i < VL_GS_N; ++i, h = (h + 1u) & (VL_GS_N - 1u)) {
        vl_gs_t *g = &vl_gs[h];
        if (!g->kind) { g->kind = (uint8_t)kind; g->ret = ret; }
        if (g->kind == (uint8_t)kind && g->ret == ret) { g->waits += (uint32_t)waited; g->joins += (uint32_t)joined; g->us += us; break; }
    }
    if (i == VL_GS_N) ++dpl_vehjob_gs_lost;
    __atomic_clear(&vl_gs_lk, __ATOMIC_RELEASE);
}
/* the port's 5 s line (the text after "[veh job] guard sites in 5 s: "): the `max` sites with the most microseconds first, as
 * "C@001D7A2B w3 j3 112.4 ms" (kind @ caller's return address, waits, joins, ms), then the table cleared. 0 = nothing to print. */
int dpl_vehjob_gs_line(char *buf, unsigned cap, unsigned max)
{
    if (!buf || cap < 2u) return 0;
    buf[0] = 0;
    vl_gs_t t[VL_GS_N]; uint32_t lost;
    while (__atomic_test_and_set(&vl_gs_lk, __ATOMIC_ACQUIRE)) { }
    memcpy(t, vl_gs, sizeof t); memset(vl_gs, 0, sizeof vl_gs); lost = dpl_vehjob_gs_lost; dpl_vehjob_gs_lost = 0;
    __atomic_clear(&vl_gs_lk, __ATOMIC_RELEASE);
    if (!dpl_vehjob_gsites) return 0;
    unsigned len = 0, shown = 0, all = 0; uint32_t w = 0, j = 0; uint64_t us = 0;
    for (unsigned k = 0; k < VL_GS_N; ++k) if (t[k].kind) { ++all; w += t[k].waits; j += t[k].joins; us += t[k].us; }
    int n = snprintf(buf, cap, "%u sites, waits %u, joins %u, %.2f ms;", all, (unsigned)w, (unsigned)j, (double)us / 1000.0);
    if (n < 0) return 0;
    len = (unsigned)n < cap ? (unsigned)n : cap - 1u;
    for (; shown < max; ++shown) {
        int b = -1;
        for (unsigned k = 0; k < VL_GS_N; ++k) if (t[k].kind && (b < 0 || t[k].us > t[b].us)) b = (int)k;
        if (b < 0 || len + 1u >= cap) break;
        n = snprintf(buf + len, cap - len, " %c@%08X w%u j%u %.2f ms", (char)t[b].kind, (unsigned)t[b].ret, (unsigned)t[b].waits,
                     (unsigned)t[b].joins, (double)t[b].us / 1000.0);
        if (n < 0) break;
        len += (unsigned)n < cap - len ? (unsigned)n : cap - len - 1u;
        t[b].kind = 0;
    }
    if (lost && len + 1u < cap) { n = snprintf(buf + len, cap - len, "; %u lost", (unsigned)lost); if (n > 0) len += (unsigned)n < cap - len ? (unsigned)n : cap - len - 1u; }
    return all || lost;
}
/* (PH-21) the port's 5 s line (the text after "[veh job] light cache lock holds in 5 s: "), per part that held the lock in the
 * block: "part 1: holds 1234 (matrix 0), clock reads 4936 (33.4 a job frame, 148 job frames); long (>= 1 ms) 2: preempted 2, with a
 * cell fill 0; longest 4571 us wall (light), run 512 us, preemptions 1, fills 0, cells 8; long holds wall/run/preemptions/fills/cells:
 * 4571/512/1/0/8 2210/2190/0/3/8; failed reads 0". Reads only the slots and the job's frame count; writes only vj_lt_epoch (each
 * slot clears its own block fields when it sees a new epoch). A slot's block fields are printed only when they are this epoch's.
 * 0 = nothing to print (DECOMP TIMERS off: no hold timed). */
int dpl_vehjob_lt_line(char *buf, unsigned cap)
{
    static uint32_t h0[VJ_LT_SLOTS], l0[VJ_LT_SLOTS], p0[VJ_LT_SLOTS], q0[VJ_LT_SLOTS], r0[VJ_LT_SLOTS], f0[VJ_LT_SLOTS], m0[VJ_LT_SLOTS], fr0;
    if (!buf || cap < 2u) return 0;
    buf[0] = 0;
    const uint32_t ep = __atomic_load_n(&vj_lt_epoch, __ATOMIC_RELAXED);
    const uint32_t fr = dpl_vehjob_frames, dfr = fr - fr0;
    unsigned len = 0; int any = 0;
#define VJ_LT_PUT(...) do { const int n_ = snprintf(buf + len, cap - len, __VA_ARGS__); \
        if (n_ > 0) len += (unsigned)n_ < cap - len ? (unsigned)n_ : cap - len - 1u; } while (0)
    for (unsigned k = 1; k < VJ_LT_SLOTS; ++k) {
        const vj_lt_t *const s = &vj_lt[k];
        const uint32_t h = s->holds, l = s->longs, p = s->long_pre, q = s->long_fill, r = s->reads, f = s->fails, mt = s->mat;
        const uint32_t dh = h - h0[k], dl = l - l0[k], dp = p - p0[k], dq = q - q0[k], dr = r - r0[k], df = f - f0[k], dm = mt - m0[k];
        h0[k] = h; l0[k] = l; p0[k] = p; q0[k] = q; r0[k] = r; f0[k] = f; m0[k] = mt;
        if (!dh || len + 1u >= cap) continue;
        const int cur = s->epoch == ep;
        VJ_LT_PUT("%spart %u: holds %u (matrix %u), clock reads %u (%.1f a job frame, %u job frames); long (>= 1 ms) %u: preempted %u, with a cell fill %u",
                  any ? "; " : "", k, (unsigned)dh, (unsigned)dm, (unsigned)dr, dfr ? (double)dr / (double)dfr : 0.0, (unsigned)dfr,
                  (unsigned)dl, (unsigned)dp, (unsigned)dq);
        if (cur) {
            VJ_LT_PUT("; longest %u us wall (%s), run %u us, preemptions %u, fills %u, cells %u", (unsigned)s->max_wall,
                      s->max_mat ? "matrix" : "light", (unsigned)s->max_run, (unsigned)s->max_pre, (unsigned)s->max_fill, (unsigned)s->max_cell);
            const uint32_t nk = s->nlong < VJ_LT_KEEP ? s->nlong : VJ_LT_KEEP;
            if (nk) {
                VJ_LT_PUT("; long holds wall/run/preemptions/fills/cells:");
                for (uint32_t i = 0; i < nk; ++i)
                    VJ_LT_PUT(" %u/%u/%u/%u/%u", (unsigned)s->lh[i].wall, (unsigned)s->lh[i].run, (unsigned)s->lh[i].pre, (unsigned)s->lh[i].fill, (unsigned)s->lh[i].cell);
                if (s->nlong > nk) VJ_LT_PUT(" (+%u)", (unsigned)(s->nlong - nk));
            }
        }
        VJ_LT_PUT("; failed reads %u", (unsigned)df);
        any = 1;
    }
    {   static uint32_t fc0[VJ_LT_SLOTS], fh0[VJ_LT_SLOTS], fs0[VJ_LT_SLOTS];   /* (F3) the cell table's stale hits, core 0 and the parts */
        uint32_t dc[VJ_LT_SLOTS], dhh[VJ_LT_SLOTS], ds[VJ_LT_SLOTS], tc = 0, th = 0, ts = 0;
        for (unsigned k = 0; k < VJ_LT_SLOTS; ++k) {
            const uint32_t cc = vj_lt[k].f3_corners, hh = vj_lt[k].f3_hits, ss = vj_lt[k].f3_stale;
            dc[k] = cc - fc0[k]; dhh[k] = hh - fh0[k]; ds[k] = ss - fs0[k]; fc0[k] = cc; fh0[k] = hh; fs0[k] = ss;
            tc += dc[k]; th += dhh[k]; ts += ds[k];
        }
        if (tc && len + 1u < cap) {
            VJ_LT_PUT("%scell table: corners %u, table hits %u, STALE %u (core 0 %u of %u; job %u of %u)", any ? "; " : "",
                      (unsigned)tc, (unsigned)th, (unsigned)ts, (unsigned)ds[0], (unsigned)dc[0],
                      (unsigned)(ds[1] + ds[2] + ds[3]), (unsigned)(dc[1] + dc[2] + dc[3]));
            any = 1;
        }
    }
#undef VJ_LT_PUT
    fr0 = fr;
    __atomic_store_n(&vj_lt_epoch, ep + 1u, __ATOMIC_RELAXED);
    return any;
}
/* (P2 11-30, T2.1 LAYOUT HITS; JOINT_T21 s7, coordinator GO 11-29: the counter only, direct mode NO-GO until it reads p) Whether
 * this frame's vehicle-job layout is last frame's: the go / no-go input of T2.1 direct mode (a part builds straight at its serial
 * offset O_k = the count at the fork + the earlier jobs' sizes; exact only in frames whose every job size, serial count and job list
 * repeat). At the join (2c), per job: its SIZE = the arena count's move across its vp_job_do ([0x3E5088]; PLACE AHEAD moves the count
 * as the placement would, a real run allocates) and its SERIAL COUNT = the record serial counter's move ([0x3E50A0]). A job's
 * IDENTITY, not its index: a draw = (2, its car's guest pointer, its ordinal among that car's draws); a flush = (1, its view, its
 * flush ordinal in the frame). A job carries no sector: the loop's unit is the listed car, and a flush (its ring holds several cars'
 * adds) takes its ordinal among the frame's flushes. (The draw object is one shared view and the instance a stack address that moves
 * with the frame's esp, so neither identifies a draw.) A job HITS when the previous joined frame had the same identity with the same size and
 * serial count. A frame is FULLY HIT when its job list (the identities in order, and their number) is the previous frame's and every
 * job hits: then every O_k and the total are predicted. Per 5 s block: frames, jobs, job hits (misses split: size, serials, new
 * identity), list changes, frames fully hit, and the first miss's position (job index * 16 / jobs) in 16 bins.
 * Only with menu T2.1 LAYOUT HITS on (dpl_t21_lhits, PG_DBG, default 0 = this initializer): off, one load of the switch a join, plus
 * two host stores that run always (vp_lh_car a car in vj_phase2, J->lcar a draw job; no guest access).
 * Read-only: guest loads of two words around each job, no game write; the HLE log is the same. The port's 5 s line prints and
 * clears it (dpl_t21_lh_line). The first frame after it is FIRST turned on finds no previous frame (all new). A later off -> on
 * compares its first frame with the last frame counted before the off (vj_lh_gen keeps counting): one spurious frame a re-toggle. */
int dpl_t21_lhits = 0;
enum { VJ_LH_N = 1024u, VJ_LH_BINS = 16u };   /* (2 x VP_JOBS slots a frame; 2 x 24 KB) */
typedef struct { uint32_t gen, view, ptr, size, ser; uint16_t occ; uint8_t kind; } vj_lh_t;
static vj_lh_t vj_lh_tab[2][VJ_LH_N];              /* (by the frame's parity: this frame's inserts, the previous frame's lookups) */
static uint32_t vj_lh_gen;                         /* (joined frames counted while on; 0 = no previous frame) */
static uint32_t vj_lh_pn, vj_lh_ph, vj_lh_n, vj_lh_h, vj_lh_first;   /* (the previous / this frame's job count and identity hash) */
static uint32_t vj_lh_fj, vj_lh_fh, vj_lh_fs, vj_lh_fr, vj_lh_fnew, vj_lh_flost;   /* (this frame's jobs, hits, misses) */
typedef struct { uint32_t frames, jobs, hits, msize, mser, mnew, lchg, full, lost, bin[VJ_LH_BINS]; } vj_lh_acc_t;
static vj_lh_acc_t vj_lh_acc;
static unsigned char vj_lh_lk;
static void vj_lh_begin(void)
{
    ++vj_lh_gen;
    vj_lh_n = 0; vj_lh_h = 2166136261u; vj_lh_first = 0xFFFFFFFFu;
    vj_lh_fj = vj_lh_fh = vj_lh_fs = vj_lh_fr = vj_lh_fnew = vj_lh_flost = 0;
}
static void vj_lh_job(const vp_job_t *J, unsigned j, uint32_t size, uint32_t ser)
{
    const uint8_t kind = J->kind;
    const uint32_t view = kind == 1u ? J->view : J->lcar, ptr = kind == 1u ? J->idx : 0u;   /* (a draw: its car; its ordinal = occ) */
    const uint32_t g = vj_lh_gen, k0 = ((view * 2654435761u) ^ (ptr * 40503u) ^ kind) & (VJ_LH_N - 1u);
    vj_lh_t *const T = vj_lh_tab[g & 1u], *const P = vj_lh_tab[(g & 1u) ^ 1u];
    unsigned occ = 0, i = 0, h = k0;
    for (; i < VJ_LH_N; ++i, h = (h + 1u) & (VJ_LH_N - 1u)) {   /* (this frame: its slot, after any earlier occurrence) */
        vj_lh_t *const e = &T[h];
        if (e->gen != g) { e->gen = g; e->kind = kind; e->view = view; e->ptr = ptr; e->occ = (uint16_t)occ; e->size = size; e->ser = ser; break; }
        if (e->kind == kind && e->view == view && e->ptr == ptr) ++occ;
    }
    if (i == VJ_LH_N) ++vj_lh_flost;
#if defined(XH_HARNESS)
    if (getenv("XH_T21_LHD")) printf("  [lhd] g %u j %u kind %u view %08X ptr %08X esp %08X size %X ser %u occ %u%c", (unsigned)vj_lh_gen, j, kind, view, ptr, J->esp, size, ser, occ, 10);   /* (tests: each job its identity, size and serials) */
#endif
    vj_lh_h = (vj_lh_h ^ kind) * 16777619u; vj_lh_h = (vj_lh_h ^ view) * 16777619u; vj_lh_h = (vj_lh_h ^ ptr) * 16777619u;
    ++vj_lh_n; ++vj_lh_fj;
    int hit = 0, found = 0;
    if (g > 1u) for (i = 0, h = k0; i < VJ_LH_N; ++i, h = (h + 1u) & (VJ_LH_N - 1u)) {   /* (the previous joined frame's) */
        const vj_lh_t *const e = &P[h];
        if (e->gen != g - 1u) break;
        if (e->kind == kind && e->view == view && e->ptr == ptr && e->occ == occ) {
            found = 1; hit = e->size == size && e->ser == ser;
            if (!hit) { vj_lh_fs += e->size != size; vj_lh_fr += e->size == size; }
            break;
        }
    }
    if (!found) ++vj_lh_fnew;
    if (hit) ++vj_lh_fh; else if (vj_lh_first == 0xFFFFFFFFu) vj_lh_first = j;
}
static void vj_lh_end(void)
{
    const int same = vj_lh_gen > 1u && vj_lh_n == vj_lh_pn && vj_lh_h == vj_lh_ph;
    const int full = same && vj_lh_fh == vj_lh_fj;
    while (__atomic_test_and_set(&vj_lh_lk, __ATOMIC_ACQUIRE)) { }
    ++vj_lh_acc.frames; vj_lh_acc.jobs += vj_lh_fj; vj_lh_acc.hits += vj_lh_fh; vj_lh_acc.msize += vj_lh_fs; vj_lh_acc.mser += vj_lh_fr;
    vj_lh_acc.mnew += vj_lh_fnew; vj_lh_acc.lchg += !same; vj_lh_acc.full += full; vj_lh_acc.lost += vj_lh_flost;
    if (!full && vj_lh_fj) {                       /* (a frame with no miss but a changed list: the list's change is its first miss) */
        const uint32_t f = vj_lh_first == 0xFFFFFFFFu ? vj_lh_fj - 1u : vj_lh_first;
        ++vj_lh_acc.bin[f * VJ_LH_BINS / vj_lh_fj];
    }
    __atomic_clear(&vj_lh_lk, __ATOMIC_RELEASE);
    vj_lh_pn = vj_lh_n; vj_lh_ph = vj_lh_h;
}
/* the port's 5 s line (the text after "[veh job] t2.1 layout hits in 5 s: "), then the block cleared. 0 = nothing to print. */
int dpl_t21_lh_line(char *buf, unsigned cap)
{
    if (!buf || cap < 2u) return 0;
    buf[0] = 0;
    while (__atomic_test_and_set(&vj_lh_lk, __ATOMIC_ACQUIRE)) { }
    const vj_lh_acc_t a = vj_lh_acc;
    memset(&vj_lh_acc, 0, sizeof vj_lh_acc);
    __atomic_clear(&vj_lh_lk, __ATOMIC_RELEASE);
    if (!dpl_t21_lhits || !a.frames) return 0;
    int n = snprintf(buf, cap, "frames %u, jobs %u, job hits %u (misses: size %u, serials %u, new %u), list changes %u, frames fully hit %u"
                     " (%.1f %%); first miss by 16ths of the list:", (unsigned)a.frames, (unsigned)a.jobs, (unsigned)a.hits,
                     (unsigned)a.msize, (unsigned)a.mser, (unsigned)a.mnew, (unsigned)a.lchg, (unsigned)a.full,
                     100.0 * (double)a.full / (double)a.frames);
    if (n < 0) return 0;
    unsigned len = (unsigned)n < cap ? (unsigned)n : cap - 1u;
    for (unsigned b = 0; b < VJ_LH_BINS && len + 1u < cap; ++b) {
        n = snprintf(buf + len, cap - len, " %u", (unsigned)a.bin[b]);
        if (n < 0) break;
        len += (unsigned)n < cap - len ? (unsigned)n : cap - len - 1u;
    }
    if (a.lost && len + 1u < cap) { n = snprintf(buf + len, cap - len, "; %u lost", (unsigned)a.lost); if (n > 0) len += (unsigned)n < cap - len ? (unsigned)n : cap - len - 1u; }
    return 1;
}
#define VJ_LH_DO(j_) do { const unsigned jj_ = (j_);                                                                          \
        if (lh_) { const uint32_t u_ = vp_r32(VJ_PA_USED), s_ = vp_r32(VJ_REC_SERIAL); vp_job_do(c, &vp_job[jj_], jj_);       \
                   vj_lh_job(&vp_job[jj_], jj_, vp_r32(VJ_PA_USED) - u_, vp_r32(VJ_REC_SERIAL) - s_); }                         \
        else vp_job_do(c, &vp_job[jj_], jj_); } while (0)
static uint32_t vl_nj_late;                        /* (M4: core 0 found the job running, at a guard or at the join: next frame's near cars stay on core 0) */
static void vl_wait_end(xctx *restrict c, uint32_t *n, int join, char kind)
{
    if (!dpl_vehjob_late_open || c->par) return;
#if defined(XH_HARNESS)
    if (VJ_MUT(41)) { ++*n; return; }              /* (tests: the guards off) */
#endif
    const int gs_ = dpl_vehjob_gsites;
    const uint32_t ret_ = gs_ ? vp_r32(c->r[4]) : 0u;   /* (GUARD SITES: the caller, before anything moves esp) */
    const uint64_t g0_ = gs_ ? vj_now() : 0u;
    int waited_ = 0, joined_ = 0;
    if (!vl.dead && !vl_ended()) {
        ++*n; waited_ = 1;
        const uint64_t t0 = vj_now();
        (void)vl_wait();
        vl_nj_late = 1;
        dpl_vehjob_guard_us += vj_now() - t0;
    }
    if ((join || vl_core0_work() || dpl_nearjob_pending()) && c == vl.c0) {   /* (M4: nothing the near cars' write-back holds may be freed before it) */
         ++dpl_vehjob_guard_joins; joined_ = !vl.now; vl_join(c); }
    if (gs_ && (waited_ || joined_)) vl_gs_note(kind, ret_, waited_, joined_, vj_now() - g0_);
}
/* a chunk comes or goes, the sector list changes, a restart's masks: joined, so nothing the join holds (the sectors' +21C, real jobs) outlives it */
int dpl_vl_chunk_gate(xctx *restrict c) { ++vl_mc_gen; if (dpl_vehjob_late_open) vl_wait_end(c, &dpl_vehjob_sector_waits, 1, 'C'); return 1; }
int dpl_vl_prop_gate(xctx *restrict c) { if (dpl_vehjob_late_open) vl_wait_end(c, &dpl_vehjob_prop_waits, 0, 'P'); return 1; }
void dpl_vl_free_guard(xctx *restrict c) { vl_wait_end(c, &dpl_vehjob_free_waits, 0, 'F'); }
/* the row of 0x1E1130 ([339924] vtbl+18: arg = the renderer's device object, its vcall +B4 with 0): 0 = not run, the clear left to the join */
int dpl_vl_occ_gate(xctx *restrict c)
{
    if (!dpl_vehjob_late_open) return 1;
#if defined(XH_HARNESS)
    if (VJ_MUT(40)) return 1;
#endif
    vl.occ_obj = vp_r32(c->r[4] + 4u); vl.occ = 1;
    if (++vl.occ_clears > 1u) ++dpl_vehjob_late_clears;
    return 0;
}
static void vl_join(xctx *restrict c)
{
    if (vl.now) return;   /* (11-10) a guard reached inside the join's own real work (vl_wait_end, a heap free): the join is already
                           * running, so return at once and leave its flags (late_open, c0, the private memo) for it to clear at its end */
    const xctx s = *c;
    if (!vl.done) { ++dpl_vehjob_notdone; vl_nj_late = 1; }
    vl.now = 1;
    dpl_vehjob_join(c);
    vl.now = 0; dpl_vehjob_late_open = 0; vl.c0 = NULL;
    if (!VJ_GIVEN(71)) vp_mc_private = 0;          /* (given up: its 2a stays on its own matrix memo) */
    *c = s;
}
#if defined(XH_HARNESS)
void dpl_vehjob_late_reset(void) { memset(&vl, 0, sizeof vl); dpl_vehjob_late_open = 0; vj_pa_last = 0; vj_pa_lastend = 0; vj_pa_cap0 = 0; vp_mc_private = 0; memset(vl_mc, 0, sizeof vl_mc); vj_hole_clear();
                                   vj.forked = 0; vp_njob = vp_nflush = vp_ndraw = 0; }   /* (tests: each run; 11-07: a run the harness stopped with a job open
                                                                                    * leaves no job for the next to join - t_par.c drops its queued body) */
#endif
/* just before the next frame's sort */
void dpl_vehjob_join_sort(xctx *restrict c)
{
    if (dpl_vehjob_late_open) vl_join(c);
#if defined(XH_HARNESS)
    if (dpl_vehjob_gsites && getenv("XH_VJ_GS")) {   /* (tests, A3 GUARD SITES: the port's line, each sort) */
        char b_[512];
        if (dpl_vehjob_gs_line(b_, sizeof b_, 8u)) printf("  [veh job] guard sites: %s\n", b_);
    }
#endif
}
/* before a level change, a pending state transition, a request from the menu that calls the game */
void dpl_vehjob_late_sync(xctx *restrict c)
{
    if (!dpl_vehjob_late_open) return;
    const int gs_ = dpl_vehjob_gsites, joined_ = !vl.now;
    const uint32_t ret_ = gs_ ? vp_r32(c->r[4]) : 0u;   /* (GUARD SITES: DplClockFire's / DplStateStep's caller) */
    const uint64_t g0_ = gs_ ? vj_now() : 0u;
    ++dpl_vehjob_guard_joins; vl_join(c);
    if (gs_ && joined_) vl_gs_note('S', ret_, 0, 1, vj_now() - g0_);
}
/* (P2 2026-11-07) VEHICLE JOB JOIN AT FRAME START (results/f1_latejoin_fs_screen_1107.txt): the late join at the frame start -
 * DplRenderFire's first statement (src/dpl_offload_hle.c), before the port's frame start joins the region - so it runs while
 * core 0 waits for the draw core, not after that wait, before 0x24C1E0, where the draw core has nothing to draw (R409: about
 * 6.4 ms a frame of frame time). Everything it moves ahead of (the port's frame-start hooks, the render frame's prologue)
 * then runs after it, as in the serial order; on the host the moved join is exact, touches no word that code touches and
 * makes no D3D call. Not while AI ONE TICK LATE has its thread (dpl_m7_tick_hook) or the tick's worker jobs are installed
 * (dpl_tick2_begin: group G, PHYSICS ONE TICK LATE): their jobs may still run at the frame start, so the join stays at the
 * sort (dpl_frame_hle.c), as before. dpl_frame_hle.c's joins stay too: they find the job joined, or a frame that came
 * without DplRenderFire. Off or no late job open: one load.
 * Switch `int dpl_vehjob_late_fs = 1;` (menu VEHICLE JOB JOIN AT FRAME START, 0 / 1, default 1 since 11-10: R413's device A/B gained
 * 1.1 fps; 0 joins at the sort as before). It acts only with the late join on, which stays default off (NOT EXACT); the port's menu
 * sets it only with the late mode on. Counters dpl_vehjob_fs_joins (joined here), dpl_vehjob_fs_held (open here, left to the sort). */
int dpl_vehjob_late_fs = 1;
uint32_t dpl_vehjob_fs_joins, dpl_vehjob_fs_held;
extern void (*dpl_m7_tick_hook)(xctx *c);           /* (dpl_frame_hle.c: set by the port's dpl_m7.c once AI ONE TICK LATE's thread is made) */
extern void (*dpl_tick2_begin)(xctx *c);            /* (dpl_frame_hle.c: set by dpl_tick2w.c while group G or PHYSICS ONE TICK LATE is on) */
void dpl_vehjob_join_fs(xctx *restrict c)
{
    if (!dpl_vehjob_late_open || !dpl_vehjob_late_fs) return;
    if (dpl_m7_tick_hook || dpl_tick2_begin) { ++dpl_vehjob_fs_held; return; }
    ++dpl_vehjob_fs_joins;
    vl_join(c);
}

/* a helper (dpl_vehjob_parts > 1, on worker 1 / 2's part): held from the fork until the job releases it; its range of
 * 2b's jobs on its own part (VEH PAR's vp_job_run: its own stack and private arena). No range (an abort: nothing
 * published) - nothing done */
static void vj_help(xctx *wc, void *ctxp, unsigned part, unsigned parts)
{
    (void)ctxp; (void)parts;
    VJ_HOLD(7, part);
    unsigned k = 0;
    while (k + 1u < vj.np && vj.hp[k] != part) ++k;
    if (k + 1u >= vj.np || wc->par != part + 1u) return;
    if (vj.walk && !vj.hwalked[k]) {               /* (SPLIT WALKS: its cars first - none after an abort -, then held again) */
        if (!__atomic_load_n(&vj.abort, __ATOMIC_RELAXED) && vj.wc0[part] < vj.wc1[part]) {
            const uint64_t u_ = vj_now();
#if defined(XH_HARNESS)
            const uint64_t t_ = __builtin_readcyclecounter();
#endif
            vj_walk(wc, part, vj.wc0[part], vj.wc1[part]);
#if defined(XH_HARNESS)
            dpl_vehjob_wcyc[part] += __builtin_readcyclecounter() - t_;
#endif
            { const uint64_t d_ = vj_now() - u_; dpl_vehjob_us2[10u + (k & 1u)] += d_; vj_pus[1][part] = d_; }
        }
        __atomic_store_n(&vj.hwalked[k], 1, __ATOMIC_RELEASE);
        if (dpl_par_typed_rehold(vj.hw[k])) return;   /* (the harness: run again from the start once rereleased) */
    }
    if (!__atomic_load_n(&vj.pub, __ATOMIC_ACQUIRE) || VJ_MUT(8)) { __atomic_store_n(&vl.hdone[k & 1u], 1, __ATOMIC_RELEASE); return; }
    VJ_CYC0(th_);
    if (vp_flo[part] < vp_fhi[part]) { const uint64_t u_ = vj_now(); vp_job_run(wc, NULL, part, 1u);
        const uint64_t d_ = vj_now() - u_; dpl_vehjob_us2[3u + (k & 1u)] += d_; vj_pus[0][part] = d_; }
    vj_part_steal(wc, part, 3u + (k & 1u));        /* (P2 11-26 HELPER STEAL: the others' tails) */
    VJ_CYC1(th_, 7u + k);
    vj.hran[k] = 1;
    vj_th_end[k & 1u] = vj_now();
    __atomic_store_n(&vl.hdone[k & 1u], 1, __ATOMIC_RELEASE);
}

/* SPLIT WALKS: helper part `part`'s stack for the walks (core 0, at the fork), as the job's: the private ring at the
 * bottom (R = [0x310A20] mod 70h), the context copy below esp0, the dummy matrix and the cars' calls below it, no R2.
 * 0: it cannot walk (the job walks its cars) */
static int vj_walk_part(unsigned part, uint32_t ctx, uint32_t rb)
{
    const dpl_par_part_t *const pd = dpl_par_part(part);
    if (!pd || part > VP_PARTS) return 0;
    vp_part_t *const P = &vp_part[part];
    const uint32_t lo = pd->stack_limit + 0x100u;
    P->ring = lo + (rb % 0x70u + 0x70u - lo % 0x70u) % 0x70u;
    P->ctx = (pd->esp0 - 0x300u) & ~15u;
    P->dummy = P->ctx - 0x40u;
    const uint32_t top = (P->dummy - 0x10u - VP_WALK_STACK) & ~15u;
    if ((P->ring - rb) % 0x70u || P->ring - rb < 0x41u * 0x70u || top < P->ring + 4u * 0x70u) return 0;
    P->m = (P->ring - rb) / 0x70u;
    P->cap = (top - P->ring) / 0x70u - 1u;          /* (one entry of slack for the ring guard) */
    if (P->cap > VP_RING_MAX) P->cap = VP_RING_MAX;
    P->n = 0; P->nq = 0; P->cur = 0; P->pend_key = 0; P->pend_light = 0;
    /* (its ring tables: cleared by its walk, on the helper) */
    vp_copy(P->ctx, ctx, VP_CTX);
    return 1;
}

/* core 0, at the listed-car loop of DplVehiclesTimed (c's esp the loop's; ctx the real context, list the 8-byte
 * entries, n of them). 1: the job took the cars (the caller skips its loop; its tail finds no pending add) */
uint32_t dpl_ticks_unsafe(xctx *c);
uint32_t dpl_ticks_shop(xctx *c, uint32_t why);    /* (src/dpl_tickguard_hle.c: VEHICLE JOB IN SHOPS + GARAGE, vjshop) */
static void vl_join(xctx *restrict c);
/* (M4-10, 12-12) the head of both car loops of DplVehiclesTimed, the listed one and the checked one ([ctx+C8h] bit 31, which the first car's update sets: only the cars
 * within 30 m). 1: a part of a given-up job is still inside a car - no car may be updated now, whatever the menu says */
static int vj_loop_head(xctx *restrict c)
{
    if (dpl_vehjob_late_open) vl_join(c);          /* (LATE JOIN: a frame came here without a sort) */
    vl_recover();                                  /* (P2 11-27: a given-up job's workers, once it has ended) */
    if (vj_pa_cap0 && !vj.forked && !VJ_GIVEN(72)) {   /* (PLACE AHEAD: last frame's span back; a given-up job may still write there - its records are the last
                                                    * frame's, the arena counts anew) */
        vp_w32(VJ_PA_CAP, vj_pa_cap0); vj_pa_cap0 = 0;
        dpl_arena_span[0] = dpl_arena_span[1] = dpl_arena_span[2] = 0u;
    }
    vj_hole_clear();                               /* (HOLE SKIP: the last join's list had its prepare, or none comes now) */
    return VJ_GIVEN(78) && __atomic_load_n(&vp.active, __ATOMIC_ACQUIRE) != 0;
}
/* core 0, before the checked loop (it never forks). 1: the caller leaves the loop out */
int dpl_vehjob_checked(xctx *restrict c)
{
    if (VJ_MUT(79)) return 0;                      /* (tests: R461's checked branch, which asked nobody) */
    return vj_loop_head(c);
}
int dpl_vehjob_listed(xctx *restrict c, uint32_t ctx, uint32_t list, uint32_t n)
{
    const int inside = vj_loop_head(c);
    if (inside && !VJ_MUT(80)) { ++dpl_vehjob_late_unsafe; return 1; }   /* (a part still inside a car: these cars are not drawn; 80: R461's order) */
    if (!dpl_veh_job || vj.forked) return 0;
    if (VJ_GIVEN(73)) {                            /* (nothing forks over a running job, whatever LATE JOIN's switch says now) */
        ++dpl_vehjob_late_unsafe;
        return inside;                             /* (0, but for the tests' mutant 80) */
    }
    VJ_CYC0(tf_);
    if (dpl_veh_par || dpl_veh_native) { ++dpl_vehjob_serial[0]; return 0; }
    const int late = dpl_vehjob_late && !vl.dead;
    if (dpl_vehjob_late) {                         /* (not in a race: serial, but a shop / garage frame with vjshop) */
        const uint32_t why_ = vl.dead ? 0u : dpl_ticks_unsafe(c);
        if (vl.dead || (why_ && !dpl_ticks_shop(c, why_))) { ++dpl_vehjob_late_unsafe; return 0; }
    }
    if (n < 1u || n > VP_CARS) { ++dpl_vehjob_serial[1]; return 0; }
    for (uint32_t j = 0; j < n; ++j)
        if ((int32_t)vp_r32(vp_r32(list + 8u * j + 4u) + 0x10u) >= 2) { ++dpl_vehjob_serial[2]; return 0; }
    const unsigned jw = dpl_vehjob_worker == 1 && dpl_par_typed_workers() > 1u ? 1u : 0u;   /* (the job's worker) */
    const unsigned part = 1u + jw;                 /* (that worker's part) */
    const dpl_par_part_t *const pd = dpl_par_typed_workers() ? dpl_par_part(part) : NULL;
    const uint32_t c0 = vp_r32(ctx + 0xA4u);
    if (!pd || c0 > 0x40u) { ++dpl_vehjob_serial[3]; return 0; }
    /* the job's guest stack, as VEH PAR's part: the private ring at the bottom (R = [0x310A20] mod 70h), the context
     * copy below esp0, the dummy matrix and the cars' calls below it; R2 under the cars' 64 KB */
    vp_part_t *const P = &vp_part[part];
    const uint32_t lo = pd->stack_limit + 0x100u, rb = vp_r32(0x00310A20u);
    P->ring = lo + (rb % 0x70u + 0x70u - lo % 0x70u) % 0x70u;
    P->ctx = (pd->esp0 - 0x300u) & ~15u;
    P->dummy = P->ctx - 0x40u;
    vj.ej = P->dummy - 0x10u - 8u;
    vj.r2 = ((P->dummy - 0x10u - VP_WALK_STACK) & ~15u) - VP_RING_BYTES;
    if ((P->ring - rb) % 0x70u || P->ring - rb < 0x41u * 0x70u || vj.r2 < P->ring + 4u * 0x70u) { ++dpl_vehjob_serial[3]; return 0; }
    P->m = (P->ring - rb) / 0x70u;
    P->cap = (vj.r2 - P->ring) / 0x70u - 1u;       /* (one entry of slack for the ring guard) */
    if (P->cap > VP_RING_MAX) P->cap = VP_RING_MAX;
    P->n = 0; P->nq = 0; P->cur = 0; P->pend_key = 0; P->pend_light = 0;
    /* (its ring tables are cleared by its walk, on the job: vj_walk) */
    vp_copy(P->ctx, ctx, VP_CTX);                  /* (core 0 pops its frame at once) */
    vp_gread(vj_ctxsave, ctx, VP_CTX);
    /* the whole real ring into R2 (and kept for an abort): the player's pending adds, and the words an add never writes
     * (+40..+4F of each entry: what the ring held before - records of some types read them) as the serial loop finds them */
    {
        const uint32_t o0 = VJ_MUT(1) ? c0 * 0x70u : 0u;
        vp_gread(vj_prefix + o0, rb + o0, VP_RING_BYTES - o0);
        vp_gwrite(vj.r2 + o0, vj_prefix + o0, VP_RING_BYTES - o0);
    }
    for (uint32_t j = 0; j < n; ++j) vj.car[j] = vp_r32(list + 8u * j + 4u);
    vj.ctx0 = ctx; vj.e0 = c->r[4] - 8u; vj.c0 = c0; vj.n = n; vj.part = part; vj.abort = 0;
    vp_njob = vp_nflush = vp_ndraw = 0;
    vp_w32(ctx + 0xA4u, 0u);                       /* (the loop's tail: nothing pending - the job owns the adds) */
    if (dpl_vehjob_lcpriv) vj_lcp_fork(part + 1u); else { vj_lcp_win = 0; vj_lcp_built = 0; }   /* (off: the next ON rebuilds) */   /* (LIGHT CACHE PRIVATE: the header as the serial loop sees it) */
    dpl_vehjob_live = 1;
    /* 2b's helpers (dpl_vehjob_parts): workers 1 / 2 that are free now, started held BEFORE the job - they run nothing
     * until the job releases them with 2b's ranges fixed, so no helper waits on a core (the workers sit above the
     * threads they share a core with) */
    {
        const unsigned want = dpl_vehjob_parts < 1 ? 1u : dpl_vehjob_parts > 3 ? 3u : (unsigned)dpl_vehjob_parts;
        const unsigned workers = dpl_par_typed_workers();
        vj.np = 1; vj.pub = 0;
        for (unsigned wi = 0; wi < workers && vj.np < want; ++wi)
            if (wi != jw)
            if (!dpl_par_typed_busy(wi) && dpl_par_part(1u + wi)) { vj.hw[vj.np - 1u] = wi; vj.hp[vj.np - 1u] = 1u + wi; ++vj.np; }
        vj.walk = 0; vj.jstage = 0; vj.jw = jw;
        memset(vj_pw, 0, sizeof vj_pw); memset(vj_pus, 0, sizeof vj_pus);   /* (BALANCE: this frame's records; an abort's never noted) */
        for (unsigned k = 0; k + 1u < vj.np; ++k) {
            vj.hran[k] = 0; vj.rel2[k] = 0; vj.hwalked[k] = 0;
            vj.hok[k] = dpl_par_start_typed_held(vj.hw[k], vj_help, c, NULL);
        }
        /* SPLIT WALKS: the cars in contiguous list ranges over the job and the helpers whose part can walk (its stack
         * laid out as the job's, without R2); the rest walk on the job */
        for (unsigned q = 0; q <= VP_PARTS; ++q) vj.wc0[q] = vj.wc1[q] = 0;
        vj.wc0[part] = 0; vj.wc1[part] = n;
        /* (P2 11-17: also under LATE JOIN - results/staged_swlate_1117's audit: the guards and the join wait for every helper's end
         * (vl_ended), the join pairs the second holds after vl_wait, the watchdog releases a re-held helper, rel2 is taken atomically) */
        if (dpl_vehjob_walksplit && vj.np > 1u && n > 1u) {
            unsigned wp[3], nw = 0;
            wp[nw++] = part;
            for (unsigned k = 0; k + 1u < vj.np; ++k) if (vj.hok[k] && vj_walk_part(vj.hp[k], ctx, rb)) wp[nw++] = vj.hp[k];
            if (nw > 1u) {
#if defined(XH_HARNESS)
                if (getenv("XH_VJ_WREV")) { const unsigned t0 = wp[0]; for (unsigned s = 0; s + 1u < nw; ++s) wp[s] = wp[s + 1u]; wp[nw - 1u] = t0; }   /* (tests: the helpers take the first cars) */
#endif
                uint32_t wsum = 0, wcar[VP_CARS];
                for (uint32_t j = 0; j < n; ++j) { wcar[j] = vj_wweight(vj.car[j]); wsum += wcar[j]; }
                unsigned wk[3] = { 0u, 0u, 0u }; float cum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };      /* (VEHICLE JOB BALANCE: by each walker's worker speed) */
                for (unsigned s = 0; s < nw; ++s) wk[s] = wp[s] - 1u;
                vj_targets(1u, wk, nw, cum);
                uint32_t acc = 0; unsigned s = 0, b0 = 0;
                for (uint32_t j = 0; j < n && s + 1u < nw; ++j) {   /* (contiguous, by weight: every part at least one car) */
                    acc += wcar[j];
                    const int due = dpl_vehjob_balance ? (double)acc >= (double)wsum * cum[s + 1u] : acc * nw >= wsum * (s + 1u);
                    if ((due || n - (j + 1u) <= nw - (s + 1u)) && j + 1u > b0) {
                        vj.wc0[wp[s]] = b0; vj.wc1[wp[s]] = j + 1u; b0 = j + 1u; ++s;
                    }
                }
                for (; s < nw; ++s) { vj.wc0[wp[s]] = b0; vj.wc1[wp[s]] = s + 1u == nw ? n : b0; }
                for (unsigned q = 0; q < nw; ++q) {   /* (this frame's walk weight per part: its speed at the join) */
                    uint32_t w = 0;
                    for (uint32_t j = vj.wc0[wp[q]]; j < vj.wc1[wp[q]]; ++j) w += wcar[j];
                    vj_pw[1][wp[q]] = w;
                }
                vj.walk = 1; ++dpl_vehjob_walks;
            }
        }
#if defined(XH_HARNESS)
        memset(dpl_vehjob_wcyc, 0, sizeof dpl_vehjob_wcyc);
#endif
    }
    VJ_CYC1(tf_, 0);
    vj.serR = 0;                                   /* (SERIAL ORDER: the vehicles' serials reserved before the window) */
    if (dpl_vehjob_serorder) {
        vj.ser0 = vp_r32(VJ_REC_SERIAL);
        const uint32_t want = 2u * dpl_vehjob_ser_last;
        vj.serR = want > vj_ser_res ? want : vj_ser_res;
        vp_w32(VJ_REC_SERIAL, vj.ser0 + vj.serR);
    }
    vj.paR = 0; vp_pa_on = 0;                      /* (PLACE AHEAD: the vehicles' span off the top of the arena) */
    if (dpl_vehjob_placeahead) {
        const uint32_t u0 = vp_r32(VJ_PA_USED), cap = vp_r32(VJ_PA_CAP);
        /* (the span: last frame's vehicle bytes and a quarter, at least 4 KB more - VJ_PA_MIN without a last frame) */
        uint32_t R = vj_pa_last ? vj_pa_last + (vj_pa_last / 4u > 0x1000u ? vj_pa_last / 4u : 0x1000u) : VJ_PA_MIN;
        R = (R + 0xFFFu) & ~0xFFFu;
        if (dpl_vehjob_span) R += (dpl_radd_span_chunk * VP_PARTS + 0xFFFu) & ~0xFFFu;   /* (SPAN BUILD: the parts' last chunks, partly empty) */
#if defined(XH_HARNESS)
        if (getenv("XH_VJ_SPR")) R = (uint32_t)strtoul(getenv("XH_VJ_SPR"), NULL, 0);   /* (tests: a span that overflows) */
#endif
        /* (the whole frame allocates below the lowered top, the vehicles' bytes counted: twice last frame's use at its
         * join, 64 KB more, and the span must fit - no history yet: not this frame) */
        const uint32_t seen = vj_pa_lastend > u0 ? vj_pa_lastend : u0;
        const uint64_t need = 2u * (uint64_t)seen + VJ_PA_SLACK + R;
        if (vj_pa_lastend && (vp_r32(VJ_PA_READY) & 0xFFu) && !(vp_r32(VJ_PA_FULL) & 0xFFu) && need <= cap) {
            vj.pa0 = cap - R; vj.paR = R; vj.paf0 = dpl_radd_part_ahead_full;
            vj_pa_cap0 = cap;                      /* (the capacity back at the next frame's vehicle loop: dpl_vehjob_listed) */
            dpl_arena_span[0] = cap; dpl_arena_span[1] = dpl_arena_span[2] = 0u;
            vp_w32(VJ_PA_CAP, cap - R);
            vp_pa_lo = vp_pa_cur = cap - R; vp_pa_top = cap;
            vp_pa_on = 1;
        } else ++dpl_vehjob_pa_refused;
    }
#if defined(XH_HARNESS)
    {   /* (tests: XH_VJ_PW=0 / 1 the switch, XH_VJ_PWMUT=n its mutants; XH_VJ_JHASH=1 an arena hash at each join's end) */
        static int pwe = -2, pwm = -2;
        if (pwe == -2) pwe = getenv("XH_VJ_PW") ? atoi(getenv("XH_VJ_PW")) : -1;
        if (pwm == -2) pwm = getenv("XH_VJ_PWMUT") ? atoi(getenv("XH_VJ_PWMUT")) : 0;
        if (pwe >= 0) dpl_vehjob_placeworker = pwe;
        dpl_vehjob_pwmut = pwm;
    }
#endif
#if defined(XH_HARNESS)
    {   static int sbe = -2;                       /* (tests: XH_VJ_SPAN the switch; _SPCH the chunk, _SPGAP 16 bytes left between chunks, _SPJIT a wait
                                                    * before each claim, _SPJUNK the span's old bytes, _SPCHK the checked form, _SPMUT its mutants) */
        if (sbe == -2) {
            sbe = getenv("XH_VJ_SPAN") ? atoi(getenv("XH_VJ_SPAN")) : -1;
            if (getenv("XH_VJ_SPCH")) dpl_radd_span_chunk = (uint32_t)strtoul(getenv("XH_VJ_SPCH"), NULL, 0);
            if (getenv("XH_VJ_SPGAP")) dpl_radd_span_gap = (uint32_t)atoi(getenv("XH_VJ_SPGAP"));
            if (getenv("XH_VJ_SPJIT")) dpl_radd_span_jit = (uint32_t)atoi(getenv("XH_VJ_SPJIT"));
            if (getenv("XH_VJ_SPJUNK")) dpl_radd_span_junk = (uint32_t)strtoul(getenv("XH_VJ_SPJUNK"), NULL, 0);
            if (getenv("XH_VJ_SPCHK")) dpl_radd_span_chk = (uint32_t)atoi(getenv("XH_VJ_SPCHK"));
            if (getenv("XH_VJ_SPMUT")) dpl_radd_span_slip = (uint32_t)atoi(getenv("XH_VJ_SPMUT"));
        }
        if (sbe >= 0) dpl_vehjob_span = sbe;
        dpl_radd_span_lo = vp_pa_lo;
        if (dpl_radd_span_junk && vp_pa_on) { const uint32_t b_ = vp_r32(0x003E5080u); for (uint32_t a = vp_pa_lo; a + 4u <= vp_pa_top; a += 4u) vp_w32(b_ + a, dpl_radd_span_junk ^ a * 0x9E3779B1u); }
    }
#endif
    vp_sb_on = vp_pa_on && dpl_vehjob_span;        /* (SPAN BUILD: this frame's, at the fork) */
    vp_sb_base = vp_r32(0x003E5080u);
    vp_pw_on = vp_pa_on && dpl_vehjob_placeworker; /* (PLACE ON WORKER: this frame's, at the fork) */
    vp_pw_ser_on = vp_pw_on && vj.serR != 0u; vp_pw_ser0 = vj.ser0; vp_pw_left = 0; vp_pw_frames += vp_pw_on;
    for (unsigned q = 0; q <= VP_PARTS; ++q) vp_pwlog[q].n = 0;
#if defined(XH_HARNESS)
    {   static int got; if (!got) { got = 1;       /* (tests: the steal switches, at the first fork - before any join) */
            if (getenv("XH_VJ_JSTEAL")) dpl_vehjob_jsteal = atoi(getenv("XH_VJ_JSTEAL"));
            if (getenv("XH_VJ_HSTEAL")) dpl_vehjob_hsteal = atoi(getenv("XH_VJ_HSTEAL"));
            if (getenv("XH_VJ_OWNSTOP")) vj_ownstop = (unsigned)atoi(getenv("XH_VJ_OWNSTOP"));
            if (getenv("XH_VJ_GS")) dpl_vehjob_gsites = atoi(getenv("XH_VJ_GS"));   /* (A3 GUARD SITES) */
            if (getenv("XH_T21_LH")) dpl_t21_lhits = atoi(getenv("XH_T21_LH")); } }   /* (T2.1 LAYOUT HITS) */
#endif
    vj_cw_on = 0; vj_th_end[0] = vj_th_end[1] = 0; vj_st_us0 = 0;   /* (STEAL: no claim words until the cut) */
    vl.now = 0; vl.done = 0; vl.hdone[0] = vl.hdone[1] = 0; vl.occ = 0; vl.occ_clears = 0; vl.c0 = late ? c : NULL; vl.late = late;
    vp_mc_private = late;
    if (late && vl_mc_seen != vl_mc_gen) { memset(vl_mc, 0, sizeof vl_mc); vl_mc_seen = vl_mc_gen; }
#if defined(XH_HARNESS)
    if (dpl_vehjob_forkhook) dpl_vehjob_forkhook();
#endif
    /* (P2 11-10, JOIN WORK step 2) the real arena's flags as the fork sees them, for the job's part mode (dpl_radd_native_hle.c's
     * rn_arena): core 0 may reset or fill the arena while the job builds; the placement at the join keeps its live checks */
    dpl_radd_part_arena = (vp_r32(VJ_PA_READY) & 0xFFu) && !(vp_r32(VJ_PA_FULL) & 0xFFu) ? 1 : 2;
#if defined(XH_HARNESS)
    if (getenv("XH_VJ_ARLIVE")) dpl_radd_part_arena = 0;   /* (tests: part mode on the live flags, as before step 2) */
#endif
    vl_nj_late = 0;
    dpl_nearjob_open(late);                        /* (M4: the job will ask for the near cars) */
    vj_t_fork = vj_now(); vj_t_start = vj_t_end = 0;
    if (!dpl_par_start_typed(jw, vj_run, c, NULL)) {
        dpl_nearjob_open(0);
        vj.abort = 1;
        vj_release_all();                          /* (the helpers find nothing published: joined at once) */
        for (unsigned k = 0; k + 1u < vj.np; ++k) if (vj.hok[k]) dpl_par_typed_wait_on(vj.hw[k]);
        vp_w32(ctx + 0xA4u, c0);
        if (vj.paR) {                              /* (PLACE AHEAD: the span back, nothing in it) */
            vp_w32(VJ_PA_CAP, vj_pa_cap0); vj_pa_cap0 = 0; vj.paR = 0; vp_pa_on = 0;
            dpl_arena_span[0] = dpl_arena_span[1] = dpl_arena_span[2] = 0u;
        }
        dpl_vehjob_live = 0; ++dpl_vehjob_serial[3]; vl.c0 = NULL; vp_mc_private = 0; dpl_radd_part_arena = 0; return 0;
    }
    vj.forked = 1;
    dpl_vehjob_late_open = late;
    VJ_TFORK();
    return 1;
}

/* the abort: the listed cars serially on core 0 (on the job's context copy, the player's pending adds back in the real
 * ring), then the loop's last flush */
static void vj_serial(xctx *restrict c)
{
    vp_part_t *const P = &vp_part[vj.part];
    const uint32_t esp00 = c->r[4];                /* (a job given up may still run on its stack: the context on core 0's) */
    const uint32_t rb = vp_r32(0x00310A20u), ctx = vl.dead ? ((c->r[4] - 0x1000u - VP_CTX) & ~15u) : P->ctx;
    if (vl.dead) c->r[4] = ctx - 0x10u;
    vp_gwrite(rb, vj_prefix, VP_RING_BYTES);
    vp_gwrite(ctx, vj_ctxsave, VP_CTX);
    vp_w32(ctx + 0xA4u, vj.c0);
    const xctx before = *c;
    for (unsigned j = 0; j < vj.n && !vj.walking; ++j) {   /* (given up inside a car: only the player's pending adds below) */
        X_PUSH32(ctx);
        X_PUSH32(0x0018B95Fu);
        c->r[1] = vj.car[j];
        { const uint32_t s_ = xv_cur_fn; VP_UPDATE(c); xv_cur_fn = s_; }
    }
    const uint32_t cnt = vp_r32(ctx + 0xA4u);
    if (cnt) {
        const uint32_t tgt = vp_r32(ctx + 0xA0u);
        vp_w32(ctx + 0xA4u, 0u);
        X_PUSH32(cnt); X_PUSH32(rb); X_PUSH32(0x0018B9F1u);
        c->r[1] = tgt;
        vp_call(c, vp_r32(vp_r32(tgt) + 0x34u));
    }
    const uint32_t esp = c->r[4];
    *c = before; c->r[4] = vl.dead ? esp00 : esp;
}

/* before the game update's epilogue: the job's records placed after the update's others (2c), or the cars serially */
/* (P2 11-26) JOIN STEAL: core 0 at the join builds the parts' unstarted tails on typed part 0 instead of spinning,
 * one job at a time, while the skip rule allows; then it waits as before. Its added time past the parts' own end is
 * counted (dpl_vehjob_st[5]). */
static unsigned vj_st_j;
static void vj_steal_fn(xctx *wc, void *ctxp, unsigned part, unsigned parts)
{
    (void)ctxp; (void)parts;
    vp_flo[part] = vj_st_j; vp_fhi[part] = vj_st_j + 1u;
    vp_job_run(wc, NULL, part, 1u);
}
static void vj_join_steal(xctx *restrict c)
{
#if defined(XH_HARNESS)
    if (xh_par_job_mode != 2) dpl_par_typed_wait();   /* (the harness's job and helpers run here: the leftovers after them) */
#endif
    if (!__atomic_load_n(&vj_cw_on, __ATOMIC_ACQUIRE) || vj.abort || vl_given()) return;   /* (given up at a guard: its builds are not used) */
    ++dpl_vehjob_st[0];
    {   int left = 0;
        for (unsigned q = 1; q < VP_PARTS; ++q)
            if (vj_cw_live[q]) { const uint32_t w = __atomic_load_n(&vj_cw[q], __ATOMIC_ACQUIRE); left |= (w & 0xFFFFu) > (w >> 16); }
        if (!left) return;
        ++dpl_vehjob_st[1]; }
    float my = vj_spd0;
    if (!(my > 0.0f) && vj_spd[0][0] > 0.0f) my = vj_spd[0][0] * 100.0f / (float)(dpl_vehjob_seed[0] ? dpl_vehjob_seed[0] : 100u);
    const int force = vj_st_force();
    uint64_t te = 0; int n = 0;
    for (;;) {
        unsigned q, j; uint32_t w0; int refused = 0;
        if (!vj_st_pick(0u, my, force, &q, &j, &w0, &refused)) { if (refused) ++dpl_vehjob_st[3]; break; }
        if (!vj_claim_tail(q, j, w0, 0u)) continue;
        const uint64_t u_ = vj_now();
        vp_keep[0] = n && !VJ_MUT(50); vj_st_j = j;
        dpl_par_run_typed(vj_steal_fn, c, NULL, 1u);  /* (part 0 here, on its own context) */
        vp_keep[0] = 0;
        te = vj_now(); vj_st_us0 += te - u_; ++n; ++dpl_vehjob_st[2];
    }
    if (n && vl_ended()) {                         /* (core 0 past the parts' own end: the overrun) */
        uint64_t tm = vj_t_end;
        for (unsigned k = 0; k < 2u; ++k) if (vj_th_end[k] > tm) tm = vj_th_end[k];
        if (tm && te > tm) dpl_vehjob_st[5] += (uint32_t)(te - tm);
    }
}
/* (STEAL, the join) each part's built weight from who claimed what (BALANCE's speeds), core 0's speed as a thief */
static void vj_steal_note(void)
{
    for (unsigned q = 0; q <= VP_PARTS; ++q) vj_pw[0][q] = 0;
    for (unsigned k = 0; k < vp_nfj; ++k)
        if (vp_built[k] && vp_built[k] <= VP_PARTS + 1u) vj_pw[0][vp_built[k] - 1u] += vj_weight(k, vp_job[VP_FJ_J(vp_fj[k])].kind);
    if (vj_pw[0][0] && vj_st_us0) { const float r = (float)vj_pw[0][0] / (float)vj_st_us0; vj_spd0 = vj_spd0 > 0.0f ? vj_spd0 * 0.75f + r * 0.25f : r; }
    vj_pw[0][0] = 0;
}
static int vl_wait(void);
void dpl_vehjob_join(xctx *restrict c)
{
    if (!vj.forked) return;
    if (dpl_vehjob_late_open && !vl.now) return;   /* (LATE JOIN: the update's end; the sort's) */
    vj.forked = 0;
    vj_hole_clear();                               /* (HOLE SKIP: this join's list only) */
    VJ_TWAIT();
    const uint64_t tj0_ = vj_now();
    if (dpl_vehjob_jsteal) vj_join_steal(c);      /* (P2 11-26 JOIN STEAL: work instead of the spin) */
    if (vl.c0 && !vl_wait()) vj.abort = 1;         /* (LATE JOIN: the watchdog; given up, the sectors serially below) */
    else {
    if (vj.walk) { dpl_par_typed_wait_on(vj.jw); vj_release_all(); }   /* (SPLIT WALKS: the helpers' second holds paired) */
    dpl_par_typed_wait();
    }
    if (vl.c0 && (c->r[4] - 0x400u) < vj.e0) vj.e0 = ((c->r[4] - 0x400u) & ~15u) | (vj.e0 & 15u);   /* (a join deep in a tick: the serial esps below it) */
    const uint64_t tj1_ = vj_now();
    VJ_CYC0(tw_);
    const int given = VJ_GIVEN(76);                /* (M4 12-11: its workers may still run, vl_recover tidies up after them) */
    if (!given) dpl_vehjob_live = 0;
    dpl_radd_part_arena = 0;                       /* (JOIN WORK step 2: the job is done; part mode back on the live flags) */
    /* (a given-up walk goes on queueing: its draws must not turn real beside core 0. Only its own parts. And until it has left its car no
     * car is updated here: every draw and add of a walk reads the context again from [car+21Ch], which an update rewrites) */
    if (VJ_GIVEN(74)) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* (abort is set; then active: a job that starts only now sees one of the two) */
        int was = 1, own = 1 << (vj.part + 1u);
        for (unsigned k = 0; k + 1u < vj.np; ++k) own |= 1 << (vj.hp[k] + 1u);
        (void)__atomic_compare_exchange_n(&vp.active, &was, own, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    } else { vp.active = 0; vp.vjob = 0; vp.jobs = 0; }
    vj.walking = VJ_GIVEN(78) && __atomic_load_n(&vp.active, __ATOMIC_ACQUIRE);
    /* (M4) the near cars first: their slot ran in the update, before this join, and a vehicle's record built for real below reads what it
     * left in the cars (their light). Before the serials change over and the span's guard looks at the arena, as the slot's own records were */
    dpl_nearjob_join(c, vl_nj_late);
    uint32_t ser_save = 0;                         /* (SERIAL ORDER: the vehicles number from their own base) */
    if (vj.serR) { ser_save = vp_r32(VJ_REC_SERIAL); vp_w32(VJ_REC_SERIAL, vj.ser0); }
    if (vj.abort) {
        ++dpl_vehjob_aborts;
        if (!given) vp_pw_undo_all();              /* (PLACE ON WORKER: the span as the parts' preplace left it; given up, nothing reads it) */
        vj_serial(c);
    } else {
        const uint32_t delta = vj.e0 - vj.ej;      /* the job's stack -> core 0's (the serial esps: free below its esp) */
        /* a flush for real: its entries in a scratch ring on core 0's free stack for the call (R2 may lie in the job's
         * private arena, which the later jobs' placements still read) */
        vp.ring = ((vj.e0 - 0x8000u) & ~15u) - VP_RING_BYTES;
        for (unsigned j = 0; j < vp_njob; ++j) {
            vp_job_t *const J = &vp_job[j];
            if (VJ_MUT(3)) continue;
            J->esp += delta;
            if (J->kind == 2u) J->ptr += delta;
            if (J->light) { J->lesp += delta; J->lpt += delta; J->lout += delta; }
        }
        {                                          /* (the frames' own job-stack words: vp_rebase) */
            const dpl_par_part_t *const pd = dpl_par_part(vj.part);
            vp.rb_lo = pd ? pd->stack_limit : 0u;
            vp.rb_n = pd && !VJ_MUT(6) ? pd->stack_base - pd->stack_limit : 0u;
            vp.rb_delta = delta;
#if defined(XH_HARNESS)
            dpl_vehjob_rb_r2 = vj.r2;
#endif
        }
        /* a helper's range it did not build (not started, or nothing published to it): for real in 2c */
        for (unsigned k = 0; k + 1u < vj.np; ++k)
            if (!vj.hran[k] && !VJ_MUT(8)) {
                for (unsigned i = vp_flo[vj.hp[k]]; i < vp_fhi[vj.hp[k]]; ++i) {
                    if (vj_cw_on && vp_built[i]) continue;   /* (STEAL: another part built it) */
                    vp_job_t *const J = &vp_job[VP_FJ_J(vp_fj[i])];
                    if (vp_fj[i] & VP_FJ_B) J->hb.real = 1; else J->real = 1;   /* (recchain: one half real = the flush) */
                    vj_rf_count(4u);
                }
                ++dpl_vehjob_hmiss;
            }
        if (vj_cw_on)                              /* (STEAL: a place nobody claimed - forced only - for real) */
            for (unsigned i = 0; i < vp_nfj; ++i)
                if (!vp_built[i]) { vp_job_t *const J = &vp_job[VP_FJ_J(vp_fj[i])]; if (!J->real) { J->real = 1; vj_rf_count(4u); ++dpl_vehjob_st[6]; } }
#if defined(XH_HARNESS)
        if (vj_cw_on && getenv("XH_VJ_SPLIT")) {   /* (tests: who built each place, and the steal counters) */
            printf("  [vj steal] built by:");
            for (unsigned i = 0; i < vp_nfj; ++i) printf(" %u", (unsigned)vp_built[i]);
            printf(" | st %u %u %u %u %u %u %u %u dbl %u\n", dpl_vehjob_st[0], dpl_vehjob_st[1], dpl_vehjob_st[2], dpl_vehjob_st[3],
                   dpl_vehjob_st[4], dpl_vehjob_st[5], dpl_vehjob_st[6], dpl_vehjob_st[7], dpl_vehjob_st_dbl);
        }
#endif
#if defined(XH_HARNESS)
        if (getenv("XH_VJ_SPLIT")) {               /* (tests, XH_VJ_SPLIT: each 2b job's build by part) */
            printf("  [vj cost]");
            for (unsigned i = 0; i < vp_nfj; ++i) {
                const vp_job_t *J = &vp_job[VP_FJ_J(vp_fj[i])];
                const vp_job_t B = vp_half_b(J);
                const unsigned hb = (vp_fj[i] & VP_FJ_B) != 0u;
                if (hb) J = &B;
                printf(" %c%u%s/p%u%s:%llu(op%u,b%u)", J->kind == 1u ? 'F' : 'D', J->kind == 1u ? vp_half_n(&vp_job[VP_FJ_J(vp_fj[i])], hb) : 0u,
                       vp_job[VP_FJ_J(vp_fj[i])].split ? (hb ? "b" : "a") : "", J->part, J->real ? "r" : "", (unsigned long long)(dpl_vehpar_jcyc[i] / 1000u),
                       J->m1.nop - J->m0.nop, J->m1.used - J->m0.used);
            }
            printf("\n");
        }
#endif
        if (vj.fl) {                               /* (the flush-try skip: every part's builds known now) */
            unsigned tried = 0, built = 0;
            for (unsigned i = 0; i < vp_nfj; ++i) {
                const vp_job_t *const J = &vp_job[VP_FJ_J(vp_fj[i])];
                if (J->kind == 1u) { ++tried; built += vp_fj[i] & VP_FJ_B ? !J->hb.real : !J->real; }
            }
            if (tried) { vj_fl.skip = !built; vj_fl.ago = 0; }
        }
        if (vj_cw_on) vj_steal_note();             /* (STEAL: the weights each part built) */
        vj_weights_note();
        vj_speed_note();                           /* (VEHICLE JOB BALANCE: the parts' speeds for the next frame) */
        if (vj.paR) {                              /* (PLACE AHEAD, Recchain's guard: the arena as the fork left it - its
                                                    * capacity the lowered one, set up, not full, its count under it. 0x24CB20
                                                    * re-sets it whenever ready is 0: a re-set in the window would have put the
                                                    * capacity back over the span. Else every job placed ahead is placed from
                                                    * its part as before - the parts' arenas are intact; a SPAN BUILD job runs for
                                                    * real) */
            const uint32_t capl = vj.pa0;          /* (the span starts at the lowered capacity) */
            if (vp_r32(VJ_PA_CAP) != capl || !(vp_r32(VJ_PA_READY) & 0xFFu) || (vp_r32(VJ_PA_FULL) & 0xFFu) ||
                vp_r32(VJ_PA_USED) > capl || VJ_MUT(30)) {
                if (!VP_PWMUT(46)) vp_pw_undo_all();   /* (PLACE ON WORKER: the span as the parts' preplace left it) */
                for (unsigned j = 0; j < vp_njob; ++j) {
                    if (vp_job[j].pst == 2) vp_job[j].pst = 1;
                    if (vp_job[j].hb.pst == 2) vp_job[j].hb.pst = 1;
                    if (vp_job[j].pst == 3) vp_job[j].pst = -1;   /* (SPAN BUILD: no private copy to place: for real) */
                    if (vp_job[j].hb.pst == 3) vp_job[j].hb.pst = -1;
                }
                ++dpl_vehjob_pa_void;
            }
        }
        const uint32_t r0 = dpl_vehpar_jobs_real + dpl_vehpar_djobs_real;
        const int lh_ = dpl_t21_lhits;            /* (T2.1 LAYOUT HITS: each job's size and serial count, read-only) */
        if (lh_) vj_lh_begin();
        if (VJ_MUT(5)) for (unsigned j = vp_njob; j-- > 0;) vp_job_do(c, &vp_job[j], j);
        else if (!dpl_vehjob_tsplit) for (unsigned j = 0; j < vp_njob; ++j) VJ_LH_DO(j);
        else for (unsigned j = 0; j < vp_njob; ++j) {   /* (the join's 2c by class: which counter the job moved) */
            const uint32_t a_ = dpl_vehpar_jobs, b_ = dpl_vehpar_jobs_real, d_ = dpl_vehpar_djobs;
            const uint64_t t_ = vj_now();
            VJ_LH_DO(j);
            const uint64_t e_ = vj_now() - t_;
            dpl_vehjob_us2[dpl_vehpar_jobs != a_ ? 5 : dpl_vehpar_jobs_real != b_ ? 6 : dpl_vehpar_djobs != d_ ? 7 : 8] += e_;
        }
        if (lh_) {
            vj_lh_end();
#if defined(XH_HARNESS)
            if (getenv("XH_T21_LH")) {           /* (tests: the port's line, each join) */
                char b_[400];
                if (dpl_t21_lh_line(b_, sizeof b_)) printf("  [veh job] t2.1 layout hits: %s%c", b_, 10);
            }
#endif
        }
        vp.rb_n = 0;
        dpl_vehjob_jobs += vp_njob; dpl_vehjob_jobs_real += dpl_vehpar_jobs_real + dpl_vehpar_djobs_real - r0;
        ++dpl_vehjob_frames;
    }
    vp_pa_on = 0; vp_pw_on = 0; vp_sb_on = 0;
#if defined(XH_HARNESS)
    if (getenv("XH_VJ_JHASH")) {                   /* (tests: the arena at the join's end - the span included - and the counters) */
        const uint32_t base = vp_r32(0x003E5080u), capn = vp_r32(VJ_PA_CAP), cap = capn > dpl_arena_span[0] ? capn : dpl_arena_span[0];
        uint32_t h = 2166136261u;
        for (uint32_t a = 0; a + 4u <= cap; a += 4u) { h ^= vp_r32(base + a); h *= 16777619u; }
        printf("  [vj join hash] %u: arena %X..+%X hash %08X used %X serial %X | place on worker %d: words %u serials %u undone %u full %u, hits %u misses %u\n",
               dpl_vehjob_frames, base, cap, h, vp_r32(VJ_PA_USED), vp_r32(VJ_REC_SERIAL), dpl_vehjob_placeworker, dpl_vehjob_pw_jobs,
               dpl_vehjob_pw_ser, dpl_vehjob_pw_undone, dpl_vehjob_pw_full, dpl_radd_part_pw_hits, dpl_radd_part_pw_misses);
    }
#endif
    vj_pa_lastend = vp_r32(VJ_PA_USED);            /* (PLACE AHEAD's guard: the arena's use at every join, the span or not -
                                                    * the fixtures' frames add 5-7 KB after it) */
    if (vj.paR) {                                  /* (PLACE AHEAD: the span's use for the next reservation) */
        const uint32_t used = vp_pa_cur - vp_pa_lo, base = vp_r32(0x003E5080u);
        const int over = dpl_radd_part_ahead_full != vj.paf0;
        if (!given) vj_pa_last = over ? 2u * vj.paR : used;    /* (a job did not fit: 2.5 times the span next frame) */
        ++dpl_vehjob_pa_frames; dpl_vehjob_pa_res = vj.paR; dpl_vehjob_pa_used = used;
        if (vp_r32(VJ_PA_FULL) & 0xFFu) ++dpl_vehjob_pa_full;   /* (the arena full by the join with the span off it) */
        if (!VJ_GIVEN(75)) {                       /* (given up: no record names the span, its parts may write there - the rebase stays out) */
            dpl_arena_span[1] = base + vp_pa_lo; dpl_arena_span[2] = base + vp_pa_cur;   /* (the draw-pass offload rebases it) */
        }
#if defined(XH_HARNESS)
        if (getenv("XH_VJ_PA"))                    /* (tests: the span and its use) */
            printf("  [vj place ahead] span %X + %X, used %X%s, jobs ahead %u, voided %u (all frames), arena %X of %X (of %X) at the join%c",
                   vj.pa0, vj.paR, used, over ? " (a job did not fit)" : "", dpl_vehjob_pa_jobs, dpl_vehjob_pa_void, vj_pa_lastend,
                   vp_r32(VJ_PA_CAP), vj_pa_cap0, 10);
#endif
        vj.paR = 0;
    }
    if (vj.serR) {                                 /* (SERIAL ORDER: the counter back past both ranges) */
        const uint32_t used = vp_r32(VJ_REC_SERIAL) - vj.ser0, end = vj.ser0 + used;
        dpl_vehjob_ser_last = used;
        if (used > vj.serR) { ++dpl_vehjob_ser_over; if (vj_ser_res < 0x10000u) vj_ser_res *= 2u; }
#if defined(XH_HARNESS)
        if (getenv("XH_VJ_SER"))                   /* (tests: the vehicles' range and the window's first serial) */
            printf("  [vj serial] vehicles %u..%u (%u) of the reservation %u; the window's records from %u (the counter after it %u)%s%c",
                   vj.ser0, vj.ser0 + used, used, vj.serR, vj.ser0 + vj.serR, ser_save, used > vj.serR ? " OVERFLOW" : "", 10);
#endif
        vp_w32(VJ_REC_SERIAL, end > ser_save ? end : ser_save);
        vj.serR = 0;
    }
    if (!given) {
        vp_njob = vp_nflush = vp_ndraw = 0;
        memset(vp_slot_job, 0, sizeof vp_slot_job);
    }
    if (!VJ_MUT(2) && !vj.walking) for (unsigned j = 0; j < vj.n; ++j) vp_w32(vj.car[j] + 0x21Cu, vj.ctx0);
    if (vl.occ) {                                  /* (LATE JOIN: the view pointer's clear, deferred from the end of slot 3) */
        const xctx s_ = *c;
        c->r[1] = vl.occ_obj;
        X_PUSH32(0u); X_PUSH32(0x001E1140u);
        xv_call(c, vp_r32(vp_r32(vl.occ_obj) + 0xB4u));
        *c = s_;
        vl.occ = 0;
    }
    for (unsigned j = 0; j < vj.n; ++j) {          /* (SPLIT WALKS: next frame's weights) */
        const vp_car_t *const K = &vp_car[j];
        vj_wlast[j].car = vj.car[j]; vj_wlast[j].w = 8u + 4u * (K->q1 - K->q0) + (K->a1 - K->a0);
    }
    vj_wlast_n = vj.n;
    dpl_vehjob_cars += vj.n;
    VJ_CYC1(tw_, 5);
    if (vj_t_end) {                                /* (the job ran: the frame's timing) */
        dpl_vehjob_us[0] += vj_t_start - vj_t_fork; dpl_vehjob_us[1] += vj_t_end - vj_t_start;
        dpl_vehjob_us[2] += tj0_ - vj_t_fork; dpl_vehjob_us[3] += tj1_ - tj0_; dpl_vehjob_us[4] += vj_now() - tj1_;
        ++dpl_vehjob_us[5]; ++dpl_vehjob_us2[9];
    }
#if defined(XH_HARNESS)
    if (dpl_vehjob_joinhook) dpl_vehjob_joinhook(c);   /* (tests: t_lod_vehlate.inc's XH_VJ_ARFLIP=4, core 0's lock released after the join) */
#endif
}

/* (P2 11-17) 2B BY CLASS's line for the port's 5 s log (above vp_job_run): with VEHICLE JOB TIMING only (0 otherwise, nothing printed),
 * the counters since the last call as ms a frame (jobs a frame) per part that ran, over the frames timed since (dpl_vehjob_us2[9]).
 * Called by one thread (the port's menu); the parts' rows are read while a part may add (a job short at worst). Returns the length. */
int dpl_vehjob_classes_fmt(char *out, unsigned cap)
{
    static uint64_t us0[VP_PARTS + 1u][6], f0;
    static uint32_t n0[VP_PARTS + 1u][6];
    if (!out || cap < 64u) return 0;
    const uint64_t f = dpl_vehjob_us2[9], df = f - f0;
    uint64_t du[VP_PARTS + 1u][6]; uint32_t dn[VP_PARTS + 1u][6];
    for (unsigned p = 0; p <= VP_PARTS; ++p)
        for (unsigned k = 0; k < 6u; ++k) {
            const uint64_t u = __atomic_load_n(&dpl_vehjob_cls_us[p][k], __ATOMIC_RELAXED);
            const uint32_t n = __atomic_load_n(&dpl_vehjob_cls_n[p][k], __ATOMIC_RELAXED);
            du[p][k] = u - us0[p][k]; dn[p][k] = n - n0[p][k]; us0[p][k] = u; n0[p][k] = n;
        }
    f0 = f;
    if (!dpl_vehjob_tsplit || !df) return 0;
    const double fr = (double)df;
    int len = snprintf(out, cap, "[veh job] 2b by class, ms a frame (jobs a frame; VEHICLE JOB TIMING):");
    for (unsigned p = 0; p <= VP_PARTS && len > 0 && (unsigned)len < cap; ++p) {
        if (!dn[p][0]) continue;                   /* (a part that ran 2b notes its set-up once a run) */
        len += snprintf(out + len, cap - (unsigned)len, " | part %u: set-up %.2f, flushes %.2f (%.1f), draws %.2f (%.1f), culled %.2f (%.1f), "
                        "real %.2f (%.1f), place on worker %.2f", p, du[p][0] / 1e3 / fr, du[p][1] / 1e3 / fr, dn[p][1] / fr,
                        du[p][2] / 1e3 / fr, dn[p][2] / fr, du[p][3] / 1e3 / fr, dn[p][3] / fr, du[p][4] / 1e3 / fr, dn[p][4] / fr,
                        du[p][5] / 1e3 / fr);
    }
    if (len > 0 && (unsigned)len < cap) len += snprintf(out + len, cap - (unsigned)len, " (%u frames)", (unsigned)df);
    return len > 0 && (unsigned)len < cap ? len : (int)cap - 1;
}
/* (P2 2026-11-10) the refusal counters' line for the port's 5 s log (VEHICLE JOB REFUSAL COUNTERS, above vp_job_run): the jobs made real
 * by reason since the last call, then the top 8 flush-build sites by count since the last call, the parts merged. Called by one thread
 * (the port's menu); the tables are read while the parts may add to them (a count read one short at worst). Returns the length. */
int dpl_vehjob_refusals_fmt(char *out, unsigned cap)
{
    static uint32_t rf0[8], n0[8][VJ_RF_SITES], o0[8];
    typedef struct { uint32_t kind, line, a, r, d; } row_t;
    row_t row[8u * VJ_RF_SITES];
    unsigned nr = 0;
    uint32_t other = 0;
    if (!out || cap < 64u) return 0;
    for (unsigned p = 0; p < 8u; ++p) {
        const uint32_t o = __atomic_load_n(&vj_rf_other[p], __ATOMIC_RELAXED);
        other += o - o0[p]; o0[p] = o;
        for (unsigned i = 0; i < VJ_RF_SITES; ++i) {
            const uint32_t n = __atomic_load_n(&vj_rft[p][i].n, __ATOMIC_ACQUIRE);
            if (!n) break;
            const vj_rf_site *const s = &vj_rft[p][i];
            const uint32_t d = n - n0[p][i];
            n0[p][i] = n;
            if (!d) continue;
            unsigned j = 0;
            while (j < nr && !(row[j].kind == s->kind && row[j].line == s->line && row[j].a == s->a && row[j].r == s->r)) ++j;
            if (j == nr) { row[nr].kind = s->kind; row[nr].line = s->line; row[nr].a = s->a; row[nr].r = s->r; row[nr].d = 0; ++nr; }
            row[j].d += d;
        }
    }
    uint32_t d[8];
    for (unsigned k = 0; k < 8u; ++k) { const uint32_t v = __atomic_load_n(&dpl_vehjob_rf[k], __ATOMIC_RELAXED); d[k] = v - rf0[k]; rf0[k] = v; }
    int len = snprintf(out, cap, "[veh job] jobs made real in 5 s: flush of another view %u, budget %u, no arena %u, not tried %u, helper %u, "
                       "flush build refused %u, draw build refused %u; flush build sites:", d[0], d[1], d[2], d[3], d[4], d[5], d[6]);
    static const char *const kn[10] = { "flag", "store", "read", "copy", "abort", "arena", "comp", "cull log", "view", "cull" };
    for (unsigned t = 0; t < 8u && len > 0 && (unsigned)len < cap; ++t) {
        unsigned b = nr;
        for (unsigned j = 0; j < nr; ++j) if (row[j].d && (b == nr || row[j].d > row[b].d)) b = j;
        if (b == nr) break;
        const row_t *const q = &row[b];
        if (q->kind == 8u) len += snprintf(out + len, cap - (unsigned)len, " view +34h=%08X vtbl %08X x%u", q->a, q->r, q->d);
        else if (q->kind == 5u) len += snprintf(out + len, cap - (unsigned)len, " arena L%u (ready %u, full %u, %u KB under the cap) ret %08X x%u",
                                                q->line, q->a & 1u, (q->a >> 1) & 1u, q->a >> 4, q->r, q->d);
        else len += snprintf(out + len, cap - (unsigned)len, " %s L%u page %05X ret %08X x%u", q->kind < 10u ? kn[q->kind] : "?", q->line, q->a, q->r, q->d);
        row[b].d = 0;
    }
    if (len > 0 && (unsigned)len < cap && other) len += snprintf(out + len, cap - (unsigned)len, " (+%u at other sites)", other);
    if (len > 0 && (unsigned)len < cap && !nr) len += snprintf(out + len, cap - (unsigned)len, " none");
    return len < 0 ? 0 : (unsigned)len < cap ? len : (int)cap - 1;
}
