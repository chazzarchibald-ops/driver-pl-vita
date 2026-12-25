/* dpl_m6_ground.c - M6: the physics world step's ground-phase world queries one stage ahead (DSWP); dpl_m6_ground.h
 * says what it does, the design note experiments/m6_dswp/M6_design_note.md why it is exact.
 *
 * Stage 1 (dpl_m6_stage1, a worker's part context). The body walk of 0x12CB0 with 0x1E3A0's checks (the type table
 * [[0x3F1388] + [b+0x70]*64 + 0x21C], 0x399A0 from its two tables, [b+0xC]), then per body 0x28670's corner queries:
 * the point b+0x60..0x6C with x and z taken from b+0x50 / b+0x58 in its order, stopping after the first whose surface
 * height [result+0x14] is above b+0x54 (comiss ja: 0x28670 returns 5 and the sub-shape tests 0x285C0 follow; their
 * queries get no entry). Each query runs on a copy of the frame 0x28740 -> 0x28670 -> 0x18BEE0 leave at its entry E
 * (the registers the query saves into its dead stack and every stack address in its effects then match the game
 * thread's), through material's part-mode copy dpl_pm_world_query_into with this job's mark zone over its stack window
 * and its private copies of the grid list, the records and the result block - one zone [Z, Z + 0x800):
 *     [Z, Z + 0x180)          the stack window: the query's dead stack [E - 0x140, E) and the frame [E, E + 0x40)
 *     [Z + 0x180, Z + 0x1C0)  the private result block (the static block 0x337714's copy)
 *     [Z + 0x1C0, Z + 0x200)  the private list ([0x3399E0]'s 0x2C bytes, its entries pointing at the copies below)
 *     [Z + 0x200, Z + 0x800)  the private records (0x60 each, at most 16)
 * The zone's marks give every byte the query wrote (all its stores are marked; one outside the zone logs into the undo
 * log, and makes the entry unusable). Registers: the inputs the query does not read are set to sentinels (eax / edx
 * odd values, the SSE lanes and the x87 slots signalling NaNs, which no arithmetic makes): one that comes back as its
 * sentinel was not written (the typed code writes back every register it loaded).
 *
 * Stage 2 (dpl_m6_take, the game thread at the callback's query call). The key: ecx (the surface set), the point's 12
 * (the game's instructions are left out here)
 * A match replays the entry: its stack bytes at the game thread's esp (stack addresses moved by esp0 - esp1, the
 * private result / list / record addresses mapped to 0x337714 / the list / the records), the result block, the
 * records' cursor bytes, the registers it wrote, esp past the query's ret 8. Everything else runs the query. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_partmarks.h"
#include "dpl_m6_ground.h"

int dpl_m6_ground = 0;
int dpl_m6_verify = 0;
int dpl_m6_s1_at = 1;
int dpl_m6_s1_pure = 1;
int dpl_m6_q_on;
int dpl_m6_s1_step = 1;
unsigned dpl_m6_worker = 1u;
int (*dpl_m6_start)(const xctx *c);
void (*dpl_m6_join)(void);
void (*dpl_m6_log)(const char *line);
void (*dpl_m6_relax)(void);
uint32_t dpl_m6_stats[DPL_M6S_N];
dpl_m6_timing dpl_m6_tim;
#if defined(XH_HARNESS)
#define M6_CLOCK() ((uint64_t)__builtin_readcyclecounter())
#elif defined(__vita__)
#include <psp2/kernel/processmgr.h>
#define M6_CLOCK() ((uint64_t)sceKernelGetProcessTimeWide())
#else
#define M6_CLOCK() 0ull
#endif
/* v3's one job a world step (dpl_m6_s1_step 1). s_slot = substep sequence << 2 | state: IDLE (the job has nothing to
 * do: the substep is done, skipped, or none published yet), PUB (the game thread published a substep: its inputs
 * s_world / s_fcw / s_df and the entries' reset are visible before it), BUSY (the job took it). The game thread
 * publishes at the substep's start; at the ground phase's end it takes back a substep the job never took (PUB ->
 * IDLE, counted skipped) or waits for the job to stop (BUSY -> IDLE: the cancel stops it before its next query), so
 * the job never runs while the solve writes what stage 1 reads. At the world step's last substep (ebx = 1 at the
 * hook: the loop's count) it sets s_exit and joins. */
enum { SL_IDLE = 0u, SL_PUB = 1u, SL_BUSY = 2u };
static uint32_t s_slot, s_seq;
static int s_exit, s_job;                      /* s_job: a job running - 1 a substep's (v2), 2 a world step's (v3) */
static uint64_t s_t_pub;                       /* the publish time of the current substep */
static uint32_t s_qi;                          /* the game thread's query index in the current substep */
/* one job a world step only on a worker (dpl_m6_ground 1): inline (2) runs the job at once on the game thread */
static inline int m6_stepjob(void) { return dpl_m6_s1_step && dpl_m6_ground == 1; }
const char *const dpl_m6_stat_names[DPL_M6S_N] = {
    "substeps", "queries", "hits", "not ready", "misses", "ctx", "made", "unusable", "unused", "stops", "verified",
    "verify bad", "stale", "pure checked" };
#if defined(XH_HARNESS)
int dpl_m6_mut;                    /* the harness's mutants (tests/t_m6_ground.c), 0 in every other build */
void (*dpl_m6_bad_hook)(void);     /* the harness: a verify difference stops the case */
int dpl_m6_vpoison;                /* the harness: verify from a poisoned state (dpl_m6_take) */
#define M6_MUT(k) (dpl_m6_mut == (k))
#else
#define M6_MUT(k) 0
#endif

void dpl_pm_world_query_into(xctx *restrict c, uint32_t list, uint32_t result);   /* dpl_material_pm_queryinto.c */

enum {
    Z_N = 0x800, Z_RES = 0x180, Z_LIST = 0x1C0, Z_REC = 0x200, Z_E = 0x140,   /* the zone, E = Z + Z_E */
    M6_NQ = 128, M6_RUNS = 40, M6_BYTES = 640, M6_REL = 32, M6_MAXREC = 16, M6_RECW_LO = 8, M6_RECW_HI = 0x24,
    RESULT = 0x337714u, SURFACE = 0x337710u, LISTP = 0x3399E0u, TYPES = 0x3F1388u
};
typedef struct {
    uint32_t ecx, pt[3], list, nrec;           /* the key */
    uint32_t cx[6]; uint16_t fcw; uint8_t cxrel, ok;   /* the caller's context; ok: usable */
    uint32_t e1;                               /* stage 1's esp at the query's entry (Z + Z_E) */
    uint16_t nrun, nrel, nbyte;
    uint32_t run[M6_RUNS];                     /* zone offset << 16 | length - 1, each in one region */
    uint8_t kind[M6_RUNS];                     /* the run's region: 0 stack, 1 result, 2 + r record r */
    uint8_t byte[M6_BYTES];                    /* the runs' bytes, in order; relocated dwords hold their offsets */
    struct { uint16_t zo; uint8_t k; uint8_t pad; } rel[M6_REL];   /* a stack dword (zone offset) and its kind */
    uint32_t r[3]; uint8_t rk[3], rw;          /* eax ecx edx after (kind as rel), rw: bit i written */
    float xmm[8][4]; uint32_t xw;              /* lane i * 4 + j written */
    double st[8]; uint8_t stw, fspd, fsww; uint16_t fsw;   /* the x87 slots from fsp, written; fsp's move; fsw (fsww: written) */
    uint32_t f[9]; uint16_t fw;                /* the lazy flags (f_kind .. f_of), fw: field i written */
    uint16_t recm;                             /* the records it wrote (bit r: record r of the list) */
} m6_entry;

