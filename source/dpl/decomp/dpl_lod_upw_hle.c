/* dpl_lod_upw_hle.c - 0x255170, the write into a dynamic-geometry slot's data, as a row that also marks the pages
 * it writes (for the draw-pass offload's staging copies: src/dpl_lod_offload_hle.c prepare_staging copies only what
 * changed since the last hand-off).
 *
 * The dynamic vertex buffers (table [0x3F0CE8]; a slot's buffer record B = [S]: data [B], size [B + 4]) are written
 * only here: 0x26A910 (the append, from the traversal and from the simulation tick) -> 0x26C86C -> 0x255170, its only
 * caller (then 0x255390 mirrors a non-UP slot into its D3D vertex buffer). Measured on vita_2.bin: the slots hold
 * 2.85 MB, of which ~130 KB of pages are written per frame - and prepare copied all of it at every hand-off.
 *
 * ---- 0x00255170: copy into a slot's data ---------------------------------------------------------------------------
 * (the game's instructions are left out here)
 * (forward); eax = 1, ecx = 0, esi / edi as they came (pushed: the dead stack below the return address holds them).
 * dpl_up_dirty: one bit per 4 KB page of 0x80000000..0x8FFFFFFF, set for every page written; prepare clears it. */
#include <stdint.h>
#include "xv_x86rt.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

uint8_t dpl_up_dirty[0x10000u / 8u];    /* pages of 0x80000000..0x8FFFFFFF written since the last prepare */
uint32_t dpl_up_row_seen;               /* the row has run (prepare copies incrementally only once it has) */
/* recchain (2026-10-30, the kubridge plan's K2: S BYTE RANGES) the bytes written since the last prepare, as ranges
 * [lo, hi): each write's range joins the last one when it overlaps it or lies within DPL_UP_GAP bytes of it (the
 * appends run forward, so most writes extend it; a gap's bytes are unwritten, and copying an unwritten byte of an
 * unchanged slot moves what its copy already holds), else a new one; past DPL_UP_RNG ranges dpl_up_rng_over is set
 * and prepare copies the dirty pages as before. prepare reads them and clears them with the page bits. */
enum { DPL_UP_RNG = 1024u, DPL_UP_GAP = 256u };
uint32_t dpl_up_rng[DPL_UP_RNG][2], dpl_up_nrng, dpl_up_rng_over;

static void upw_mark(uint32_t a, uint32_t n)
{
    if (!n || (a & 0xF0000000u) != 0x80000000u) return;
    uint32_t p = (a & 0x0FFFFFFFu) >> 12;
    const uint32_t last = ((a + n - 1u) & 0x0FFFFFFFu) >> 12;
    if (((a + n - 1u) & 0xF0000000u) != 0x80000000u) return;
    for (; p <= last; ++p) dpl_up_dirty[p >> 3] |= (uint8_t)(1u << (p & 7u));
    const uint32_t e = a + n;                /* (S BYTE RANGES, above) */
    if (dpl_up_nrng) {
        uint32_t *const l = dpl_up_rng[dpl_up_nrng - 1u];
        if (a <= l[1] + DPL_UP_GAP && e + DPL_UP_GAP >= l[0]) {
            if (a < l[0]) l[0] = a;
            if (e > l[1]) l[1] = e;
            return;
        }
    }
    if (dpl_up_nrng == DPL_UP_RNG) { dpl_up_rng_over = 1u; return; }
    dpl_up_rng[dpl_up_nrng][0] = a; dpl_up_rng[dpl_up_nrng][1] = e; ++dpl_up_nrng;
}

/* a page of guest memory through its host pointer (as prepare's up_copy): not under the checked build's address
 * policy or a watch, nor while the harness observes reads */
static inline int upw_fast(DPL_BASES_PARAMS, uint32_t a)
{
    DPL_BASES_USED();
#if defined(XV_CHECK_GUEST_ADDRESS)
    if (XV_ADDRESS_NEEDS_POLICY(a, xpt_[a >> 12]) || xv_watch_len) return 0;
#endif
#if defined(XH_HARNESS)
    if (xh_rd_on) return 0;
#endif
    (void)a;
    return 1;
}

void xv_hle_DplUpWrite(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t esp = c->r[4];
    const uint32_t src = X_M32(esp + 4u), off = X_M32(esp + 8u), n = X_M32(esp + 12u);
    uint32_t s = src, d = X_M32(c->r[1]) + off;
    DPL_SW32(esp - 4u) = c->r[6];             
    DPL_SW32(esp - 8u) = c->r[7];             
    upw_mark(d, n);
    dpl_up_row_seen = 1u;
    const uint32_t words = n >> 2;
    if (d + n <= s || s + n <= d) {          /* apart: the copy order does not matter */
        for (uint32_t done = 0; done < n;) {
            uint32_t m = n - done;
            const uint32_t sk = 0x1000u - ((s + done) & 0xFFFu), dk = 0x1000u - ((d + done) & 0xFFFu);
            if (m > sk) m = sk;
            if (m > dk) m = dk;
            if (upw_fast(DPL_BASES, s + done) && upw_fast(DPL_BASES, d + done)) {
                __builtin_memcpy((void *)X_GWN(d + done, m), (const void *)X_G(s + done), m);
            } else {
                uint32_t i = 0;
                for (; i + 4u <= m; i += 4u) X_W32(d + done + i) = X_M32(s + done + i);
                for (; i < m; ++i) X_W8(d + done + i) = X_M8(s + done + i);
            }
            done += m;
        }
    } else {                                  /* overlapping: rep movsd's dwords, then rep movsb's bytes, forward */
        for (uint32_t i = 0; i < words; ++i) X_W32(d + 4u * i) = X_M32(s + 4u * i);
        for (uint32_t i = 0; i < (n & 3u); ++i) X_W8(d + 4u * words + i) = X_M8(s + 4u * words + i);
    }
    c->r[0] = 1u;
    c->r[1] = 0u;
    X_RET(3);
}
