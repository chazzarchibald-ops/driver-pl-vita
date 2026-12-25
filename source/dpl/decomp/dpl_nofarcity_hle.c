/* NO DISTANT CITY (material, 2026-11-03; menu row "nofarcity", default off). NOT EXACT when on: the far city is gone from the picture.
 *
 * The sector manager [0x339A64] (the port's "vehicles") holds the sector FFFEFFFE, mode 1: the far city, about 146 coarse tiles on a grid, walked every frame with no
 * node cull. Setting a tile's taken bit (+0x14, as DplProps0 does) makes every form of the walk skip it (0x18A710 tests it before the part draw).
 * Only that sector is touched: not FFFDFFFD, not the real sectors. A tile with a WORM entry ([0x3287A8]; a mission's way of naming a world object) keeps its bit as it was.
 * Bits the game set are never cleared: p_set holds the ones this file set.
 *
 * Called once a frame first thing in the sector update, on the game thread, while the row is on or its bits are set. Off and none set: not called, nothing changes.
 * On: hidden at the next frame's update. Off: back at the next frame's update. After a mask reset (0x18A960 restart, 0x18A980 load): the probe bit reads clear, set again. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_no_far_city = 0;            /* menu "nofarcity", default off */
int dpl_no_far_city_set = 0;        /* this file's bits are set */
uint32_t dpl_no_far_city_applies, dpl_no_far_city_hidden;   /* for the log */

enum { NF_WORDS = 0x81, NF_KEYS = 16 };
#define NF_ID 0xFFFEFFFEu
#define NF_MODE 1u
static uint32_t nf_sector, nf_header, nf_probe = ~0u;
static uint32_t nf_bits[NF_WORDS];

static uint32_t nf_find(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t w = X_M32(0x00339A64u);
    if (!w) return 0;
    const uint32_t head = w + 0x17C8u;
    uint32_t nd = X_M32(w + 0x17CCu);
    for (unsigned g = 0; g < 32u && nd != head; ++g, nd = X_M32(nd + 4u)) {
        const uint32_t s = nd + 8u;
        if (X_M32(s) == NF_ID && X_M32(s + 0x10u) == NF_MODE) return s;
    }
    return 0;
}

static void nf_clear(xctx *restrict c, uint32_t s)
{
    DPL_LOCAL_BASES(c);
    if (s && s == nf_sector && X_M32(s + 4u) == nf_header)
        for (unsigned i = 0; i < NF_WORDS; ++i) if (nf_bits[i]) { const uint32_t a = s + 0x14u + 4u * i; X_W32(a) = X_M32(a) & ~nf_bits[i]; }
    memset(nf_bits, 0, sizeof nf_bits);
    nf_sector = 0; nf_probe = ~0u;
    dpl_no_far_city_set = 0;
}

void dpl_no_far_city_sweep(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t s = nf_find(c);
    if (!dpl_no_far_city) { nf_clear(c, s); return; }
    if (!s) return;
    const uint32_t h = X_M32(s + 4u);
    if (!h) return;
    if (s == nf_sector && h == nf_header && nf_probe != ~0u && (X_M32(s + 0x14u + 4u * (nf_probe >> 5)) >> (nf_probe & 31u)) & 1u) return;
    memset(nf_bits, 0, sizeof nf_bits);                        /* new, or its mask was reset: nothing of this file's is set */
    /* every instance of the table: this sector's are all in header +12..+14; a mask reset zeroes what we set, so nf_bits starts again */
    uint32_t n = X_M16(h + 0x14u);
    if (n > NF_WORDS * 32u) n = NF_WORDS * 32u;
    uint32_t keys[NF_KEYS], nkeys = 0;
    const uint32_t wt = X_M32(0x003287A8u), wn = wt ? X_M32(wt - 4u) : 0u;
    int full = 0;
    for (uint32_t i = 0; i < wn; ++i) {
        if (X_M32(wt + i * 0x18u + 0x10u) != NF_ID) continue;
        if (nkeys == NF_KEYS) { full = 1; break; }
        keys[nkeys++] = X_M32(wt + i * 0x18u + 0x14u);
    }
    uint32_t set = 0;
    nf_probe = ~0u;
    for (uint32_t i = 0; i < n; ++i) {
        int keyed = 0;
        for (uint32_t k = 0; k < nkeys; ++k) if (keys[k] == i) keyed = 1;
        if (full) for (uint32_t k = 0; k < wn; ++k) if (X_M32(wt + k * 0x18u + 0x10u) == NF_ID && X_M32(wt + k * 0x18u + 0x14u) == i) keyed = 1;
        if (keyed) continue;
        const uint32_t a = s + 0x14u + 4u * (i >> 5), bit = 1u << (i & 31u), v = X_M32(a);
        if (!(v & bit)) { X_W32(a) = v | bit; nf_bits[i >> 5] |= bit; ++set; if (nf_probe == ~0u) nf_probe = i; }
    }
    nf_sector = s; nf_header = h;
    dpl_no_far_city_set = 1;
    ++dpl_no_far_city_applies;
    dpl_no_far_city_hidden += set;
}