static m6_entry s_q[M6_NQ];
static uint32_t s_pub, s_next, s_made;         /* s_pub: entries published (release / acquire) */
static int s_done, s_cancel, s_started;
static uint32_t s_world, s_df;                 /* stage 1's inputs, set by the game thread before the start */
static uint16_t s_fcw;
static uint32_t s_z;                           /* the zone base of the current job (its private addresses) */
static int s_why, s_stop_why;                  /* the job's first unusable entry's reason / its early stop's (logged by
                                                  the game thread after the join) */
static uint8_t s_src_list[0x2C], s_src_rec[16][0x60];   /* what stage 1 copied: the list and its records (M6_MAXREC) */

static inline uint32_t gr32(uint32_t a) { uint32_t v; x_guest_read(&v, a, 4); return v; }
static inline float grf(uint32_t a) { float v; x_guest_read(&v, a, 4); return v; }
static inline void gw32(uint32_t a, uint32_t v) { x_guest_write(a, &v, 4); }

/* a value stage 1 left (a stack dword, a register): 0 a plain value, 1 a stack address of the window (off = its
 * distance from E), 2 / 3 in the private result block / list (off), 4 + r in private record r (off); 0xFF: another
 * stage-1 address (unusable) */
static uint8_t s1_kind(uint32_t v, uint32_t *off)
{
    const uint32_t o = v - s_z;
    if (o < Z_RES) { *off = v - (s_z + Z_E); return 1; }
    if (o < Z_LIST) { *off = o - Z_RES; return 2; }
    if (o < Z_REC) { *off = o - Z_LIST; return 3; }
    if (o < Z_N) { const uint32_t r = (o - Z_REC) / 0x60u; *off = (o - Z_REC) - 0x60u * r; return (uint8_t)(4u + r); }
    if (v - (s_z - 0x4000u) < 0x8000u + Z_N) { *off = v; return 0xFFu; }   /* the worker's stack around the zone */
    *off = v; return 0;
}
static uint32_t s2_map(uint8_t k, uint32_t off, uint32_t e0, uint32_t list)
{
    switch (k) {
    case 0: return off;
    case 1: return e0 + off;
    case 2: return RESULT + off;
    case 3: return list + off;
    default: return gr32(list + 4u + 4u * (k - 4u)) + off;
    }
}
/* the caller's context of a query at esp e: ebx edi esi ebp [e+4] [e+8]; bit i of *rel: cx[i] is an offset from e
 * (the value is in the zone [zlo, zlo + Z_N)) */
static void ctx_of(const xctx *c, uint32_t e, uint32_t zlo, uint32_t cx[6], uint8_t *rel)
{
    const uint32_t v[6] = { c->r[3], c->r[7], c->r[6], c->r[5], gr32(e + 4u), gr32(e + 8u) };
    *rel = 0;
    for (int i = 0; i < 6; ++i) {
        cx[i] = v[i];
        if (zlo && v[i] - zlo < Z_N) { cx[i] = v[i] - e; *rel |= (uint8_t)(1u << i); }
    }
}

/* 0x399A0 (eax = b + 0x80): [eax+0x144] - 0x65 above 0x3B -> 0, else the byte table 0x399D4 picks one of the jump
 * table 0x399C8's targets, 0x399BC (eax = 1) or 0x399C2 (eax = 0); -1: another target (stage 1 stops) */
static int s1_f399a0(uint32_t a)
{
    const uint32_t x = gr32(a + 0x144u) - 0x65u;
    if (x > 0x3Bu) return 0;
    uint8_t i; x_guest_read(&i, 0x399D4u + x, 1);
    const uint32_t t = gr32(0x399C8u + 4u * i);
    return t == 0x399BCu ? 1 : t == 0x399C2u ? 0 : -1;
}

static const uint32_t S_EAX = 0xA5C3E1F7u, S_EDX = 0xA5C3E1F5u, S_XMM = 0x7FA5C300u;
static const uint16_t S_FSW = 0xA5C3u;         /* (the query passes fsw through: 0x18BAF0 loads and stores it back) */
static const uint32_t S_F = 0xA5C3E100u;       /* the lazy flags' 9 fields (the query leaves them alone too) */
static const uint64_t S_ST = 0x7FF5A5C3E1F70000ull;

/* dpl_m6_s1_pure: the second run's sentinels (as S_*, other values: a register the query does not write comes back as
 * the sentinel of its run) and the poison of the state a query must not read before writing it */
static const uint32_t S2_EAX = 0x5A3C1E09u, S2_EDX = 0x5A3C1E0Bu, S2_XMM = 0x7FB4D200u;
static const uint64_t S2_ST = 0x7FF6B4D21E090000ull;
static const uint16_t S2_FSW = 0x5A3Cu;
static const uint32_t S2_F = 0x5A3C1E00u;
/* the query's frame at e1 (dpl_m6_ground.h): [E] ret 0x18BEF7, [E+4] the point E+0x24, [E+8] the slot E+0x10, [E+0xC] b
 * (0x18BEE0's saved esi), [E+0x10] the slot (its pushed ecx), [E+0x14] its saved ebp (0x28740's: [b+0xC]), [E+0x18]
 * the call site in 0x28670, [E+0x1C] (0x28670's saved ebx: not read), [E+0x20] the limit, [E+0x24] the point, [E+0x34]
 * the callback's out. pat != 0 (dpl_m6_s1_pure): the dead stack below E, the private result block and the private
 * records' cursor bytes poisoned with it - what the query may write but must not read first */
