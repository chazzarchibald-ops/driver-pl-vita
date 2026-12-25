/* VEHICLE JOB SPAN BUILD (P2 2026-12-11; results/vehjob_span_1211/README.txt): src/dpl_radd_native_hle.c compiled once more, its part
 * mode writing the records where they stay - PLACE AHEAD's span of the real arena - instead of a private arena.
 *   - an allocation comes from the part's chunk of the span (RN_SPAN chunks off the parts' shared cursor), padded from its offset as
 *     0x24CF20 pads; it is logged (the join moves the arena's count by the same sizes);
 *   - a store goes to the part's own records or its stack, nowhere else: the check is the current chunk up to its last allocation
 *     (pp->base / cap, moved only by rn_sarena), then the earlier chunks, then the stack; anything else refuses the job (it runs for
 *     real), so a component copy that spills past its record's block is refused too;
 *   - pointers are final; the +48h count is the real word's; a serial word holds the part's own number until the fill (the last part, or
 *     the join) writes the real one through pp->sera[];
 *   - reads are not checked: the words are the real ones. Three kinds would still be wrong or run-dependent - a serial word before the
 *     fill, a byte of the record nothing has written, another part's record. No record does that; the harness's checked form
 *     (dpl_radd_span_chk: a state per byte, beside the memory) flags every such read and copy.
 * As src/dpl_radd_kpart_hle.c: only this file's part-mode functions are used; the serial path and the join's half are the base copy's. */
#define RN_K_COPY 1
#define RN_SPAN 1
#include <stdint.h>
#if defined(XH_HARNESS)
extern int dpl_radd_slip;
#define DPL_RADD_SLIP dpl_radd_slip
#endif
#if defined(RN_HAND)                                         /* (RC-29: src/dpl_radd_hand_hle.c includes this file) */
#define dpl_radd_part_pairs dpl_radd_part_pairs_h
#define dpl_radd_part_record dpl_radd_part_record_h
#define dpl_radd_part_lookup dpl_radd_part_lookup_h
#define dpl_radd_abort_text dpl_radd_abort_text_h
#else
#define dpl_radd_part_pairs dpl_radd_part_pairs_s
#define dpl_radd_part_record dpl_radd_part_record_s
#define dpl_radd_part_lookup dpl_radd_part_lookup_s
#define dpl_radd_abort_text dpl_radd_abort_text_s
#endif
#if defined(XH_HARNESS) && defined(XV_CHECK_GUEST_ADDRESS)   /* (the checked form; not in a -Bench build) */
#define RN_SCHK 1
#define RN_RCHK(x, a, n) do { if (dpl_radd_span_chk) rn_schk_read(x, a, n); } while (0)
#define RN_SKNOWN(x, a, n) (dpl_radd_span_chk ? (rn_schk_read(x, a, n), 1) : 1)
#else
#define RN_SCHK 0
#define RN_RCHK(x, a, n) ((void)(x), (void)(a), (void)(n))
#define RN_SKNOWN(x, a, n) ((void)(x), (void)(a), (void)(n), 1)
#endif
#define RN_WCHK rn_swchk
#define RN_COPYP rn_scopy
struct rn_t; struct xctx;
static inline uint32_t rn_swchk(struct rn_t *x, uint32_t a, uint32_t n);
static inline void rn_scopy(struct xctx *restrict c, struct rn_t *x, uint32_t dst, uint32_t src, uint32_t ndw);
#if RN_SCHK
static void rn_schk_read(const struct rn_t *x, uint32_t a, uint32_t n);
#endif
#if defined(RN_HAND)
#if defined(XH_HARNESS)
extern int dpl_radd_hand_slip;
#define RN_HSLIP(n) (dpl_radd_hand_slip == (n))
#else
#define RN_HSLIP(n) 0
#endif
static inline uint32_t rn_cmark(struct rn_t *x, uint32_t a, uint32_t n);
static inline int rn_comp(struct rn_t *x, uint32_t a, uint32_t n);
static inline void rn_ccp(struct xctx *restrict c, struct rn_t *x, uint32_t dst, uint32_t src, uint32_t ndw);
#if defined(__ARM_NEON)                                      /* four words moved / cleared as integers */
#include <arm_neon.h>
#define RN_M4(d, s) vst1q_u32((d), vld1q_u32(s))
#define RN_Z4(d) vst1q_u32((d), vdupq_n_u32(0u))
#else
#define RN_M4(d, s) do { const uint32_t *const s_ = (s); uint32_t *const d_ = (d); const uint32_t a0_ = s_[0], a1_ = s_[1], a2_ = s_[2], a3_ = s_[3]; d_[0] = a0_; d_[1] = a1_; d_[2] = a2_; d_[3] = a3_; } while (0)
#define RN_Z4(d) do { uint32_t *const d_ = (d); d_[0] = d_[1] = d_[2] = d_[3] = 0u; } while (0)
#endif
#if RN_SCHK
static void rn_hset(struct rn_t *x, uint32_t a, uint32_t n, uint8_t v);
static void rn_hcopy(struct rn_t *x, uint32_t dst, uint32_t src, uint32_t n);
#define RN_CSET(a, n, v) rn_hset(x, a, n, v)
#define RN_CCOPY(d, s, n) rn_hcopy(x, d, s, n)
#else
#define RN_CSET(a, n, v) ((void)0)
#define RN_CCOPY(d, s, n) ((void)0)
#endif
#endif
#pragma GCC diagnostic ignored "-Wunused-function"         /* (the serial path's half of the file) */
#include "dpl_radd_native_hle.c"

