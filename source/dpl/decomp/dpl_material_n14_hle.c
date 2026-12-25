/* dpl_material_n14_hle.c - N14's token table (results/n14_interface_v2_1117.md sections 3-5; src/dpl_n14.h).
 * Material, 2026-11-17 (v2). In every build (harness/area_extras.txt "*"): src/dpl_drawconst_hle.c and
 * src/dpl_effect_hle.c call it unconditionally.
 *
 * ONE table and ONE pending pair for the process, no lock and no thread-local storage: captures and commits run only
 * inside the draw passes, one writer at a time, ordered by the hand-off joins (the Port's thread review). The writer
 * may change between regions (the region thread, the render thread, core 0), and a mark may be uploaded by a later
 * pass on another thread (a late mark), so resolution never depends on who wrote the mark. Each token keeps its
 * writer's context and pass for the detectors only:
 *   late     another context's mark from an older pass (legal, counted);
 *   foreign  another context's mark in the same pass ([fail]: a pass is never split), still resolved;
 *   overlap  two contexts inside a capture / a resolution at once ([fail]: the one-writer rule broken).
 *
 * One slot per value store (the key: the guest address SetMatrix(+0xC) writes W to). A capture copies the operand
 * values into the slot, bumps its generation and writes the mark (16 signalling NaNs: 14 fixed, the slot, the
 * generation) into the caller's frame where W would go; the mark reaches the value store through SetMatrix's copy.
 * A slot keeps the latest token of its value store until the next capture for the same store - that capture's mark
 * goes into the same store through SetMatrix, so a mark in guest memory always names a live token, however late it is
 * uploaded. No reset in the port; a slot is never freed, only taken over (eviction) when its store no longer holds its
 * mark. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_n14.h"

int dpl_matdefer = 0;                    /* menu matdefer (MATRICES ON RENDER THREAD), default 0 */
uint32_t dpl_n14_marks_written;
uint32_t dpl_n14_pass;                   /* bumped by the port's pass runners */
uint32_t dpl_n14_captures, dpl_n14_hits, dpl_n14_stale, dpl_n14_evictions, dpl_n14_capture_fail;
uint32_t dpl_n14_late, dpl_n14_foreign, dpl_n14_overlap;
void (*dpl_n14_log)(const char *line);  /* the port's logger (as dpl_f4_log) */
dpl_n14_pend_t dpl_n14_pend;             /* the token upload in flight (the commit; the port's handlers) */
void (*dpl_n14_capture_hook)(xctx *c, uint32_t w_at, uint32_t dst);
#if defined(XH_HARNESS)
void (*dpl_n14_poison_hook)(xctx *c, uint32_t mark[16]);
const dpl_n14_tok *(*dpl_n14_lookup_hook)(uint32_t data);
void (*dpl_n14_upload_hook)(uint32_t slot, uint32_t dwords, const dpl_n14_tok *t, uint32_t src, uint32_t ret);
#endif

static const uint32_t k_magic[14] = DPL_N14_MAGIC_INIT;
static dpl_n14_tok g_tab[DPL_N14_SLOTS];  /* dst 0: never used */
static const xctx *g_busy;                /* the context inside a capture / a resolution (G1) */

/* the calling thread's float controls (what the region or core 0 computes W in today) */
static inline uint32_t n14_fpscr(void)
{
#if defined(__arm__)
    uint32_t f;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f));
    return f & DPL_N14_FPSCR_CTL;
#else
    return 0u;