static void s1_frame(uint32_t Z, uint32_t e1, uint32_t b, uint32_t ret, const float pt[4], float lim, uint32_t nrec,
                     uint32_t pat)
{
    const uint32_t fr[9] = { 0x18BEF7u, e1 + 0x24u, e1 + 0x10u, b, e1 + 0x24u, gr32(b + 0xCu), ret, 0u, 0u };
    x_guest_write(e1, fr, sizeof fr);
    x_guest_write(e1 + 0x20u, &lim, 4);
    x_guest_write(e1 + 0x24u, pt, 16);
    if (!pat) return;
    uint32_t buf[Z_E / 4u];
    for (uint32_t i = 0; i < Z_E / 4u; ++i) buf[i] = pat ^ (i * 0x9E3779B9u);
    x_guest_write(Z, buf, Z_E);                                         /* [E - 0x140, E) */
    x_guest_write(Z + Z_RES, buf, Z_LIST - Z_RES);                      /* the result block */
    for (uint32_t r = 0; r < nrec; ++r) x_guest_write(Z + Z_REC + 0x60u * r + M6_RECW_LO, buf, M6_RECW_HI - M6_RECW_LO);
}
static void s1_sentinels(xctx *q, int set)
{
    const uint32_t ea = set ? S2_EAX : S_EAX, ed = set ? S2_EDX : S_EDX, sx = set ? S2_XMM : S_XMM, sf = set ? S2_F : S_F;
    const uint64_t ss = set ? S2_ST : S_ST;
    q->r[0] = ea; q->r[2] = ed;
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) { const uint32_t u = sx + (uint32_t)(i * 4 + j); memcpy(&q->xmm[i][j], &u, 4); }
    for (int k = 0; k < 8; ++k) { const uint64_t u = ss + (uint64_t)k; memcpy(&q->st[k], &u, 8); }
    q->fsw = set ? S2_FSW : S_FSW;
    q->f_kind = sf; q->f_op1 = sf + 1u; q->f_op2 = sf + 2u; q->f_res = sf + 3u; q->f_bits = sf + 4u;
    q->f_cf_override = sf + 5u; q->f_cf = sf + 6u; q->f_of_override = sf + 7u; q->f_of = sf + 8u;
}
/* the two runs agree: the same registers / lanes / slots written with the same values, the same stores (marks and
 * bytes) - each run against its own sentinels */
static int s1_same(const xctx *a, const xctx *b, uint32_t fsp0, const dpl_pm_rec *ra, const dpl_pm_rec *rb)
{
    if (ra->nrun != rb->nrun || ra->nbyte != rb->nbyte || memcmp(ra->run, rb->run, ra->nrun * sizeof ra->run[0]) ||
        memcmp(ra->byte, rb->byte, ra->nbyte)) return 0;
    for (int i = 1; i < 8; ++i) if (i != 2 && a->r[i] != b->r[i]) return 0;
    if ((a->r[0] != S_EAX) != (b->r[0] != S2_EAX) || (a->r[0] != S_EAX && a->r[0] != b->r[0])) return 0;
    if ((a->r[2] != S_EDX) != (b->r[2] != S2_EDX) || (a->r[2] != S_EDX && a->r[2] != b->r[2])) return 0;
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) {
        uint32_t u, v; memcpy(&u, &a->xmm[i][j], 4); memcpy(&v, &b->xmm[i][j], 4);
        const int wa = u != S_XMM + (uint32_t)(i * 4 + j), wb = v != S2_XMM + (uint32_t)(i * 4 + j);
        if (wa != wb || (wa && u != v)) return 0;
    }
    if (a->fsp != b->fsp) return 0;
    for (int k = 0; k < 8; ++k) {
        const uint32_t sl = (fsp0 + (uint32_t)k) & 7u; uint64_t u, v; memcpy(&u, &a->st[sl], 8); memcpy(&v, &b->st[sl], 8);
        const int wa = u != S_ST + sl, wb = v != S2_ST + sl;
        if (wa != wb || (wa && u != v)) return 0;
    }
    if ((a->fsw != S_FSW) != (b->fsw != S2_FSW) || (a->fsw != S_FSW && a->fsw != b->fsw)) return 0;
    return 1;
}

