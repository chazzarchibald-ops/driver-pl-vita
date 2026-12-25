/* dpl_lod_sortn_hle.c - the draw-list sort 0x256345 on packed integer keys (recchain, 2026-10-22; STAGED for the lod
 * area): the row DplDrawSortN at 0x256345 in place of DplDrawSort; the typed sort (src/dpl_lod_sort_hle.c) stays its
 * fallback and the sort's own recursion.
 * 0x256345 is MSVC (Dinkumware) std::sort's _Sort over the 16-byte draw entries with the comparator DplDrawEntryLess
 * 0x255D3C (src/dpl_sort_hle.c). Where that predicate is a strict weak order an integer key reproduces it:
 *   K = (g, d, k, id), compared in that order, where g = key_hi >> 21 (the pass and the bits above it);
 *       a depth-sorted pass (0x0A 0x0C 0x15 0x19-0x1B 0x23 0x24 0x28): d = the view depth ([material+0x58]+0x54),
 *         far first, as an order-preserving integer (-0 as +0), k = the 64-bit key, id = the material's id (+0xC);
 *       pass 0x16: d = 0, k = 0, id;      any other pass: d = 0, k = the 64-bit key, id.
 * so that K(a) < K(b) exactly when DplDrawEntryLess(a, b) - given, per sort, O(n) (else the typed sort runs):
 *   no entry of a depth-sorted pass has a kind-0x2A material (+8) (those compare by key only: a cycle is possible),
 *   no depth there is NaN (incomparable with its whole pass), and every pass has one value of key bits 28-31 (bits
 *   above the pass could split a pass around another one).
 * KIND 0x2A IN A DEPTH PASS (RC-20, 12-19; night lists have a few in pass 0x24): with dpl_sort_native_2a such an entry is taken.
 * Its d is SN_D_2A, a value no depth gives (only a NaN would); against another d of its pass the 64-bit key alone decides, and
 * two of them compare by key only (id 0: a tie is "not less"), as DplDrawEntryLess has it. The predicate is then no strict weak
 * order any more, so "some sorted order" would not do: the result is the original's because every comparison is made in the
 * original's sequence with the original's answer (gate: against the lift, on lists with such cycles).
 * STEPS OUTSIDE THE LIST (BA316 b): of the loops below only the insertion sort's scan has no bound of its own. It ends at the first
 * entry for any predicate that gives one answer per pair, because less(next, first) was asked just before and was false. It is
 * checked all the same: a step past the first entry sets sn_out, and the sort is refused with nothing written (the work is on
 * host copies), so the typed sort runs. The partition and the heaps compare their indices with the list's ends at every step.
 * The algorithm below is the 14 functions at 0x255C77..0x2563E6 as the disassembly has them: _Sort (the partition
 * loop while more than 32 entries and the budget lasts: budget = budget / 2 + (budget / 2) / 2; the smaller side
 * recursed), _Unguarded_partition with _Median (a ninther above 40) and _Med3, iter_swap, the insertion sort (a
 * rotate to the front, or a linear scan down and a rotate), make_heap / sort_heap / _Pop_heap / _Adjust_heap /
 * _Push_heap. The same comparisons with the same results make the same swaps: the same final permutation, ties
 * included (results/sortk.txt).
 * DEAD-STACK EXCEPTION (the coordinator's decision, 2026-10-22: this spot only; results/sortk.txt, INTEGRATION):
 * this row writes no guest stack - below 0x256345's entry esp the stack keeps what it held before the sort, not the
 * typed sort's frames - and leaves the scratch registers (eax / ecx / edx, the flags, xmm0 / xmm1) as they came in.
 * Poison runs of everything after the sort show nothing reads either. Not a pattern for other rows.
 * Switch: int dpl_sort_native = 1 (exported; menu SORT NATIVE; 0: the typed sort); counters dpl_sort_native_runs /
 * dpl_sort_native_fallbacks. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "dpl_guest.h"

void xv_hle_DplDrawSort(xctx *c);
int dpl_sort_native = 1;
uint32_t dpl_sort_native_runs, dpl_sort_native_fallbacks;
int dpl_sort_native_2a = 1;                /* 1: lists with a kind-0x2A entry in a depth pass too (menu SORT NATIVE NIGHT) */
uint32_t dpl_sort_native_2a_runs;          /* sorts done that held one */
#define SN_D_2A 0xFFFFFFFFu
static uint32_t sn_has_2a, sn_out;

typedef struct { uint32_t g, d, kh, kl, id, e[4]; } sn_t;   /* the key, then the entry itself */
#define SN_MAX 0x1000u                     /* a frame's list has ~400-1000 entries; a longer list takes the typed sort */
static sn_t sn_buf[SN_MAX];
static uint32_t sn_n;