#if defined(RN_HAND)
extern uint32_t dpl_radd_span_chunk;
#else
uint32_t dpl_radd_span_chunk = 0x2000u;
#endif
extern uint32_t dpl_radd_part_ahead_full;
#if defined(XH_HARNESS)
#include <stdio.h>
#if !defined(RN_HAND)
uint32_t dpl_radd_span_gap, dpl_radd_span_jit, dpl_radd_span_junk, dpl_radd_span_chk, dpl_radd_span_slip;
uint32_t dpl_radd_span_bad[8], dpl_radd_span_nchk[4];      /* (the checked form: bad reads by kind; reads, stores, copies, jobs seen) */
#endif
/* mutants (XH_VJ_SPMUT): 1 no store check, 2 the serial list one word late, 3 an overflow not counted, 4 every fourth claim leaves the
 * cursor (a chunk taken twice), 5 the store check over the whole span, 6 the checked form's own test: a record reads its serial word,
 * 7 an allocation in 16 stores 40h bytes past its chunk's end - in the neighbour's records (must be refused), 8 that with mutant 5,
 * 9 that with mutant 1 */
#define RN_SSLIP(n) (dpl_radd_span_slip == (n))
extern int xh_par_job_mode; void xh_rt_hold(int where, unsigned part);   /* (tests/t_par.c, M4's rig: 9 before a chunk is claimed, 10 a record half built) */
#define RN_SHOLD(w) do { if (xh_par_job_mode == 2 && c->par > 1u) xh_rt_hold((w), c->par - 1u); } while (0)
#else
#define RN_SSLIP(n) 0
#define RN_SHOLD(w) ((void)0)
#endif
/* the bytes [a, a + n) are in one chunk of the part's, below what it has allocated */
static int rn_sown(const rn_part *pp, uint32_t a, uint32_t n)
{
    if (rn_in_n(pp, a, n)) return 1;
    for (uint32_t i = pp->nown; i-- > 0;) {
        const uint32_t o = a - pp->sbase - pp->own[i][0], z = pp->own[i][1] - pp->own[i][0];
        if (o < z && o + n - 1u < z) return 1;
    }
    return 0;
}
#if RN_SCHK
/* ---- the checked form: a state per byte of the span, beside it (by the offset from the arena's base): 0 never written in this
 * allocation, 1 known, 2 a serial word, 3 a copy of one, 4 the +48h count; a byte of no allocation of this part: foreign */
