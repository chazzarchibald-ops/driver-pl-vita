/* dpl_partmarks.h - PART-MODE STACK MARKS (2026-10-23, material; the coordinator's decision for the M1 fork-join parts:
 * the entity loop first, then the traffic agents and the vehicle loop - results/entity_par_design.txt).
 *
 * A part runs a PART-MODE COPY of the typed handlers: the same sources compiled a second time with -DDPL_PART_MARKS
 * (and renamed entry points). In that copy every store into the part's mark zone - its stack below the call it runs -
 * also sets the stored bytes' bits in the zone's bitmap (dpl_guest.h's part-mode section). After each call the driver
 * collects the marked bytes (dpl_pm_collect); at the join it lays them over the real stack in the serial order
 * (dpl_pm_apply): before a serial call that follows them (the stack that call reads stale is then the serial one) and,
 * for the dead stack, at the end. Byte marks: a byte store marks its byte only, so nothing a call did not write is
 * laid over the real stack.
 * Every other store of the copy (outside the zone: the objects the call updates in place) first logs the bytes it
 * overwrites in the zone's undo log, so a driver can take a call back (dpl_pm_undo): a part that meets something it
 * must not run (a call with no part-mode copy) abandons the call, undoes it and leaves it to the serial join.
 * No other object changes: without DPL_PART_MARKS dpl_guest.h neither includes this header nor marks anything.
 *
 * A zone is [lo, lo + n) in guest addresses (the part's own stack), n a multiple of 8 and <= 0x10000 (a run's offset
 * and length are 16 bits each in dpl_pm_rec), bits n / 8 + 1 bytes (one spare
 * byte: a mark at the last byte writes a 16-bit window). The zone of a context is dpl_pm_zones[xctx.par & 3]; n 0 marks
 * nothing (the game's own context, par 0); undo NULL logs nothing. */
#pragma once
#include <stdint.h>
#include <string.h>

typedef struct dpl_pm_zone {
    uint32_t lo, n;          /* the guest range marked */
    uint8_t *bits;           /* a bit per byte of the range (+1 spare byte) */
    uint8_t *undo;           /* the undo log (NULL: none): entries of old bytes, each followed by its dpl_pm_utrail */
    uint32_t undo_n, undo_cap;
    uint32_t undo_full;      /* an entry did not fit since dpl_pm_begin: dpl_pm_undo cannot take the call back */
} dpl_pm_zone;
extern dpl_pm_zone dpl_pm_zones[4];
#define DPL_PM_ZONE(c) (&dpl_pm_zones[(c)->par & 3u])

/* the bytes [a, a + n) of a store: the part inside the zone marked; 1 when all of it is inside */
static inline __attribute__((always_inline)) int dpl_pm_mark(dpl_pm_zone *z, uint32_t a, uint32_t n)
{
    uint32_t o = a - z->lo;
    if (__builtin_expect(o < z->n && n <= 8u && n <= z->n - o, 1)) {
        const uint32_t m = ((1u << n) - 1u) << (o & 7u);      /* n <= 8: at most two bytes of bits */
        z->bits[o >> 3] |= (uint8_t)m;
        z->bits[(o >> 3) + 1u] |= (uint8_t)(m >> 8);
        return 1;
    }
    /* longer, or across a zone end: clipped, byte by byte */
    uint32_t b = a, e = a + n;
    if (e < b) e = 0xFFFFFFFFu;                              /* wraps the address space: up to the top */
    const int inside = o < z->n && n <= z->n - o;
    if (b < z->lo) b = z->lo;
    if (e > z->lo + z->n) e = z->lo + z->n;
    for (uint32_t x = b; x < e; ++x) { const uint32_t q = x - z->lo; z->bits[q >> 3] |= (uint8_t)(1u << (q & 7u)); }
    return inside;
}

/* the undo log: an entry is the old bytes (padded to 8), then this trailer; read backwards from undo_n */
typedef struct { uintptr_t p; uint32_t nk; uint32_t pad; } dpl_pm_utrail;   /* nk: bytes << 1 | 1 for a guest address */
static inline __attribute__((always_inline)) uint8_t *dpl_pm_log_(dpl_pm_zone *z, uintptr_t p, uint32_t n, uint32_t guest)
{
    const uint32_t pad = (n + 7u) & ~7u, need = pad + (uint32_t)sizeof(dpl_pm_utrail);
    if (__builtin_expect(z->undo_cap - z->undo_n < need, 0)) { z->undo_full = 1; return NULL; }
    uint8_t *const d = z->undo + z->undo_n;
    const dpl_pm_utrail t = { p, n << 1 | guest, 0 };
    memcpy(d + pad, &t, sizeof t);
    z->undo_n += need;
    return d;
}
/* a store of n bytes through the host pointer p (the sized stores: X_W*, DPL_SW*, X_GWN), before it is made */
static inline __attribute__((always_inline)) void dpl_pm_store_p(dpl_pm_zone *z, uint32_t a, const void *p, uint32_t n)
{
    if (dpl_pm_mark(z, a, n) || !z->undo) return;
    uint8_t *const d = dpl_pm_log_(z, (uintptr_t)p, n, 0u);
    if (d) memcpy(d, p, n);
}
/* a store of n bytes at guest a that the runtime makes (x_guest_write, the x87 stores, rep movs / stos), before it */
void dpl_pm_log_guest(dpl_pm_zone *z, uint32_t a, uint32_t n);
static inline __attribute__((always_inline)) void dpl_pm_store_g(dpl_pm_zone *z, uint32_t a, uint32_t n)
{
    if (!dpl_pm_mark(z, a, n) && z->undo) dpl_pm_log_guest(z, a, n);
}

/* one call's marked bytes: runs (zone offset << 16 | length - 1, length <= 65536) and the bytes, in a caller's buffers */
typedef struct dpl_pm_rec {
    uint32_t nrun, nbyte;
    uint32_t cap_run, cap_byte;
    uint32_t *run;
    uint8_t *byte;
} dpl_pm_rec;

void dpl_pm_begin(dpl_pm_zone *z);                       /* clear the bits and the undo log: a call starts */
/* the marked bytes of z, read from guest memory at [z->lo, z->lo + z->n) (the part's stack), appended to r;
 * 0 if r's buffers are too small (r is then incomplete: the caller must not use it) */
int dpl_pm_collect(const dpl_pm_zone *z, dpl_pm_rec *r);
/* r's bytes stored at lo + offset (the real stack's zone base), in order */
void dpl_pm_apply(uint32_t lo, const dpl_pm_rec *r);
/* the call's stores outside the zone taken back, newest first (its zone stores are the caller's to discard);
 * 0 when the log overflowed (undo_full): then only the logged ones are */
int dpl_pm_undo(dpl_pm_zone *z);