/* one corner query of body b on the frame at e1 = Z + Z_E; an entry made (published) unless the table is full */
static int s1_query(const xctx *wc, dpl_pm_zone *z, uint32_t b, uint32_t cb, uint32_t ret, const float pt[4], float lim,
                    uint32_t list, uint32_t nrec)
{
    const uint32_t Z = s_z, e1 = Z + Z_E;
    if (s_made >= M6_NQ) return 0;
    m6_entry *const e = &s_q[s_made];
    static uint32_t s_pat = 0x6D2B79F5u;
    const int pure = dpl_m6_s1_pure != 0;
    if (pure) s_pat = s_pat * 1664525u + 1013904223u;
    s1_frame(Z, e1, b, ret, pt, lim, nrec, pure ? s_pat | 1u : 0u);
    xctx q = *wc;
    q.r[0] = e1 + 0x10u; q.r[1] = gr32(SURFACE); q.r[2] = e1 + 0x34u; q.r[3] = b + 0x60u;
    q.r[4] = e1; q.r[5] = e1 + 0x14u; q.r[6] = e1 + 0x34u + (M6_MUT(4) ? 4u : 0u); q.r[7] = cb;
    q.fcw = s_fcw; q.df = s_df;
    memset(e, 0, offsetof(m6_entry, run));
    e->xw = 0; e->stw = 0;
    e->ecx = q.r[1]; memcpy(e->pt, pt, 12); e->list = list; e->nrec = nrec; e->e1 = e1; e->fcw = q.fcw;
    ctx_of(&q, e1, Z, e->cx, &e->cxrel);
    const xctx q0 = q;                         /* (the second run starts from it) */
    /* the inputs the query does not read: sentinels */
    s1_sentinels(&q, 0);
    const uint32_t fsp0 = q.fsp;
    dpl_pm_begin(z);
    dpl_pm_world_query_into(&q, Z + Z_LIST, Z + Z_RES);
    int ok = 1, why = 0;                       /* why: the first reason an entry is unusable (dpl_m6_unusable_names) */
#define M6_BAD(w) do { if (ok) why = (w); ok = 0; } while (0)
    if (z->undo_n || z->undo_full) M6_BAD(1);  /* a store outside the zone */
    if (!(q.r[3] == b + 0x60u && q.r[5] == e1 + 0x14u && q.r[7] == cb && q.r[4] == e1 + 12u && q.fsp == fsp0)) M6_BAD(2);
    if (ok && gr32(e1 + 0x10u) != Z + Z_RES) M6_BAD(3);   /* [slot] = the result block */
    /* the marked bytes, as runs each in one region */
    dpl_pm_rec rec = { 0, 0, M6_RUNS, M6_BYTES, e->run, e->byte };
    if (!dpl_pm_collect(z, &rec)) M6_BAD(4);
    if (pure && ok) {   /* the second run, from a state poisoned with another pattern and the other sentinels: a query
                           that reads its dead stack, the result block or the cursor bytes before writing them, or an
                           input register / lane / slot, comes out different - unusable, its query runs on core 0 */
        static uint32_t run2[M6_RUNS]; static uint8_t byte2[M6_BYTES];
        s_pat = s_pat * 1664525u + 1013904223u;
        s1_frame(Z, e1, b, ret, pt, lim, nrec, s_pat | 1u);
        xctx q2 = q0;
        s1_sentinels(&q2, 1);
        dpl_pm_begin(z);
        dpl_pm_world_query_into(&q2, Z + Z_LIST, Z + Z_RES);
        dpl_pm_rec rec2 = { 0, 0, M6_RUNS, M6_BYTES, run2, byte2 };
        if (z->undo_n || z->undo_full || !dpl_pm_collect(z, &rec2) || !s1_same(&q, &q2, fsp0, &rec, &rec2)) M6_BAD(8);
        dpl_m6_stats[DPL_M6S_PURE]++;
    }
    uint32_t nr = 0, nb = 0, split[M6_RUNS]; uint8_t kd[M6_RUNS];
    for (uint32_t i = 0; i < rec.nrun && ok; ++i) {
        uint32_t o = rec.run[i] >> 16, len = (rec.run[i] & 0xFFFFu) + 1u;
        while (len && ok) {                    /* cut at the region boundaries */
            uint32_t end, k;
            if (o < Z_RES) { end = Z_RES; k = 0; if (o < 0x20u) M6_BAD(5); }   /* (a write in the window's lowest 0x20: too small) */
            else if (o < Z_LIST) { end = Z_RES + 0x28u; k = 1; if (o >= end) { M6_BAD(5); break; } }   /* the 0x28-byte block only */
            else if (o < Z_REC) { M6_BAD(5); break; }                        /* the list is never written */
            else {
                const uint32_t r = (o - Z_REC) / 0x60u, ro = (o - Z_REC) - 0x60u * r;
                if (r >= nrec || ro < M6_RECW_LO || ro >= M6_RECW_HI) { M6_BAD(5); break; }   /* only the cursor bytes */
                end = Z_REC + 0x60u * r + M6_RECW_HI; k = 2u + r;
            }
            const uint32_t n = len < end - o ? len : end - o;
            if (nr == M6_RUNS) { M6_BAD(4); break; }
            split[nr] = o << 16 | (n - 1u); kd[nr] = (uint8_t)k; ++nr;
            o += n; len -= n;
        }
    }
    nb = rec.nbyte;
    if (ok) { memcpy(e->run, split, nr * sizeof split[0]); memcpy(e->kind, kd, nr); e->nrun = (uint16_t)nr; e->nbyte = (uint16_t)nb; }
    e->recm = 0;
    for (uint32_t i = 0; i < e->nrun; ++i) if (e->kind[i] >= 2u) e->recm |= (uint16_t)(1u << (e->kind[i] - 2u));
    /* the stack dwords that hold stage-1 addresses (whole dwords in a stack run) */
    for (uint32_t i = 0, bo = 0; i < e->nrun && ok; ++i) {
        const uint32_t o = e->run[i] >> 16, len = (e->run[i] & 0xFFFFu) + 1u;
        if (!e->kind[i])
            for (uint32_t d = (o + 3u) & ~3u; d + 4u <= o + len; d += 4u) {
                uint32_t v, off; memcpy(&v, e->byte + bo + (d - o), 4);
                const uint8_t k = s1_kind(v, &off);
                if (k == 0xFFu) { M6_BAD(6); break; }
                if (!k) continue;
                if (e->nrel == M6_REL) { M6_BAD(4); break; }
                e->rel[e->nrel].zo = (uint16_t)d; e->rel[e->nrel].k = k; e->nrel++;
                memcpy(e->byte + bo + (d - o), &off, 4);
            }
        bo += len;
    }
    /* registers: written ones, their kinds */
    e->rw = 2u;                                /* ecx: an input (the key), its value the same either way */
    if (q.r[0] != S_EAX) e->rw |= 1u;
    if (q.r[2] != S_EDX) e->rw |= 4u;
    for (int i = 0; i < 3 && ok; ++i) { e->rk[i] = s1_kind(q.r[i], &e->r[i]); if (e->rk[i] == 0xFFu) M6_BAD(6); }
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) {
        uint32_t u; memcpy(&u, &q.xmm[i][j], 4);
        if (u != S_XMM + (uint32_t)(i * 4 + j)) e->xw |= 1u << (i * 4 + j);
    }
    memcpy(e->xmm, q.xmm, sizeof e->xmm);
    for (int k = 0; k < 8; ++k) {
        const uint32_t sl = (fsp0 + (uint32_t)k) & 7u; uint64_t u; memcpy(&u, &q.st[sl], 8);
        if (u != S_ST + sl) e->stw |= (uint8_t)(1u << k);
        e->st[k] = q.st[sl];
    }
    e->fspd = (uint8_t)((q.fsp - fsp0) & 7u); e->fsw = q.fsw; e->fsww = q.fsw != S_FSW;
    e->f[0] = q.f_kind; e->f[1] = q.f_op1; e->f[2] = q.f_op2; e->f[3] = q.f_res; e->f[4] = q.f_bits;
    e->f[5] = q.f_cf_override; e->f[6] = q.f_cf; e->f[7] = q.f_of_override; e->f[8] = q.f_of;
    e->fw = 0;
    for (int i = 0; i < 9; ++i) if (e->f[i] != S_F + (uint32_t)i) e->fw |= (uint16_t)(1u << i);
    {   /* written lazy-flag fields as values: one holding a stage-1 address would differ on the game thread (the flags
         * are dead at 0x28670's four call sites - comiss next - but a sub-shape caller's could read them) */
        uint32_t off;
        for (int i = 1; i <= 3 && ok; ++i) if ((e->fw >> i & 1u) && s1_kind(e->f[i], &off)) M6_BAD(7);
    }
#undef M6_BAD
    e->ok = (uint8_t)ok;
    if (!ok) { dpl_m6_stats[DPL_M6S_UNUSABLE]++; if (!s_why) s_why = why; }
    dpl_m6_stats[DPL_M6S_MADE]++;
    s_made++;
    __atomic_store_n(&s_pub, s_made, __ATOMIC_RELEASE);
    return 1;
}

