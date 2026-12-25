/* dpl_radd_part.h (recchain, 2026-10-23): the native record builder's part mode (src/dpl_radd_native_hle.c) for the
 * vehicle loop's stage 2 (results/vehloop_stage2_design.txt). A part builds a job's records into a private arena -
 * guest memory only it uses (the bottom of its stack) - and the caller places them later, in job order, on the real
 * arena (dpl_radd_part_place), as the serial record adds would have left it.
 *   - every byte of the private arena has a state: never written, plain, part of a pointer into the private arena
 *     (rebased), of a record serial (numbered from the part's first, renumbered), of the +48h count (0x24D13E counts
 *     into what the arena held: replayed), or copied from such a word (replayed from the real arena);
 *   - the operations whose result depends on the real arena or on order are logged in order: the allocations (size,
 *     alignment: 0x24CF20 pads by align - used % align, so the real addresses follow from the real offset), the +48h
 *     increments, the copies of words the part does not know, the queue appends (0x24A854), the set-only flags
 *     (R0+9E4h, [R0], the view's +8), the lookup tally;
 *   - what the part cannot place - a read of a word it does not know (stale arena contents, a serial, a count), a store
 *     outside the private arena and its stack, the native's own aborts (an unsupported path, a full list) - aborts the
 *     job: the caller runs it for real at its place.
 * Nothing else a record writes is shared (hand-off 20, results/recchain7_rwsets.txt). */
#pragma once
#include <stdint.h>

#define RN_PART_ARENA 0x34000u                 /* private arena bytes a part at most (the fixtures: ~32 KB a flush job, ~0.3 KB
                                                * a draw's record; a frame ~200 KB, on ONE part with F1's PARTS 1); full: the
                                                * job for real. (recchain 2026-10-29: was 0x20000, so with one part a frame's
                                                * last 1-2 flushes did not fit and ran for real at F1's join. 208 KB still fits
                                                * a 256 KB part stack: the cap is also the stack room, dpl_vehloop_par_hle.c) */
#define RN_PART_NOP 12288u                     /* logged operations a part (~800 a flush job, ~15 a draw's record; was 6144) */
#define RN_PART_NBLK 4096u                     /* allocations a job (the placement's table) */
#define RN_SPAN_OWN 128u                        /* (SPAN BUILD: a part's chunks a frame; the fixtures at most 14) */
#define RN_SPAN_SER 4096u                      /* (its serials a frame; the fixtures at most 513) */
enum { RN_PS_UNDEF = 0, RN_PS_PLAIN, RN_PS_PTR, RN_PS_PTRC, RN_PS_SER, RN_PS_SERC, RN_PS_INC, RN_PS_REAL };   /* (..C: a word's bytes 1-3) */
enum { RN_OP_ALLOC = 1, RN_OP_INC, RN_OP_CPYR, RN_OP_QAPP, RN_OP_QKHI, RN_OP_FLAG8, RN_OP_FLAG32, RN_OP_TALLY };
/* ALLOC a = private block, v = size, w = alignment; INC a; CPYR a = dst, v = the value the part copied, w = src,
 * x = the bytes taken from the real arena (mask); QAPP a = submit, v = record, w = key low, then QKHI a = the queue,
 * v = key high; FLAG8 / FLAG32 a, v; TALLY a = container, v = outcome */