static inline int sn_less(const sn_t *a, const sn_t *b)
{
    if (a->g != b->g) return a->g < b->g;
    if (a->d != b->d && a->d != SN_D_2A && b->d != SN_D_2A) return a->d < b->d;
    if (a->d != b->d) return a->kh != b->kh ? a->kh < b->kh : a->kl < b->kl;      /* one of the two is kind 0x2A: the key only */
    if (a->kh != b->kh) return a->kh < b->kh;
    if (a->kl != b->kl) return a->kl < b->kl;
    return a->id < b->id;
}
static inline void sn_swap(sn_t *a, sn_t *b) { const sn_t t = *a; *a = *b; *b = t; }
static void sn_med3(sn_t *f, sn_t *m, sn_t *l)                           /* 0x255E94 */
{
    if (sn_less(m, f)) sn_swap(m, f);
    if (sn_less(l, m)) sn_swap(l, m);
    if (sn_less(m, f)) sn_swap(m, f);
}
static void sn_median(sn_t *f, sn_t *m, sn_t *l)                         /* 0x255F45: l = the last element */
{
    const int32_t cnt = (int32_t)(l - f);
    if (cnt > 40) {
        const int32_t step = (cnt + 1) / 8;
        sn_med3(f, f + step, f + 2 * step);
        sn_med3(m - step, m, m + step);
        sn_med3(l - 2 * step, l - step, l);
        sn_med3(f + step, m, l - step);
    } else
        sn_med3(f, m, l);
}
static void sn_partition(sn_t *first, sn_t *last, sn_t **pf_out, sn_t **pl_out)   /* 0x256094 */
{
    sn_t *mid = first + (last - first) / 2;
    sn_median(first, mid, last - 1);
    sn_t *pf = mid, *pl = pf + 1;
    while (first < pf && !sn_less(pf - 1, pf) && !sn_less(pf, pf - 1)) --pf;
    while (pl < last && !sn_less(pl, pf) && !sn_less(pf, pl)) ++pl;
    sn_t *gf = pl, *gl = pf;
    for (;;) {
        for (; gf < last; ++gf)
            if (sn_less(pf, gf)) ;
            else if (sn_less(gf, pf)) break;
            else { sn_swap(pl, gf); ++pl; }
        for (; first < gl; --gl)
            if (sn_less(gl - 1, pf)) ;
            else if (sn_less(pf, gl - 1)) break;
            else { --pf; sn_swap(pf, gl - 1); }
        if (gl == first && gf == last) { *pf_out = pf; *pl_out = pl; return; }
        if (gl == first) {
            if (pl != gf) sn_swap(pf, pl);
            ++pl;
            sn_swap(pf, gf); ++pf; ++gf;
        } else if (gf == last) {
            --gl; --pf;
            if (gl != pf) sn_swap(gl, pf);
            --pl; sn_swap(pf, pl);
        } else { --gl; sn_swap(gf, gl); ++gf; }
    }
}
static void sn_rotate1(sn_t *p, sn_t *next)                              /* 0x255FBC -> DplRotate16: next to p */
{
    const sn_t v = *next;
    memmove(p + 1, p, (size_t)(next - p) * sizeof *p);
    *p = v;
}
static void sn_insertion(sn_t *first, sn_t *last)                        /* 0x256213 */
{
    if (first == last) return;
    for (sn_t *next = first + 1; next != last; ++next) {
        if (sn_less(next, first)) { sn_rotate1(first, next); continue; }
        sn_t *j = next - 1;
        if (!sn_less(next, j)) continue;
        sn_t *p;
        do {                                                             /* (stops at first: !less(next, *first)) */
            if (j == first) { sn_out = 1; return; }
            p = j; --j;
        } while (sn_less(next, j));
        sn_rotate1(p, next);
    }
}
static void sn_push_heap(sn_t *first, int32_t hole, int32_t top, sn_t val)   /* 0x255EE5 */
{
    for (int32_t idx = (hole - 1) / 2; top < hole && sn_less(first + idx, &val); idx = (hole - 1) / 2) {
        first[hole] = first[idx];
        hole = idx;
    }
    first[hole] = val;
}
static void sn_adjust_heap(sn_t *first, int32_t hole, int32_t bottom, sn_t val)   /* 0x255FD6 */
{
    const int32_t top = hole;
    int32_t idx = 2 * hole + 2;
    for (; idx < bottom; idx = 2 * idx + 2) {
        if (sn_less(first + idx, first + idx - 1)) --idx;
        first[hole] = first[idx];
        hole = idx;
    }
    if (idx == bottom) { first[hole] = first[bottom - 1]; hole = bottom - 1; }
    sn_push_heap(first, hole, top, val);
}
static void sn_make_heap(sn_t *first, sn_t *last)                        /* 0x2562F9 / 0x25628B */
{
    const int32_t bottom = (int32_t)(last - first);
    if (bottom < 2) return;
    for (int32_t hole = bottom / 2; hole > 0; ) { --hole; sn_adjust_heap(first, hole, bottom, first[hole]); }
}
static void sn_sort_heap(sn_t *first, sn_t *last)                        /* 0x25630F -> 0x2562DC -> 0x256069 */
{
    for (; last - first > 1; --last) {
        sn_t *l = last - 1;
        const sn_t val = *l;
        *l = *first;
        sn_adjust_heap(first, 0, (int32_t)(l - first), val);
    }
}
static void sn_sort(sn_t *first, sn_t *last, int32_t ideal)              /* 0x256345 */
{
    int32_t count = (int32_t)(last - first);
    while (count > 32 && ideal > 0) {
        sn_t *mf, *ml;
        sn_partition(first, last, &mf, &ml);
        ideal /= 2; ideal += ideal / 2;
        if (mf - first < last - ml) { sn_sort(first, mf, ideal); first = ml; }
        else { sn_sort(ml, last, ideal); last = mf; }
        count = (int32_t)(last - first);
    }
    if (count > 32) { sn_make_heap(first, last); sn_sort_heap(first, last); }
    else if (count > 1) sn_insertion(first, last);
}