/* one substep's stage 1 on the job's zone z at Z (its inputs: s_world, the published state) */
static void s1_substep(xctx *wc, dpl_pm_zone *z, uint32_t Z)
{
    z->undo_n = 0; z->undo_full = 0;
    const uint32_t world = s_world, cb = gr32(world + 0x210u);
    const uint32_t list = gr32(LISTP), nrec = list ? gr32(list + 0x28u) : 0u;
    if (!cb || !gr32(world + 0x214u) || !list || nrec > M6_MAXREC) {
        if (cb) { dpl_m6_stats[DPL_M6S_STOPS]++; if (nrec > M6_MAXREC && !s_stop_why) s_stop_why = 3; }
        goto out;
    }
    {   /* the private copies: the list (its entries pointing at the copied records) and the records */
        uint8_t buf[0x60];
        x_guest_read(buf, list, 0x2C); x_guest_write(Z + Z_LIST, buf, 0x2C);
        memcpy(s_src_list, buf, 0x2C);
        for (uint32_t i = 0; i < nrec; ++i) {
            x_guest_read(buf, gr32(list + 4u + 4u * i), 0x60);
            memcpy(s_src_rec[i], buf, 0x60);
            x_guest_write(Z + Z_REC + 0x60u * i, buf, 0x60);
            gw32(Z + Z_LIST + 4u + 4u * i, Z + Z_REC + 0x60u * i);
        }
    }
    {
        const uint32_t o = gr32(world + 0x1FCu), bl = gr32(o + 8u), end = gr32(bl + 0x10u), tb = gr32(TYPES);
        static const uint32_t rets[4] = { 0x286A9u, 0x286CBu, 0x286EDu, 0x28718u };   /* 0x28670's call sites */
        for (uint32_t p = gr32(bl + 0x24u); p != end; p += 4u) {
            if (__atomic_load_n(&s_cancel, __ATOMIC_ACQUIRE)) { dpl_m6_stats[DPL_M6S_STOPS]++; goto out; }
            const uint32_t b = gr32(p);
            if (!gr32(tb + 0x21Cu + (gr32(b + 0x70u) << 6))) continue;
            const int f = s1_f399a0(b + 0x80u);
            if (f < 0) { dpl_m6_stats[DPL_M6S_STOPS]++; if (!s_stop_why) s_stop_why = 2; goto out; }
            if (f || !gr32(b + 0xCu)) continue;
            float pt[4]; x_guest_read(pt, b + 0x60u, 16);
            const float lim = grf(b + 0x54u);
            for (int k = 0; k < 4; ++k) {
                if (k == 1) pt[0] = grf(b + 0x50u);
                if (k == 2) pt[2] = grf(b + 0x58u);
                if (k == 3) pt[0] = grf(b + 0x60u);
                if (!s1_query(wc, z, b, cb, rets[k], pt, lim, list, nrec)) {
                    dpl_m6_stats[DPL_M6S_STOPS]++; if (!s_stop_why) s_stop_why = 1; goto out;
                }
                if (grf(Z + Z_RES + 0x14u) > lim) break;   /* 0x28670: comiss ja -> 5 (the sub-shapes next) */
            }
        }
    }
out:
    __atomic_store_n(&s_done, 1, __ATOMIC_RELEASE);
}