#define RN_SSH 0x1000000u
#if defined(RN_HAND)
extern uint8_t rn_ssh[RN_SSH];
#else
uint32_t dpl_radd_span_lo;                                 /* (the span's start, by the driver) */
uint8_t rn_ssh[RN_SSH];
#endif
static int rn_sspan(const rn_part *pp, uint32_t a) { const uint32_t o = a - pp->sbase; return o < RN_SSH && o < pp->ptop && dpl_radd_span_lo <= o; }
static void rn_sbad(const rn_t *x, unsigned k, uint32_t a, uint32_t n)
{
    static const char *const what[8] = { "a byte never written", "(a store outside the part's records)", "a serial word", "a copied serial word", "the +48h count", "another part's bytes", "a copied serial left in a record", "" };
    if (__atomic_add_fetch(&dpl_radd_span_bad[k], 1u, __ATOMIC_RELAXED) <= 6u)
        printf("  [fail] [span check] read of %s: %08X + %u (span offset %X, the part at %X of %X), ret %p\n", what[k], a, n, x ? a - x->pp->sbase : 0u, x ? x->pp->scur : 0u, x ? x->pp->ptop : 0u, __builtin_return_address(0));
    (void)x;
}
static void rn_schk_set(const rn_part *pp, uint32_t a, uint32_t n, uint8_t v)
{
    const uint32_t o = a - pp->sbase;
    if (rn_sown(pp, a, n) && o < RN_SSH) memset(rn_ssh + o, v, n);
}
static void rn_schk_read(const rn_t *x, uint32_t a, uint32_t n)
{
    const rn_part *const pp = x->pp;
    __atomic_add_fetch(&dpl_radd_span_nchk[0], 1u, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; ++i) {
        if (!rn_sspan(pp, a + i)) continue;
        if (!rn_sown(pp, a + i, 1u)) { rn_sbad(x, 5u, a + i, n); return; }
        const uint8_t t = rn_ssh[a + i - pp->sbase];
        if (t != 1u) { rn_sbad(x, t, a + i, n); return; }
    }
}
/* a copy: into a record the states go along (a serial's as a copied one); to the stack only known bytes */
static void rn_schk_copy(rn_t *x, uint32_t dst, uint32_t src, uint32_t n)
{
    const rn_part *const pp = x->pp;
    __atomic_add_fetch(&dpl_radd_span_nchk[2], 1u, __ATOMIC_RELAXED);
    if (!rn_sown(pp, dst, n)) { rn_schk_read(x, src, n); return; }
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t t = 1u;
        if (rn_sspan(pp, src + i)) { if (!rn_sown(pp, src + i, 1u)) { rn_sbad(x, 5u, src + i, n); return; } t = rn_ssh[src + i - pp->sbase]; if (t == 2u) t = 3u; if (t == 4u) t = 0u; }
        rn_ssh[dst + i - pp->sbase] = t;
    }
}
#if defined(RN_HAND)
static void rn_hset(rn_t *x, uint32_t a, uint32_t n, uint8_t v) { if (dpl_radd_span_chk) rn_schk_set(x->pp, a, n, v); }
static void rn_hcopy(rn_t *x, uint32_t dst, uint32_t src, uint32_t n) { if (dpl_radd_span_chk) rn_schk_copy(x, dst, src, n); }
#else
/* a job's end: no copy of a serial word left in its blocks; every listed serial word still one */
void dpl_radd_span_jobend(const rn_part *pp, const rn_pmark *from, const rn_pmark *to)
{
    if (!dpl_radd_span_chk || !pp->span) return;
    __atomic_add_fetch(&dpl_radd_span_nchk[3], 1u, __ATOMIC_RELAXED);
    for (uint32_t i = from->nop; i < to->nop; ++i) {
        if (pp->op[i].op != RN_OP_ALLOC) continue;
        for (uint32_t k = 0; k < pp->op[i].v; ++k) if (rn_ssh[pp->op[i].a + k - pp->sbase] == 3u) { rn_sbad(NULL, 6u, pp->op[i].a + k, 1u); break; }
    }
    for (uint32_t i = from->nserial; i < to->nserial; ++i)
        for (uint32_t k = 0; k < 4u; ++k) if (rn_ssh[pp->sera[i] + k - pp->sbase] != 2u) { rn_sbad(NULL, 7u, pp->sera[i], 4u); break; }
}
#endif
#elif defined(XH_HARNESS) && !defined(RN_HAND)
uint32_t dpl_radd_span_lo;
void dpl_radd_span_jobend(const rn_part *pp, const rn_pmark *from, const rn_pmark *to) { (void)pp; (void)from; (void)to; }
#endif
/* a store outside the current chunk's records: the part's earlier chunks, its stack, else refused */
static __attribute__((noinline)) uint32_t rn_swref(rn_t *x, uint32_t a, uint32_t n)
{
    rn_part *const pp = x->pp;
    if (rn_on_stack(pp, a, n) || rn_sown(pp, a, n)) return a;
    if (RN_SSLIP(1) || RN_SSLIP(9) || ((RN_SSLIP(5) || RN_SSLIP(8)) && a - pp->sbase < pp->ptop)) return a;
    RN_WHY(1u, a, n); RN_FLAG(); ++pp->refused;
    return pp->sink;
}
#if defined(RN_HAND)
static inline uint32_t rn_swchk0(rn_t *x, uint32_t a, uint32_t n) { return __builtin_expect(rn_in_n(x->pp, a, n), 1) ? a : rn_swref(x, a, n); }
#endif
static inline uint32_t rn_swchk(rn_t *x, uint32_t a, uint32_t n)
{
    if (__builtin_expect(!rn_in_n(x->pp, a, n), 0)) { a = rn_swref(x, a, n); }
#if RN_SCHK
    if (dpl_radd_span_chk) { __atomic_add_fetch(&dpl_radd_span_nchk[1], 1u, __ATOMIC_RELAXED); rn_schk_set(x->pp, a, n, 1u); }
#endif
    return a;
}
#if defined(RN_HAND)
/* (RC-29) one component of a record, or a refusal: the bytes in the part's own records below its last allocation - so past the end of the block being built is refused */
static inline int rn_comp(rn_t *x, uint32_t a, uint32_t n)
{
    if (RN_HSLIP(2)) return 1;
    return rn_swchk0(x, a, n) == a;
}
/* a store inside what rn_comp or the allocation covered; the checked form still tests it */
static inline uint32_t rn_cmark(rn_t *x, uint32_t a, uint32_t n)
{
#if RN_SCHK
    if (dpl_radd_span_chk) {
        __atomic_add_fetch(&dpl_radd_span_nchk[1], 1u, __ATOMIC_RELAXED);
        if (!rn_sown(x->pp, a, n)) rn_sbad(x, 1u, a, n);
        rn_schk_set(x->pp, a, n, 1u);
    }
#endif
    (void)x; (void)n;
    return a;
}
/* both ends inside one page each: page to page (a record's source is never in the bytes written) */
static inline __attribute__((always_inline)) void rn_move(xctx *restrict c, uint32_t dst, uint32_t src, uint32_t ndw)
{
    DPL_LOCAL_BASES(c);
    uint32_t *d = (uint32_t *)X_GW(dst); const uint32_t *s = (const uint32_t *)X_G(src);
    for (; ndw >= 4u; ndw -= 4u, d += 4, s += 4) RN_M4(d, s);
    for (; ndw; --ndw) *d++ = *s++;
}
static inline __attribute__((always_inline)) void rn_ccp(xctx *restrict c, rn_t *x, uint32_t dst, uint32_t src, uint32_t ndw)
{
    if ((dst & 0xFFFu) + 4u * ndw > 0x1000u || (src & 0xFFFu) + 4u * ndw > 0x1000u) { rn_copy(c, x, dst, src, ndw); return; }
#if RN_SCHK
    if (dpl_radd_span_chk) { if (!rn_sown(x->pp, dst, 4u * ndw)) rn_sbad(x, 1u, dst, 4u * ndw); rn_schk_copy(x, dst, src, 4u * ndw); }
#endif
    (void)x;
    rn_move(c, dst, src, ndw);
}
#endif
static inline void rn_scopy(xctx *restrict c, rn_t *x, uint32_t dst, uint32_t src, uint32_t ndw)
{
    (void)c;
    if (!ndw) return;
    if (!rn_in_n(x->pp, dst, 4u * ndw) && rn_swref(x, dst, 4u * ndw) != dst) return;
#if RN_SCHK
    if (dpl_radd_span_chk) rn_schk_copy(x, dst, src, 4u * ndw);
#endif
#if defined(RN_HAND)
    if ((dst & 0xFFFu) + 4u * ndw <= 0x1000u && (src & 0xFFFu) + 4u * ndw <= 0x1000u) {   /* (page to page; the two never overlap: a record's source is not in it) */
        rn_move(c, dst, src, ndw);
        return;
    }
#endif
    uint32_t buf[0x40];                                     /* (as the serial path's rn_copy) */
    while (ndw) {
        const uint32_t n = ndw > 0x40u ? 0x40u : ndw;
        x_guest_read(buf, src, 4u * n); x_guest_write(dst, buf, 4u * n);
        src += 4u * n; dst += 4u * n; ndw -= n;
    }
}
/* the next chunk: `need` bytes at least. 0: the span is full (the next frame's is bigger: dpl_radd_part_ahead_full) */
static __attribute__((noinline)) int rn_snext(rn_part *pp, uint32_t need)
{
    uint32_t u0 = __atomic_load_n(pp->pcur, __ATOMIC_ACQUIRE), u1, gap = 0;
#if defined(XH_HARNESS)
    static uint32_t nclaim;
    gap = dpl_radd_span_gap;
    if (dpl_radd_span_jit) {                                /* (tests: the claims in other orders) */
        uint32_t r = (__atomic_add_fetch(&nclaim, 1u, __ATOMIC_RELAXED) * 0x9E3779B1u) ^ (uint32_t)(uintptr_t)pp;
        r ^= r >> 15; r *= 0x85EBCA6Bu; r ^= r >> 13;
        for (volatile uint32_t k = r % (dpl_radd_span_jit * 64u); k; --k) { }
    }
#endif
    do {
        const uint32_t left = u0 < pp->ptop ? pp->ptop - u0 : 0u, ck = need > dpl_radd_span_chunk ? need : dpl_radd_span_chunk;
        if (need > left || (u0 != pp->send && pp->cap && pp->nown == RN_SPAN_OWN)) {
            if (!RN_SSLIP(3)) __atomic_add_fetch(&dpl_radd_part_ahead_full, 1u, __ATOMIC_RELAXED);
            return 0;
        }
        u1 = u0 + (ck > left ? left : ck);
#if defined(XH_HARNESS)
        if (gap > pp->ptop - u1) gap = pp->ptop - u1;
        if (RN_SSLIP(4) && !(__atomic_add_fetch(&nclaim, 1u, __ATOMIC_RELAXED) & 3u)) break;
#endif
    } while (!__atomic_compare_exchange_n(pp->pcur, &u0, u1 + gap, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (u0 != pp->send || !pp->cap) {                       /* (not the one after its own: the filled part kept for the store check) */
        if (pp->cap) { pp->own[pp->nown][0] = pp->base - pp->sbase; pp->own[pp->nown][1] = pp->scur; ++pp->nown; }
        pp->base = pp->sbase + u0; pp->cap = 0; pp->scur = u0;
    }
    pp->send = u1;
    return 1;
}
static uint32_t rn_sarena(xctx *restrict c, rn_t *x, uint32_t size, uint32_t align)
{
    (void)c;
    rn_part *const pp = x->pp;
    uint32_t pd = align > 1u ? align - pp->scur % align : 0u;
    RN_SHOLD(10);
    if (__builtin_expect((uint64_t)pp->scur + pd + size > pp->send, 0)) {
        RN_SHOLD(9);
        if (size > 0x1000000u || align > 0x10000u || !rn_snext(pp, size + align)) { RN_ABORT(); return 0; }
        pd = align > 1u ? align - pp->scur % align : 0u;
    }
#if defined(XH_HARNESS)
    if (RN_SSLIP(7) || RN_SSLIP(8) || RN_SSLIP(9)) {
        static uint32_t nsp; uint32_t v[16]; memset(v, 0xDE, sizeof v);
        if (pp->cap && !(__atomic_add_fetch(&nsp, 1u, __ATOMIC_RELAXED) & 15u)) { x_guest_write(rn_swchk(x, pp->sbase + pp->send, 0x40u), v, 0x40u); if (x->abort) return 0; }
    }
#endif
    const uint32_t a = pp->sbase + pp->scur + pd;
    rn_op(x, RN_OP_ALLOC, a, size, align, 0);
    pp->scur += pd + size; pp->used += pd + size;
    pp->cap = pp->sbase + pp->scur - pp->base;
#if RN_SCHK
    if (dpl_radd_span_chk) rn_schk_set(pp, a, size, 0u);
#endif
    return a;
}
static void rn_sinc(xctx *restrict c, rn_t *x, uint32_t a)
{
    DPL_LOCAL_BASES(c);
    X_W32(rn_swchk(x, a, 4u)) = X_M32(a) + 1u;
#if RN_SCHK
    if (dpl_radd_span_chk) rn_schk_set(x->pp, a, 4u, 4u);
#endif
}
/* the word just stored at a holds the part's serial number nserial - 1 */
static void rn_sser(rn_t *x, uint32_t a)
{
    rn_part *const pp = x->pp;
    const uint32_t i = pp->nserial - 1u;
    if (i >= RN_SPAN_SER) { RN_FLAG(); return; }
    pp->sera[i] = RN_SSLIP(2) ? a + 4u : a;
#if defined(XH_HARNESS)
    if (dpl_radd_span_junk && !x->abort) { const uint32_t v = dpl_radd_span_junk ^ a * 0x85EBCA6Bu; x_guest_write(a, &v, 4); }   /* (tests: no number of the part's) */
#endif
#if RN_SCHK
    if (dpl_radd_span_chk) { rn_schk_set(pp, a, 4u, 2u); if (RN_SSLIP(6)) rn_schk_read(x, a, 4u); }
#endif
}