#endif
}
/* 64 bytes at guest a: one translation when on one page, else split (as dpl_xform_hle.c's ld_floats) */
static inline __attribute__((always_inline)) void n14_ld64(DPL_BASES_PARAMS, void *d, uint32_t a)
{
    DPL_BASES_USED();
#ifdef DPL_WORKER
    x_guest_read(d, a, 64u);
#else
    if (__builtin_expect((a & 0xFFFu) <= 0x1000u - 64u, 1)) memcpy(d, X_G(a), 64u);
    else x_guest_read(d, a, 64u);
#endif
}
/* a [fail] line, the first time for each of 8 addresses (the port's log) */
static void n14_fail(const char *what, uint32_t a, uint32_t x, uint32_t y)
{
    static uint32_t told[8]; static unsigned ntold;
    for (unsigned i = 0; i < ntold; ++i) if (told[i] == a) return;
    if (ntold < 8u) told[ntold++] = a; else return;
    char line[160];
    snprintf(line, sizeof line, "[fail] n14: %s at %08X (%u, %u)", what, (unsigned)a, (unsigned)x, (unsigned)y);
    if (dpl_n14_log) dpl_n14_log(line);
}
/* G1: enter / leave a capture or a resolution */
static inline void n14_enter(const xctx *c, uint32_t a)
{
    const xctx *o = __atomic_exchange_n(&g_busy, c, __ATOMIC_RELAXED);
    if (o && o != c) { __atomic_add_fetch(&dpl_n14_overlap, 1u, __ATOMIC_RELAXED); n14_fail("two contexts in the token table at once", a, 0, 0); }
}
static inline void n14_leave(void) { __atomic_store_n(&g_busy, (const xctx *)0, __ATOMIC_RELAXED); }
/* slot i's mark (words 14 and 15) */
static inline uint32_t n14_w14(uint32_t i) { return DPL_N14_W14 | i; }
static inline uint32_t n14_w15(const dpl_n14_tok *t) { return DPL_N14_W15 | t->gen; }
/* does slot i's store hold slot i's current mark? (an eviction's test) */
static int n14_holds(DPL_BASES_PARAMS, uint32_t i)
{
    DPL_BASES_USED();
    uint32_t m[16];
    n14_ld64(DPL_BASES, m, g_tab[i].dst);
    if (memcmp(m, k_magic, sizeof k_magic)) return 0;
    return m[14] == n14_w14(i) && m[15] == n14_w15(&g_tab[i]);
}

int dpl_n14_capture(xctx *restrict c, uint32_t dst, uint32_t a, uint32_t b, uint32_t w_at)
{
    DPL_LOCAL_BASES(c);
    if (!dst) return 0;
    n14_enter(c, dst);
    const uint32_t h = ((dst >> 4) * 2654435761u) >> 26;    /* 6 bits: DPL_N14_SLOTS = 64 */
    uint32_t i = DPL_N14_SLOTS, k;
    for (k = 0; k < DPL_N14_SLOTS; ++k) {                  /* its slot, else the first never-used one on its path */
        const uint32_t j = (h + k) & (DPL_N14_SLOTS - 1u);
        if (g_tab[j].dst == dst || !g_tab[j].dst) { i = j; break; }
    }
    if (i == DPL_N14_SLOTS) {                              /* all taken: a slot whose store no longer holds its mark */
        for (k = 0; k < DPL_N14_SLOTS; ++k) {
            const uint32_t j = (h + k) & (DPL_N14_SLOTS - 1u);
            if (!n14_holds(DPL_BASES, j)) { i = j; ++dpl_n14_evictions; break; }
        }
        if (i == DPL_N14_SLOTS) {
            if (!dpl_n14_capture_fail++) n14_fail("the token table is full of live marks: W computed on the draw path", dst, 0, 0);
            n14_leave();
            return 0;
        }
    }
    dpl_n14_tok *t = &g_tab[i];
    n14_ld64(DPL_BASES, t->a, a);                          /* the operands' values now (the token never holds a pointer) */
    n14_ld64(DPL_BASES, t->b, b);
    t->dst = dst; t->gen = t->gen >= DPL_N14_GEN_MAX ? 1u : t->gen + 1u;
    t->fpscr = n14_fpscr(); t->kind = 0;
    t->writer = c; t->pass = __atomic_load_n(&dpl_n14_pass, __ATOMIC_RELAXED);
    uint32_t mark[16];
    memcpy(mark, k_magic, sizeof k_magic);
    mark[14] = n14_w14(i); mark[15] = n14_w15(t);
    ++dpl_n14_marks_written; ++dpl_n14_captures;
#if defined(XH_HARNESS)
    if (dpl_n14_poison_hook) dpl_n14_poison_hook(c, mark);
#endif
    for (unsigned j = 0; j < 16u; ++j) DPL_SW32(w_at + 4u * j) = mark[j];   /* the frame, where W would go (dead stack after the return) */
    n14_leave();
    if (dpl_n14_capture_hook) dpl_n14_capture_hook(c, w_at, dst);
    return 1;
}