typedef struct { uint32_t op, a, v, w, x; } rn_pop;
typedef struct rn_part {
    uint32_t base, cap, used, nserial;         /* the private arena (guest), its bytes used; serials so far */
    uint32_t slo, shi;                         /* the part's stack: frames the native writes there are its own */
    uint32_t sink;                             /* a guest word on that stack: where a refused store goes */
    uint32_t nop;
    uint32_t refused;                          /* (stores refused, reads refused: counters) */
    uint8_t st[RN_PART_ARENA];                 /* per byte: RN_PS_* */
    rn_pop op[RN_PART_NOP];
    /* (P2 2026-12-11, VEHICLE JOB SPAN BUILD; src/dpl_radd_span_hle.c) span 1: this run's records are built where they stay, in PLACE
     * AHEAD's span of the real arena. Offsets from the arena's base sbase: the current chunk is [base - sbase, send), filled to scur;
     * base / cap = its filled part (the store check); own[]: the part's earlier chunks, each as far as it was filled. */
    uint32_t span, sbase, scur, send, ptop, *pcur;
    uint32_t nown, own[RN_SPAN_OWN][2];
    uint32_t sera[RN_SPAN_SER];                /* serial i of this run: its word's address (the fill's list) */
} rn_part;
/* where a job's log starts / ends (the caller keeps them per job) */
typedef struct { uint32_t used, nop, nserial; } rn_pmark;
static inline rn_pmark rn_part_mark(const rn_part *pp) { rn_pmark m = { pp->used, pp->nop, pp->nserial }; return m; }
/* a job aborted: its log and arena dropped */
static inline void rn_part_drop(rn_part *pp, const rn_pmark *m)
{
    if (!pp->span) for (uint32_t i = m->used; i < pp->used; ++i) pp->st[i] = RN_PS_UNDEF;   /* (SPAN BUILD: its bytes stay, unnamed) */
    pp->used = m->used; pp->nop = m->nop; pp->nserial = m->nserial;
}

struct xctx;
/* 0x260060's records for the listed pairs [first, end) (8 bytes each: instance, model) on ctx (view+18h) in part mode,
 * E the esp 0x260060 is entered with: 1 done, 0 abort (the job runs for real) */
int dpl_radd_part_pairs(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t first, uint32_t end, rn_part *pp);
/* 0x25F630(P, model, flag) on ctx in part mode, E its entry esp: 1 done, 0 abort */
int dpl_radd_part_record(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t P, uint32_t model, uint32_t flag, rn_part *pp);
/* 0x24F7B0(handle, 0) as the native's lookup, the tally logged */
uint32_t dpl_radd_part_lookup(struct xctx *c, uint32_t handle, rn_part *pp);
/* the job's records into the real arena / serial / queue, as the serial adds would leave them: 1 placed, 0 they do not
 * fit or a word cannot be placed (nothing written: the caller runs the job for real) */
int dpl_radd_part_place(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to);
/* (P2 2026-10-29) the placement staged: the part checks and plans a job's placement from its own data right after the
 * build (dpl_radd_part_prep: 1 staged as blocks [*b0, *b1) of pr, 0 the placement would refuse it - the job for real -,
 * 2 pr full: nothing staged), the join allocates, runs the ordered operations and writes (dpl_radd_part_place_prep: 1
 * placed, 0 they do not fit). dpl_radd_part_place = the two in a row. One rn_prep per part (reset: nb = nsp = 0). */
#define RN_PREP_NBLK RN_PART_NBLK
#define RN_PREP_NSP (RN_PART_ARENA / 4u)
typedef struct { uint32_t priv, size, align, sp0, nsp, keep, real; } rn_pblk;   /* (real: PLACE AHEAD's address) */
typedef struct { uint32_t nb, nsp; rn_pblk blk[RN_PREP_NBLK]; uint16_t sp[RN_PREP_NSP]; uint8_t buf[0x4000]; } rn_prep;
int dpl_radd_part_prep(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to, rn_prep *pr, uint32_t *b0,
                       uint32_t *b1);
int dpl_radd_part_place_prep(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to, const rn_prep *pr,
                             uint32_t b0, uint32_t b1);
/* (recchain 2026-10-29, F1's split flushes) would staged blocks [b0, b1) of pr fit the real arena from *used (the real
 * arena's used bytes; from_real: start from the real arena's own count instead)? 1: yes, *used past them (what dpl_radd_part_place_prep would leave);
 * 0: no. Writes nothing: the join checks both halves of a split flush before it places either. */
