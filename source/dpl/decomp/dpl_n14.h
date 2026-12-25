/* dpl_n14.h - N14: DrawConstants' matrix product (0x276DF7 at 0x2689AB) computed on the render thread from recorded
 * operands (results/n14_interface_v2_1117.md; the switch dpl_matdefer, default 0, menu MATRICES ON RENDER THREAD).
 *
 * The draw path (src/dpl_drawconst_hle.c), switch on: instead of computing W = M x V, it records the operand VALUES in a
 * token (src/dpl_material_n14_hle.c: ONE process-wide table, one slot per value store) and writes a 16-word mark where
 * W would go (the frame's P+0x80); SetMatrix(+0xC) copies the mark into the effect's value store as it would copy W. The
 * commit (src/dpl_effect_hle.c DplEffectCommit) finds the mark at the entry's value pointer and makes the SAME
 * vertex-constant HLE call as before, with dpl_n14_pend = { its context, the slot, the value pointer, the token } set
 * around it: the port's handler then takes the first rows from the token, and the render thread evaluates it (dpl_mm44
 * + dpl_n14_finite, under the token's FPSCR) when it applies the draw's constants. The GPU gets the same bits; the mark
 * sits in the frame and the value store where W was (N14's C3 bytes, proven unread by the poison test H3).
 *
 * THREADS (the Port's review, xita_retail/research/n14_port_review_1117/threads/V_answer.txt): captures and commits run
 * only inside the draw passes, ONE WRITER AT A TIME, ordered by the hand-off joins - dpl_region (drawpasses 3), the
 * render thread (drawpasses 1 / 2), or core 0 (drawpasses 0, and in 1-3 for menu, pause, loading, hold and
 * failed-prepare frames). The writer can change between regions, so a mark may be uploaded by a later pass on another
 * thread (a LATE MARK: 0x264B80's dirty-all, an owner-skipped commit, the model-setup commit). Hence ONE table and ONE
 * pending pair, no lock and no thread-local storage; the writer's context is kept for the detectors only.
 *
 * SNAPSHOTS: a DPLSNAP1 fixture taken with the switch on holds marks but not the table; its first uploads of those
 * value stores count stale (and upload zeros). Take fixtures with the switch off.
 *
 * Every declaration here is plain (no weak references); src/dpl_material_n14_hle.c is in every build
 * (harness/area_extras.txt "*"). */
#ifndef DPL_N14_H
#define DPL_N14_H
#include <stdint.h>
#include <math.h>
#include "xv_x86rt.h"
#include "dpl_mm44.h"

/* the token: the operands of one deferred product, as values (host memory only) */
typedef struct dpl_n14_tok {
    uint32_t dst;                /* the guest value store it belongs to (the table's key) */
    uint32_t gen;                /* 1..DPL_N14_GEN_MAX, bumped at each capture into this slot; the mark carries it */
    uint32_t fpscr;              /* the capturing thread's FPSCR & DPL_N14_FPSCR_CTL (0 on the host) */
    uint32_t kind;               /* 0: the 0x276DF7 product R = a x b */
    uint32_t pass;               /* dpl_n14_pass at capture: the detectors only */
    uint32_t rsv;
    const xctx *writer;          /* the capturing context: the detectors only */
    float a[16], b[16];          /* A = DrawConstants' M (its frame P+0x40), B = the view's +0x120: values at capture */
} dpl_n14_tok;

#define DPL_N14_FPSCR_CTL 0x07C00000u   /* AHP, DN, FZ, RMode: the control bits the evaluation copies */
#define DPL_N14_SLOTS     64u           /* the table (H0b: 6-11 value stores a run) */
#define DPL_N14_GEN_MAX   0x003FFFFFu   /* generations wrap 1..this (a signalling-NaN payload) */

/* the mark: 16 signalling NaNs (exponent all ones, quiet bit clear, payload nonzero), so a mark uploaded as values
 * becomes 16 zeros (dpl_vs_constants makes uploads finite). Words 0..13 are fixed (no arithmetic produces them; none of
 * them in the image as a 4-byte value at any byte offset); word 14 = DPL_N14_W14 | slot; word 15 = DPL_N14_W15 | the
 * slot's generation. Moved only by integer copies on its way: the frame store here, then SetMatrix (the original's
 * rep movsd, the lift's x_str_movs memmove / dword loads and stores, the typed core's dword copies): never through x87
 * or SSE arithmetic, which would quiet the NaNs. */
#define DPL_N14_MAGIC_INIT { 0x7F8E1401u, 0xFF8E1538u, 0x7F8E166Fu, 0xFF8E17A6u, 0x7F8E18DDu, 0xFF8E1A14u, 0x7F8E1B4Bu, \
                             0xFF8E1C82u, 0x7F8E1DB9u, 0xFF8E1EF0u, 0x7F8E2027u, 0xFF8E215Eu, 0x7F8E2295u, 0xFF8E23CCu }
#define DPL_N14_W14       0xFFB80000u   /* | slot (0..63) */
#define DPL_N14_W15       0x7F800000u   /* | gen (1..DPL_N14_GEN_MAX) */

extern int dpl_matdefer;                 /* the switch (menu matdefer), default 0 */
extern uint32_t dpl_n14_marks_written;   /* captures since boot, never reset in the port: 0 = the commit's check is free */
/* the pass counter: the port's pass runners bump it at each pass start (region, render-thread region, core-0 inline
 * pass); read by the detectors only (0 throughout in the harness) */