/* the detectors on a resolved token (never acted on) */
static inline void n14_detect(const dpl_n14_tok *t, const xctx *c, uint32_t data)
{
    if (t->writer == c) return;
    if (t->pass == __atomic_load_n(&dpl_n14_pass, __ATOMIC_RELAXED)) {   /* another context in the same pass */
        __atomic_add_fetch(&dpl_n14_foreign, 1u, __ATOMIC_RELAXED);
        n14_fail("a mark from another context in the same pass", data, t->pass, 0);
    } else __atomic_add_fetch(&dpl_n14_late, 1u, __ATOMIC_RELAXED);    /* a late mark: legal */
}

const dpl_n14_tok *dpl_n14_lookup(xctx *restrict c, uint32_t data)
{
#if defined(XH_HARNESS)
    if (dpl_n14_lookup_hook) {
        const dpl_n14_tok *t = dpl_n14_lookup_hook(data);
        if (t) { ++dpl_n14_hits; n14_detect(t, c, data); return t; }
    }
#endif
    DPL_LOCAL_BASES(c);
    if (X_M32(data) != k_magic[0]) return NULL;                /* not a mark (one word: the common case) */
    uint32_t m[16];
    n14_ld64(DPL_BASES, m, data);
    if (memcmp(m, k_magic, sizeof k_magic)) return NULL;       /* not a mark: an upload as before */
    const uint32_t i = m[14] & 0xFFu;
    n14_enter(c, data);
    if ((m[14] & ~0xFFu) == DPL_N14_W14 && i < DPL_N14_SLOTS && g_tab[i].dst == data && m[15] == n14_w15(&g_tab[i])) {
        const dpl_n14_tok *t = &g_tab[i];
        ++dpl_n14_hits;
        n14_detect(t, c, data);
        n14_leave();
        return t;
    }
    n14_leave();
    __atomic_add_fetch(&dpl_n14_stale, 1u, __ATOMIC_RELAXED);       /* a mark naming no live token: never expected */
    n14_fail("stale mark", data, i, m[15] & DPL_N14_GEN_MAX);
    return NULL;
}

const dpl_n14_tok *dpl_n14_table_find(uint32_t dst)
{
    if (!dst) return NULL;
    for (uint32_t k = 0; k < DPL_N14_SLOTS; ++k) if (g_tab[k].dst == dst) return &g_tab[k];
    return NULL;
}

void dpl_n14_reset(void)
{
    memset(g_tab, 0, sizeof g_tab);
    memset(&dpl_n14_pend, 0, sizeof dpl_n14_pend);
    dpl_n14_marks_written = 0;                             /* (the harness: a case's fresh memory holds no mark) */
}

int dpl_n14_line(char *out, unsigned cap)
{
    static uint32_t cap0, hit0, late0;
    const uint32_t ca = dpl_n14_captures, hi = dpl_n14_hits, la = dpl_n14_late;
    const int n = snprintf(out, cap, "[n14] on %d captures %u hits %u late %u | stale %u foreign %u overlap %u evictions %u capfail %u",
                           dpl_matdefer, (unsigned)(ca - cap0), (unsigned)(hi - hit0), (unsigned)(la - late0),
                           (unsigned)dpl_n14_stale, (unsigned)dpl_n14_foreign, (unsigned)dpl_n14_overlap,
                           (unsigned)dpl_n14_evictions, (unsigned)dpl_n14_capture_fail);
    cap0 = ca; hit0 = hi; late0 = la;
    return n;
}
