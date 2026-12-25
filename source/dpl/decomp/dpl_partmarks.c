/* dpl_partmarks.c - the part-mode stack marks' helpers (dpl_partmarks.h): the zones, a call's collection of its marked
 * bytes and their application to the real stack, the undo log of its other stores. Compiled normally (no
 * DPL_PART_MARKS): the driver calls these on the game's context; the part-mode copies only mark and log (dpl_guest.h),
 * and call dpl_pm_log_guest. 2026-10-23, material. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "dpl_partmarks.h"

dpl_pm_zone dpl_pm_zones[4];

void dpl_pm_begin(dpl_pm_zone *z)
{
    if (z->n) memset(z->bits, 0, z->n / 8u + 1u);
    z->undo_n = 0;
    z->undo_full = 0;
}

static inline int pm_bit(const dpl_pm_zone *z, uint32_t o) { return z->bits[o >> 3] >> (o & 7u) & 1u; }
int dpl_pm_collect(const dpl_pm_zone *z, dpl_pm_rec *r)
{
    uint32_t o = 0;
    while (o < z->n) {
        if (!(o & 7u) && !z->bits[o >> 3]) { o += 8u; continue; }   /* a byte of bits all clear */
        if (!pm_bit(z, o)) { ++o; continue; }
        uint32_t e = o + 1u;                                          /* a run of marked bytes [o, e) */
        while (e < z->n && pm_bit(z, e)) ++e;
        const uint32_t len = e - o;
        if (r->nrun == r->cap_run || r->cap_byte - r->nbyte < len) return 0;
        r->run[r->nrun++] = o << 16 | (len - 1u);
        x_guest_read(r->byte + r->nbyte, z->lo + o, len);
        r->nbyte += len;
        o = e;
    }
    return 1;
}

void dpl_pm_apply(uint32_t lo, const dpl_pm_rec *r)
{
    uint32_t b = 0;
    for (uint32_t i = 0; i < r->nrun; ++i) {
        const uint32_t o = r->run[i] >> 16, len = (r->run[i] & 0xFFFFu) + 1u;
        x_guest_write(lo + o, r->byte + b, len);
        b += len;
    }
}

void dpl_pm_log_guest(dpl_pm_zone *z, uint32_t a, uint32_t n)
{
    uint8_t *const d = dpl_pm_log_(z, (uintptr_t)a, n, 1u);
    if (d) x_guest_read(d, a, n);
}

int dpl_pm_undo(dpl_pm_zone *z)
{
    while (z->undo_n >= sizeof(dpl_pm_utrail)) {
        dpl_pm_utrail t;
        memcpy(&t, z->undo + z->undo_n - sizeof t, sizeof t);
        const uint32_t n = t.nk >> 1, pad = (n + 7u) & ~7u;
        const uint8_t *const d = z->undo + z->undo_n - sizeof t - pad;
        if (t.nk & 1u) x_guest_write((uint32_t)t.p, d, n);           /* where the runtime stored */
        else memcpy((void *)t.p, d, n);                               /* through the store's own host pointer */
        z->undo_n -= pad + (uint32_t)sizeof t;
    }
    return !z->undo_full;
}