extern uint32_t dpl_n14_pass;
/* cumulative counters (all plain exports). Resolution and its failures:
 *   hits      a mark resolved to its live token (the upload takes the token's rows)
 *   stale     a mark-shaped store naming no live token (slot or generation moved on): NOT resolved (its bytes go up as
 *             before: 16 zeros), [fail] (never expected)
 *   evictions / capture_fail   the table full (a slot taken over / W computed on the draw path, [fail] once)
 * The detectors (counted, never acted on; the device's 5 s line and the harness assert foreign = overlap = 0):
 *   late      the mark's writer is another context, from an older pass: a legal late mark, resolved
 *   foreign   the mark's writer is another context in the SAME pass: [fail], still resolved (the token is valid)
 *   overlap   two contexts inside a capture / a resolution at once: [fail] (the one-writer rule broken) */
extern uint32_t dpl_n14_captures, dpl_n14_hits, dpl_n14_stale, dpl_n14_evictions, dpl_n14_capture_fail;
extern uint32_t dpl_n14_late, dpl_n14_foreign, dpl_n14_overlap;
extern void (*dpl_n14_log)(const char *line);   /* the port's logger: [fail] lines (as dpl_f4_log) */
/* the port's 5 s [n14] line: "[n14] on N captures N hits N late N | stale N foreign N overlap N evictions N capfail N"
 * (captures / hits / late since the last call; after the bar, since boot); returns its length */
int dpl_n14_line(char *out, unsigned cap);

/* the token upload in flight: the commit sets it around the vertex-constant HLE call it makes for a token, and clears
 * it after. ONE pair (one writer at a time): the port's 1Fast / NotInlineFast handlers match it only when c, slot (ecx)
 * and src (edx) all agree - before dpl_vs_constants' garbcheck and dedup (which would see the mark): rows
 * [0, min(dwords / 4, 4)) are the token's evaluation, rows from 4 up (if any) come from src + 64 as before; else as
 * before. A call on another context (another thread's, or one the region guard parks) never matches. */
typedef struct { const xctx *c; uint32_t slot, src; const dpl_n14_tok *tok; } dpl_n14_pend_t;
extern dpl_n14_pend_t dpl_n14_pend;

/* the draw path: record W = a x b's operands for the value store dst (the 64 bytes at guest a and at guest b, read now)
 * and write the 16-word mark at w_at (the frame, where W would go). 0: no slot (the table is full of live marks),
 * nothing written: compute W as before. c: the calling context. */
int dpl_n14_capture(xctx *c, uint32_t dst, uint32_t a, uint32_t b, uint32_t w_at);

/* the commit: the token whose mark is at guest data (the entry's value pointer), else NULL (then the upload goes as
 * before). A mark-shaped store naming no live token is counted (dpl_n14_stale), logged ([fail] n14: stale mark) and not
 * resolved; another context's mark is resolved and counted (late / foreign). */
const dpl_n14_tok *dpl_n14_lookup(xctx *c, uint32_t data);
/* the live token for dst, else NULL (the harness's poison runs map value stores to tokens through it) */
const dpl_n14_tok *dpl_n14_table_find(uint32_t dst);
/* empties the table and the pending pair and zeroes dpl_n14_marks_written (the harness at each case and run start: a
 * case's fresh memory holds no mark; never called in the port, where marks_written stays set once any capture was made) */
void dpl_n14_reset(void);

/* the upload's values: what dpl_vs_constants does to every upload (a NaN or an infinity becomes 0). The render thread's
 * evaluator: dpl_mm44(R, ..., t->a, t->b), its garbcheck on the raw R, then dpl_n14_finite(R), all under t->fpscr's
 * control bits (FPSCR set and restored around it by its caller); the harness: dpl_n14_eval. */
static inline __attribute__((always_inline)) void dpl_n14_finite(float v[16])
{
    for (unsigned k = 0; k < 16u; ++k) if (!isfinite(v[k])) v[k] = 0.0f;
}
static inline __attribute__((always_inline)) void dpl_n14_eval(const dpl_n14_tok *t, float out[16])
{
    float t0[4], t1[4];
    dpl_mm44(out, t0, t1, t->a, t->b);
    dpl_n14_finite(out);
}

/* the harness's hooks, NULL in the port:
 *   capture: at each successful capture (the frame's W window w_at and the value store dst: the exemption windows);
 *   poison:  with the mark about to be written; may replace its words (the test's pattern then reaches the frame and,
 *            through SetMatrix, the value store) and write xmm0-5 in c (H3);
 *   lookup:  consulted by dpl_n14_lookup before the mark (a poison run's own value store -> token map, through
 *            dpl_n14_table_find);
 *   upload:  called by the commit right before a token's HLE call (H1's round trip sees the token and the call). */
extern void (*dpl_n14_capture_hook)(xctx *c, uint32_t w_at, uint32_t dst);
#if defined(XH_HARNESS)
extern void (*dpl_n14_poison_hook)(xctx *c, uint32_t mark[16]);
extern const dpl_n14_tok *(*dpl_n14_lookup_hook)(uint32_t data);
extern void (*dpl_n14_upload_hook)(uint32_t slot, uint32_t dwords, const dpl_n14_tok *t, uint32_t src, uint32_t ret);
#endif

#endif