static int sn_depth_pass(uint32_t p)
{
    switch (p) { case 0x0A: case 0x0C: case 0x15: case 0x19: case 0x1A: case 0x1B: case 0x23: case 0x24: case 0x28: return 1; default: return 0; }
}
/* the keys of the n entries at first, with the precheck: 1, or 0 (a check failed or too many entries) */
int dpl_sortn_build(uint32_t first, uint32_t n)
{
    if (n > SN_MAX) return 0;
    uint8_t top[128];
    memset(top, 0xFF, sizeof top);
    sn_has_2a = 0;
    for (uint32_t i = 0; i < n; ++i) {
        sn_t *s = &sn_buf[i];
        x_guest_read(s->e, first + 16u * i, 16);
        const uint32_t mat = s->e[1], klo = s->e[2], khi = s->e[3], pass = (khi >> 21) & 0x7Fu, hb = khi >> 28;
        if (top[pass] == 0xFFu) top[pass] = (uint8_t)hb;
        else if (top[pass] != hb) return 0;
        s->g = khi >> 21;
        s->id = X_M32(mat + 0xCu);
        if (pass == 0x16u) { s->d = 0; s->kh = 0; s->kl = 0; continue; }
        s->kh = khi; s->kl = klo; s->d = 0;
        if (!sn_depth_pass(pass)) continue;
        if (X_M32(mat + 8u) == 0x2Au) {
            if (!dpl_sort_native_2a) return 0;
            s->d = SN_D_2A; s->id = 0; sn_has_2a = 1;
            continue;
        }
        float d = X_MF32(X_M32(mat + 0x58u) + 0x54u);
        if (d != d) return 0;
        if (d == 0.0f) d = 0.0f;                                           /* -0 as +0 (they compare equal) */
        uint32_t u; memcpy(&u, &d, 4);
        s->d = ~(u ^ ((uint32_t)((int32_t)u >> 31) | 0x80000000u));        /* descending: far first */
    }
    sn_n = n;
    return 1;
}
/* (tests) the keys' order on entries i, j of the last build */
int dpl_sortn_less(uint32_t i, uint32_t j) { return i < sn_n && j < sn_n && sn_less(&sn_buf[i], &sn_buf[j]); }

/* (M4-14, 12-14) the native sort on its own, for the row below and for SORT EARLY (src/dpl_lod_offload_hle.c): 1 = sorted,
 * 0 = refused (the switch off, a check failed, more than SN_MAX entries), nothing written: the caller sorts another way */
int dpl_sortn_run(uint32_t first, uint32_t last, int32_t ideal)
{
    if (!dpl_sort_native || last < first || ((last - first) & 15u)) return 0;
    const uint32_t n = (last - first) / 16u;
    if (!dpl_sortn_build(first, n)) { ++dpl_sort_native_fallbacks; return 0; }
    sn_out = 0;
    sn_sort(sn_buf, sn_buf + n, ideal);
    if (sn_out) { ++dpl_sort_native_fallbacks; return 0; }                 /* nothing written yet */
    for (uint32_t i = 0; i < n; ++i) x_guest_write(first + 16u * i, sn_buf[i].e, 16);
    ++dpl_sort_native_runs;
    dpl_sort_native_2a_runs += sn_has_2a;
    return 1;
}
void xv_hle_DplDrawSortN(xctx *c)
{
    if (dpl_sortn_run(c->r[1], c->r[2], (int32_t)X_ARG(0))) { X_RET(1); }
    xv_hle_DplDrawSort(c);
}