int dpl_radd_part_fit_prep(struct xctx *c, const rn_prep *pr, uint32_t b0, uint32_t b1, uint32_t *used, int from_real);
/* (P2 2026-10-30, PLACE AHEAD) the byte half of the placement on the part, into a span of the real arena core 0 took
 * off its capacity at the fork: staged blocks [b0, b1) of pr allocated from the span's cursor *off (shared by the
 * parts: atomic) as 0x24CF20 would (its padding from the offset), within end; their addresses into pr->blk[].real;
 * each block's plain and pointer bytes written there, the pointers rebased - not the bytes the real arena keeps (never
 * written, counts, copies: step B's) nor the serial words (the join's). 1 placed ahead, 0 they do not fit (nothing
 * written). Reads no arena state but its base. */
int dpl_radd_part_preplace(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to, rn_prep *pr,
                           uint32_t b0, uint32_t b1, uint32_t *off, uint32_t end);
/* the join's half of a job placed ahead: the arena's count moved as dpl_radd_part_place_prep's allocation would move
 * it (0: they do not fit - nothing written, the job for real, as there), the ordered operations against the blocks'
 * addresses, the serial words from the counter, the counter past them: 1 */
int dpl_radd_part_place_ahead(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to,
                              const rn_prep *pr, uint32_t b0, uint32_t b1);
/* (P2 2026-11-11, A8 PLACE ON WORKER) more of a job placed ahead on the part, exact:
 *   - dpl_radd_part_ahead_words: step B's word operations (INC / CPYR, in order) and the plain bytes of the words they rewrote,
 *     into the span. Their words are the job's own (prep keeps INC / CPYR inside its blocks; preplace refuses a word with a pointer
 *     or serial byte) and nothing but the job writes the span, so the part's result is the join's. Called once the part's last
 *     build is done (its private bytes final, as the join reads them). slip: tests only (1 no CPYR, 2 no plain bytes).
 *   - dpl_radd_part_ahead_serials: the serial words from a predicted counter `serial` (the join compares).
 *   Each word either writes first goes into lg with its old value (0: lg full, nothing written), so the join can put the span back
 *   (dpl_radd_part_ahead_undo [e0, e1), newest first) when the job is not placed ahead after all.
 * dpl_radd_part_place_ahead_pw: the join's half then - pw bit 0 the words done (step B skips INC / CPYR, no plain bytes), bit 1
 * the serials written from `pred`: the counter equal, the serial pass skipped (dpl_radd_part_pw_hits), else it runs as before
 * (dpl_radd_part_pw_misses); bit 2 (tests only) a miss trusted. place_ahead = place_ahead_pw(pw 0). */
typedef struct { uint32_t a, v; } rn_pwent;
#define RN_PW_LOG 8192u                        /* (words a part a frame: the fixtures ~1-2 K) */
typedef struct { uint32_t n; rn_pwent e[RN_PW_LOG]; } rn_pwlog;
int dpl_radd_part_ahead_words(const rn_part *pp, const rn_pmark *from, const rn_pmark *to, const rn_prep *pr, uint32_t b0, uint32_t b1,
                              rn_pwlog *lg, unsigned slip);
int dpl_radd_part_ahead_serials(const rn_part *pp, const rn_pmark *from, const rn_prep *pr, uint32_t b0, uint32_t b1, uint32_t serial,
                                rn_pwlog *lg);
void dpl_radd_part_ahead_undo(const rn_pwlog *lg, uint32_t e0, uint32_t e1);
int dpl_radd_part_place_ahead_pw(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to, const rn_prep *pr,
                                 uint32_t b0, uint32_t b1, unsigned pw, uint32_t pred);
extern uint32_t dpl_radd_part_pw_hits, dpl_radd_part_pw_misses;
extern uint32_t dpl_radd_part_jobs, dpl_radd_part_unplaced;
/* the ring flush 0x250F80 as a job (src/dpl_cull_hle.c): the cull on the instances' copy, then the records; the pairs
 * listed, -1: abort */
int dpl_cull_part_flush(struct xctx *c, uint32_t view, uint32_t arr, uint32_t n, uint32_t E, rn_part *pp);
/* the direct draw 0x251A20 as a job: the lookup, DplCull unless flag 100h, 0x25F630(inst, model, 0); 1 a record, 0 none,
 * 2 visible, the record for real (*model), -1 abort */