void dpl_m6_stage1(xctx *wc)
{
    dpl_pm_zone *const z = &dpl_pm_zones[wc->par & 3u];
    const dpl_pm_zone saved = *z;
    static uint8_t bits[Z_N / 8u + 1u], undo[64];
    const uint32_t Z = (wc->r[4] - 0x1000u - Z_N) & ~0xFu;
    s_z = Z;
    z->lo = Z; z->n = Z_N; z->bits = bits; z->undo = undo; z->undo_n = 0; z->undo_cap = sizeof undo; z->undo_full = 0;
    if (!m6_stepjob()) { s1_substep(wc, z, Z); *z = saved; return; }   /* v2 / inline: this substep only */
    /* v3: every substep of this world step, as the game thread publishes them, until it says exit */
    uint32_t idle = 0;
    for (;;) {
        uint32_t v = __atomic_load_n(&s_slot, __ATOMIC_ACQUIRE);
        if ((v & 3u) == SL_PUB) {
            if (!__atomic_compare_exchange_n(&s_slot, &v, (v & ~3u) | SL_BUSY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
            const uint64_t t0 = M6_CLOCK(), d = t0 - s_t_pub;
            dpl_m6_tim.claimed++; dpl_m6_tim.delay += d;
            if (d > dpl_m6_tim.delay_max) dpl_m6_tim.delay_max = d;
            s1_substep(wc, z, Z);
            dpl_m6_tim.s1 += M6_CLOCK() - t0;
            __atomic_store_n(&s_slot, (v & ~3u) | SL_IDLE, __ATOMIC_RELEASE);
            idle = 0;
            continue;
        }
        if (__atomic_load_n(&s_exit, __ATOMIC_ACQUIRE)) break;   /* (after any published substep: the slot first) */
        if (++idle > (1u << 26)) { dpl_m6_tim.watchdog++; break; }   /* no exit and no substep: never hold the worker */
        if (dpl_m6_relax) dpl_m6_relax();
    }
    *z = saved;
}

/* the [fail] lines, each once a run, written from the game thread (dpl_m6_end, dpl_m6_take) through the port's logger */
static const char *const s_why_text[9] = { "", "a store outside its zone", "a callee-saved register, esp or the x87 top "
    "changed", "the result slot not the result block", "a run / byte / address table overflow", "a store outside the stack "
    "window, the result block and the records' cursor bytes", "a stage-1 address of no known kind", "lazy flags holding a "
    "stage-1 address", "a second run from another poisoned state differed: the query read state outside its key" };
static const char *const s_stop_text[4] = { "", "the entry table full (128 a substep)", "0x399A0 jumped to an unknown "
    "target", "more than 16 grid records" };
/* v3: stop whatever runs (a run cut short, a mode change outside a world step): the job told to exit and joined */
void dpl_m6_stop(void)
{
    __atomic_store_n(&s_cancel, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_exit, 1, __ATOMIC_RELEASE);
    if (s_job && dpl_m6_join) dpl_m6_join();
    s_job = 0; s_started = 0; dpl_m6_q_on = 0;
    __atomic_store_n(&s_slot, s_seq << 2 | SL_IDLE, __ATOMIC_RELEASE);
}

/* v3 item 4: the timing line - the counters since `before` (NULL: since the start) */
void dpl_m6_timing_line(char *out, unsigned n, const dpl_m6_timing *now, const dpl_m6_timing *b)
{
    static const dpl_m6_timing zero;
    if (!b) b = &zero;
    const uint32_t cl = now->claimed - b->claimed;
    int k = snprintf(out, n, "[m6] timing: steps %u, starts %u, refused %u, substeps taken %u / skipped %u; delay to the "
                     "take %llu avg, %llu max; stage 1 %llu avg a substep; end wait %llu total; hits / queries by position",
                     now->steps - b->steps, now->starts - b->starts, now->refused - b->refused, cl, now->skipped - b->skipped,
                     (unsigned long long)(cl ? (now->delay - b->delay) / cl : 0u), (unsigned long long)now->delay_max,
                     (unsigned long long)(cl ? (now->s1 - b->s1) / cl : 0u), (unsigned long long)(now->end_wait - b->end_wait));
    static const char *const pn[DPL_M6_POS] = { "0-3", "4-7", "8-15", "16+" };
    for (unsigned i = 0; i < DPL_M6_POS && k > 0 && (unsigned)k < n; ++i)
        k += snprintf(out + k, n - (unsigned)k, " %s %u/%u", pn[i], now->pos_hit[i] - b->pos_hit[i], now->pos_q[i] - b->pos_q[i]);
    if (now->watchdog != b->watchdog && k > 0 && (unsigned)k < n)
        snprintf(out + k, n - (unsigned)k, "; [fail] watchdog exits %u", now->watchdog - b->watchdog);
}
/* the 5 s log on the Vita (the game thread, at a ground phase's end); delay_max restarts each line */
static void m6_timing_log(void)
{
#if defined(__vita__) && !defined(XH_HARNESS)
    static uint64_t next; static dpl_m6_timing last;
    const uint64_t now = M6_CLOCK();
    if (!dpl_m6_log || now < next) return;
    if (next) { char line[400]; dpl_m6_timing_line(line, sizeof line, &dpl_m6_tim, &last); dpl_m6_log(line); }
    next = now + 5000000u; last = dpl_m6_tim; dpl_m6_tim.delay_max = 0; last.delay_max = 0;
#endif
}
static void m6_log_once(unsigned bit, const char *what, const char *detail)
{
    static unsigned logged;
    if (logged & bit) return;
    logged |= bit;
    if (!dpl_m6_log) return;
    char line[200];
    snprintf(line, sizeof line, "[fail] [m6] %s: %s", what, detail);
    dpl_m6_log(line);
}

void dpl_m6_at(xctx *c, int k)
{
    if (k != dpl_m6_s1_at || s_started || c->par) return;   /* (a part running the step - a whole-step job - starts nothing) */
    if (!dpl_m6_start) return;
    s_world = c->r[6]; s_fcw = c->fcw; s_df = c->df;
    s_made = s_next = 0; s_done = 0; s_qi = 0;
    __atomic_store_n(&s_pub, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_cancel, 0, __ATOMIC_RELEASE);
    s_started = 1;
    dpl_m6_q_on = 1;
    dpl_m6_stats[DPL_M6S_SUBSTEPS]++;
    if (!m6_stepjob()) {                       /* v2 / inline: a job a substep */
        if (dpl_m6_start(c)) { dpl_m6_tim.starts++; s_job = 1; } else dpl_m6_tim.refused++;
        return;
    }
    /* v3: publish this substep (its inputs above, then the sequence); the world step's first substep starts the job */
    s_t_pub = M6_CLOCK();
    __atomic_store_n(&s_slot, (++s_seq << 2) | SL_PUB, __ATOMIC_RELEASE);
    if (!s_job) {
        __atomic_store_n(&s_exit, 0, __ATOMIC_RELEASE);
        if (dpl_m6_start(c)) { s_job = 2; dpl_m6_tim.starts++; dpl_m6_tim.steps++; }
        else { dpl_m6_tim.refused++; __atomic_store_n(&s_slot, s_seq << 2 | SL_IDLE, __ATOMIC_RELEASE); }
    }
}

/* v3: the ground phase's end with a job a world step - this substep back from the job (never taken: skipped; taken:
 * stopped by the cancel), and at the world step's last substep the job told to exit and joined */
static void m6_end_step(xctx *c, int last)
{
    const uint64_t t0 = M6_CLOCK();
    for (;;) {
        uint32_t v = __atomic_load_n(&s_slot, __ATOMIC_ACQUIRE);
        if ((v & 3u) == SL_PUB) {
            if (__atomic_compare_exchange_n(&s_slot, &v, (v & ~3u) | SL_IDLE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { dpl_m6_tim.skipped++; break; }
            continue;
        }
        if ((v & 3u) == SL_IDLE) break;
    }
    if (last || c->r[3] <= 1u) {               /* ebx: the substeps left with this one (0x146BC's dec, then jne) */
        __atomic_store_n(&s_exit, 1, __ATOMIC_RELEASE);
        if (dpl_m6_join) dpl_m6_join();
        s_job = 0;
    }
    dpl_m6_tim.end_wait += M6_CLOCK() - t0;
}

void dpl_m6_end(xctx *c)
{
    if (c->par) return;                        /* (only the game thread's step started it) */
    __atomic_store_n(&s_cancel, 1, __ATOMIC_RELEASE);
    if (s_job == 2) m6_end_step(c, !m6_stepjob());   /* (the job's own mode: a switch changed mid-step ends it now) */
    else if (s_job) {                          /* v2: only a job that started (v3: not someone else's on that worker) */
        const uint64_t t0 = M6_CLOCK();
        if (dpl_m6_join) dpl_m6_join();
        s_job = 0;
        dpl_m6_tim.end_wait += M6_CLOCK() - t0;
    }
    m6_timing_log();
    const uint32_t n = __atomic_load_n(&s_pub, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; ++i) if (s_q[i].ok != 2u) dpl_m6_stats[DPL_M6S_UNUSED]++;   /* (2: taken) */
    if (s_why) { m6_log_once(1u, "stage 1 made an unusable entry (its query ran on core 0)", s_why_text[s_why < 9 ? s_why : 0]); s_why = 0; }
    if (s_stop_why) { m6_log_once(2u << s_stop_why, "stage 1 stopped early (the rest ran on core 0)", s_stop_text[s_stop_why & 3]); s_stop_why = 0; }
    dpl_m6_q_on = 0;
    s_started = 0;
}

static int s2_match(const m6_entry *e, const xctx *c, uint32_t e0, const uint32_t pt[3], uint32_t list, uint32_t nrec,
                    int *ctx)
{
    if (e->ok != 1u || e->ecx != c->r[1] || memcmp(e->pt, pt, 12) || e->list != list || e->nrec != nrec) return 0;
    const uint32_t v[6] = { c->r[3], c->r[7], c->r[6], c->r[5], gr32(e0 + 4u), gr32(e0 + 8u) };
    for (int i = 0; i < 6; ++i) {
        const uint32_t w = (e->cxrel >> i & 1u) ? v[i] - e0 : v[i];
        if (w != e->cx[i] && !M6_MUT(4)) { *ctx = 1; return 0; }
    }
    if (e->fcw != c->fcw) { *ctx = 1; return 0; }
    return 1;
}

static void s2_replay(xctx *c, const m6_entry *e, uint32_t e0, uint32_t list)
{
    const uint32_t win = e0 - Z_E;             /* the zone's stack window at the game thread's esp */
    uint32_t bo = 0;
    for (uint32_t i = 0; i < e->nrun; ++i) {
        const uint32_t o = e->run[i] >> 16, len = (e->run[i] & 0xFFFFu) + 1u;
        const uint8_t k = e->kind[i];
        uint32_t dst;
        if (k == 0) dst = win + o;
        else if (k == 1) { dst = RESULT + (o - Z_RES); if (M6_MUT(6)) { bo += len; continue; } }
        else { const uint32_t r = k - 2u; dst = gr32(list + 4u + 4u * r) + (o - Z_REC - 0x60u * r); if (M6_MUT(2)) { bo += len; continue; } }
        x_guest_write(dst, e->byte + bo, len);
        bo += len;
    }
    for (uint32_t i = 0; i < e->nrel; ++i) {   /* the dwords holding addresses, mapped */
        uint32_t bo2 = 0, off = 0;
        for (uint32_t j = 0; j < e->nrun; ++j) {   /* (the dword's place in the bytes) */
            const uint32_t o = e->run[j] >> 16, len = (e->run[j] & 0xFFFFu) + 1u;
            if (!e->kind[j] && e->rel[i].zo >= o && e->rel[i].zo + 4u <= o + len) { memcpy(&off, e->byte + bo2 + (e->rel[i].zo - o), 4); break; }
            bo2 += len;
        }
        const uint32_t v = M6_MUT(1) && e->rel[i].k == 1 ? off : s2_map(e->rel[i].k, off, e0, list);
        gw32(win + e->rel[i].zo, v);
    }
    for (int i = 0; i < 3; ++i) if ((e->rw >> i & 1u) && !M6_MUT(5)) c->r[i] = s2_map(e->rk[i], e->r[i], e0, list);
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) if ((e->xw >> (i * 4 + j) & 1u) || M6_MUT(3)) c->xmm[i][j] = e->xmm[i][j];
    {   const uint32_t f0 = c->fsp;
        for (int k = 0; k < 8; ++k) if (e->stw >> k & 1u) c->st[(f0 + (uint32_t)k) & 7u] = e->st[k];
        c->fsp = (f0 + e->fspd) & 7u; if (e->fsww || M6_MUT(7)) c->fsw = e->fsw; }
    if (e->fw) {                               /* (the typed query leaves the flags alone: fw is 0 on every fixture) */
        uint32_t *const f[9] = { &c->f_kind, &c->f_op1, &c->f_op2, &c->f_res, &c->f_bits, &c->f_cf_override, &c->f_cf,
                                 &c->f_of_override, &c->f_of };
        for (int i = 0; i < 9; ++i) if (e->fw >> i & 1u) *f[i] = e->f[i];
    }
    c->r[4] = e0 + 12u;                       /* past the return address and the query's ret 8 */
}

/* dpl_m6_verify: the state a query can change - the registers, the stack [esp - 0x140, esp + 0x40), the result block,
 * the records' cursor bytes */
typedef struct { xctx c; uint8_t stk[Z_RES], res[0x28], rec[M6_MAXREC][M6_RECW_HI - M6_RECW_LO]; } m6_state;
static void st_save(m6_state *s, const xctx *c, uint32_t e0, uint32_t list, uint32_t nrec)
{
    s->c = *c;
    x_guest_read(s->stk, e0 - Z_E, Z_RES);
    x_guest_read(s->res, RESULT, 0x28);
    for (uint32_t r = 0; r < nrec; ++r) x_guest_read(s->rec[r], gr32(list + 4u + 4u * r) + M6_RECW_LO, M6_RECW_HI - M6_RECW_LO);
}
static void st_load(const m6_state *s, xctx *c, uint32_t e0, uint32_t list, uint32_t nrec)
{
    *c = s->c;
    x_guest_write(e0 - Z_E, s->stk, Z_RES);
    x_guest_write(RESULT, s->res, 0x28);
    for (uint32_t r = 0; r < nrec; ++r) x_guest_write(gr32(list + 4u + 4u * r) + M6_RECW_LO, s->rec[r], M6_RECW_HI - M6_RECW_LO);
}
/* 0 the same, else the first part that differs (dpl_m6_bad_names) */
static int st_diff(const m6_state *a, const m6_state *b, uint32_t nrec)
{
    if (memcmp(a->stk, b->stk, sizeof a->stk)) return 1;
    if (memcmp(a->res, b->res, sizeof a->res)) return 2;
    for (uint32_t r = 0; r < nrec; ++r) if (memcmp(a->rec[r], b->rec[r], sizeof a->rec[r])) return 3;
    if (memcmp(a->c.r, b->c.r, sizeof a->c.r)) return 4;
    if (memcmp(a->c.xmm, b->c.xmm, sizeof a->c.xmm)) return 5;
    if (a->c.fsp != b->c.fsp || memcmp(a->c.st, b->c.st, sizeof a->c.st)) return 6;
    if (a->c.fsw != b->c.fsw) return 7;
    /* (not the lazy flags: the typed rows never write them - ssa.py's convention, which the harness does not compare
     * at a row's exit - while the lift does, through its 0x18BC00 lift; they are dead at 0x28670's four call sites,
     * where comiss follows. The replay leaves them as the typed query does: stage 1's copy wrote none, fw = 0.) */
    return 0;
}
int dpl_m6_bad_what;                           /* the first verify difference: 1 stack .. 7 fsw (dpl_m6_bad_names) */
const char *const dpl_m6_bad_names[9] = { "-", "stack", "result", "records", "registers", "xmm", "x87", "fsw", "-" };
/* a verify difference in detail, for the [fail] line: every part that differs (bit d - 1 for st_diff's d), and in the
 * stack window the differing bytes, the first one's offset from esp, its dword in the real / replayed / previous state,
 * and whether the replay wrote that byte */
static void st_detail(char *out, size_t n, const m6_state *pre, const m6_state *real, const m6_state *rep,
                      const m6_entry *e, uint32_t nrec)
{
    unsigned mask = 0;
    if (memcmp(real->stk, rep->stk, sizeof real->stk)) mask |= 1u;
    if (memcmp(real->res, rep->res, sizeof real->res)) mask |= 2u;
    for (uint32_t r = 0; r < nrec; ++r) if (memcmp(real->rec[r], rep->rec[r], sizeof real->rec[r])) mask |= 4u;
    if (memcmp(real->c.r, rep->c.r, sizeof real->c.r)) mask |= 8u;
    if (memcmp(real->c.xmm, rep->c.xmm, sizeof real->c.xmm)) mask |= 16u;
    if (real->c.fsp != rep->c.fsp || memcmp(real->c.st, rep->c.st, sizeof real->c.st)) mask |= 32u;
    if (real->c.fsw != rep->c.fsw) mask |= 64u;
    int first = -1, nb = 0;
    for (int k = 0; k < (int)sizeof real->stk; ++k) if (real->stk[k] != rep->stk[k]) { if (first < 0) first = k; ++nb; }
    int wrote = 0;                             /* did the entry's runs cover the first differing byte? */
    for (uint32_t i = 0; first >= 0 && i < e->nrun; ++i) {
        const uint32_t o = e->run[i] >> 16, len = (e->run[i] & 0xFFFFu) + 1u;
        if (!e->kind[i] && (uint32_t)first >= o && (uint32_t)first < o + len) wrote = 1;
    }
    uint32_t vr = 0, vp = 0, vq = 0;
    if (first >= 0) {
        const int d = first & ~3;
        memcpy(&vr, real->stk + d, 4); memcpy(&vp, rep->stk + d, 4); memcpy(&vq, pre->stk + d, 4);
    }
    snprintf(out, n, "parts 0x%02X; stack: %d bytes differ, the first at esp%+d: real %08X replay %08X before %08X, "
             "replay %s it; entry runs %u rel %u, nrec %u", mask, nb, first - (int)Z_E, vr, vp, vq,
             wrote ? "wrote" : "did not write", e->nrun, e->nrel, nrec);
}

int dpl_m6_take(xctx *c)
{
    if (c->par) return 0;                      /* only the game thread (a part never consumes) */
    const uint32_t e0 = c->r[4];
    const uint32_t list = gr32(LISTP), nrec = list ? gr32(list + 0x28u) : 0u;
    uint32_t pt[3]; x_guest_read(pt, gr32(e0 + 4u), 12);
    dpl_m6_stats[DPL_M6S_QUERIES]++;
    const unsigned pos = s_qi < 4u ? 0u : s_qi < 8u ? 1u : s_qi < 16u ? 2u : 3u;
    s_qi++; dpl_m6_tim.pos_q[pos]++;
    const uint32_t npub = __atomic_load_n(&s_pub, __ATOMIC_ACQUIRE);
    m6_entry *e = NULL;
    int ctx = 0;
    if (s_next >= npub && !__atomic_load_n(&s_done, __ATOMIC_ACQUIRE)) {
        s_next++;                              /* not made yet: this one here, its entry skipped */
        dpl_m6_stats[DPL_M6S_NOT_READY]++;
        return 0;
    }
    const uint32_t at = s_next;
    int searched = 0;                          /* (the entry found by the search, not the next in order) */
    if (s_next < npub && s2_match(&s_q[s_next], c, e0, pt, list, nrec, &ctx)) e = &s_q[s_next++];
    else for (uint32_t i = 0; i < npub && !e; ++i) if (s2_match(&s_q[i], c, e0, pt, list, nrec, &ctx)) { e = &s_q[i]; searched = 1; }
    if (!e) { dpl_m6_stats[ctx ? DPL_M6S_CTX : DPL_M6S_MISSES]++; return 0; }
    {   /* the entry's inputs that its key does not cover: the list and the records it walked, outside the cursor bytes
         * (+8 .. +0x23, which every query writes before it reads them), as stage 1 copied them. A change since - by a
         * writer between the substep's start and the ground phase - makes it a miss: the query runs */
        uint8_t now[0x60];
        int same = 1;
        x_guest_read(now, list, 0x2C);
        if (memcmp(now, s_src_list, 0x2C)) same = 0;
        for (uint32_t r = 0; r < nrec && same; ++r) {
            if (!(e->recm >> r & 1u)) continue;
            x_guest_read(now, gr32(list + 4u + 4u * r), 0x60);
            if (memcmp(now, s_src_rec[r], M6_RECW_LO) || memcmp(now + M6_RECW_HI, s_src_rec[r] + M6_RECW_HI, 0x60 - M6_RECW_HI)) same = 0;
        }
        if (!same) {
            dpl_m6_stats[DPL_M6S_STALE]++;
            m6_log_once(0x200u, "an entry's grid list or records changed since stage 1 copied them (its query ran)", "stale");
            return 0;
        }
    }
    e->ok = 2u;                                /* taken */
    dpl_m6_stats[DPL_M6S_HITS]++; dpl_m6_tim.pos_hit[pos]++;
    if (!dpl_m6_verify) { s2_replay(c, e, e0, list); return 1; }
    /* verify: the real query from the same state, then the replay from it; a difference keeps the real result */
    static m6_state pre, real, rep;
#if defined(XH_HARNESS)
    if (dpl_m6_vpoison) {   /* the harness's hidden-input stress: the inputs outside the key and the context poisoned in
                               the state both the real query and the replay start from (eax, edx, the SSE lanes, the x87
                               slots, the dead stack below esp) - a dependence on any of them shows as a difference */
        static uint32_t s = 0x2545F491u;
        uint32_t buf[(Z_E + 0x100u) / 4u];
        for (uint32_t i = 0; i < sizeof buf / 4u; ++i) { s = s * 1664525u + 1013904223u; buf[i] = s; }
        x_guest_write(e0 - Z_E - 0x100u, buf, sizeof buf);
        s = s * 1664525u + 1013904223u; c->r[0] = s; s = s * 1664525u + 1013904223u; c->r[2] = s;
        for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) {
            s = s * 1664525u + 1013904223u; c->xmm[i][j] = (float)(int32_t)(s >> 8) / 65536.0f;
        }
        for (int k = 0; k < 8; ++k) { s = s * 1664525u + 1013904223u; c->st[k] = (double)(int32_t)s / 4096.0; }
    }
#endif
    st_save(&pre, c, e0, list, nrec);
    XV_HLE_CALL(0x18BDE0u, xv_hle_DplWorldQuery);
    st_save(&real, c, e0, list, nrec);
    st_load(&pre, c, e0, list, nrec);
    s2_replay(c, e, e0, list);
    st_save(&rep, c, e0, list, nrec);
    dpl_m6_stats[DPL_M6S_VERIFIED]++;
    const int d = st_diff(&real, &rep, nrec);
    if (d) {
        dpl_m6_stats[DPL_M6S_VERIFY_BAD]++;
        if (!dpl_m6_bad_what) dpl_m6_bad_what = d;
        static unsigned nlog;                  /* the first 4 in detail, each (they differ in what they show) */
        if (nlog < 4u && dpl_m6_log) {
            char det[240], line[640];
            st_detail(det, sizeof det, &pre, &real, &rep, e, nrec);
            snprintf(line, sizeof line, "[fail] [m6] a replay differed from the real query (the real result kept; "
                     "dpl_m6_verify): %s (%s); entry %u of %u, %s (the next in order: %u), caller ret %08X, point %08X %08X %08X",
                     dpl_m6_bad_names[d], det, (unsigned)(e - s_q), npub, searched ? "found by the search" : "in order",
                     at, gr32(e0 + 0x18u), pt[0], pt[1], pt[2]);
            dpl_m6_log(line);
            ++nlog;
        }
        st_load(&real, c, e0, list, nrec);
#if defined(XH_HARNESS)
        if (dpl_m6_bad_hook) dpl_m6_bad_hook();
#endif
    }
    return 1;
}