int dpl_cull_part_draw(struct xctx *c, uint32_t view, uint32_t inst, uint32_t E, rn_part *pp, uint32_t *model);
/* (recchain 11-26, B4 K1-K3) PART CHECKS FAST: src/dpl_radd_kpart_hle.c compiles src/dpl_radd_native_hle.c a second time with
 * RN_K_COPY (its part-mode functions; the entries as *_k; the checks rn_rchk / rn_wchk / rn_copy_part as K's fast forms). In the
 * base copy RN_KEXT / RN_KINIT leave the definitions as they were; in the K copy they declare them. dpl_radd_partk (exported,
 * default 0, menu "partk") picks the copy once a job at the three entries. */
#if defined(RN_K_COPY)
#define RN_KEXT extern
#define RN_KINIT(...)
#else
#define RN_KEXT
#define RN_KINIT(...) __VA_ARGS__
#endif
#ifndef RN_RCHK
#define RN_RCHK rn_rchk
#define RN_WCHK rn_wchk
#define RN_COPYP rn_copy_part
#endif
extern int dpl_radd_partk;
int dpl_radd_part_pairs_k(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t first, uint32_t end, rn_part *pp);
int dpl_radd_part_record_k(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t P, uint32_t model, uint32_t flag, rn_part *pp);
uint32_t dpl_radd_part_lookup_k(struct xctx *c, uint32_t handle, rn_part *pp);
/* (P2 2026-12-11) VEHICLE JOB SPAN BUILD: src/dpl_radd_native_hle.c compiled once more by src/dpl_radd_span_hle.c (RN_K_COPY + RN_SPAN).
 * The three entries go there when pp->span is set (the vehicle job's driver, once a run). dpl_radd_part_fit_span / _place_span: the
 * join's half for a job built in the span (the base copy): the arena's count moved as 0x24CF20 would move it, the ordered operations,
 * the serial words unless the part wrote them from the right number (pw bit 1, pred). 1, or 0: it does not fit, nothing written. */
extern uint32_t dpl_radd_span_chunk;           /* bytes a part takes off the span's cursor at a time */
int dpl_radd_part_pairs_s(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t first, uint32_t end, rn_part *pp);
int dpl_radd_part_record_s(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t P, uint32_t model, uint32_t flag, rn_part *pp);
uint32_t dpl_radd_part_lookup_s(struct xctx *c, uint32_t handle, rn_part *pp);
/* (recchain RC-29, 2026-12-23) VEHICLE JOB BY HAND: src/dpl_radd_hand_hle.c compiles the span build once more with RN_HAND: the allocation, the clone and the
 * light set's first values through the record's own host pointer, one store check a component (RN_COMP) in place of one a store in the functions
 * written by hand (RN_C*; every other store keeps its check). The three entries go there when dpl_vehjob_hand is set. */
extern int dpl_vehjob_hand;
int dpl_radd_part_pairs_h(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t first, uint32_t end, rn_part *pp);
int dpl_radd_part_record_h(struct xctx *c, uint32_t E, uint32_t ctx, uint32_t P, uint32_t model, uint32_t flag, rn_part *pp);
uint32_t dpl_radd_part_lookup_h(struct xctx *c, uint32_t handle, rn_part *pp);
int dpl_radd_part_fit_span(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to, uint32_t *used, int from_real);
int dpl_radd_part_place_span(struct xctx *c, const rn_part *pp, const rn_pmark *from, const rn_pmark *to, unsigned pw, uint32_t pred);
#if defined(XH_HARNESS)
extern uint32_t dpl_radd_span_gap, dpl_radd_span_jit, dpl_radd_span_junk, dpl_radd_span_chk, dpl_radd_span_slip, dpl_radd_span_bad[8], dpl_radd_span_nchk[4], dpl_radd_span_lo;
void dpl_radd_span_jobend(const rn_part *pp, const rn_pmark *from, const rn_pmark *to);
#endif
