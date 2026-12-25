/* dpl_cuttracks_hle.c - MUSIC: RETAIL + CUT TRACKS, the game side (the dev-tools session, 2026-10-26)
 *
 * The row 0x001D7600 -> xv_hle_DplImgFind1D7600 (stack_args 2): the archive index lookup (thiscall, ecx = the file
 * (the game's instructions are left out here)
 * (dpl_imgfindsplit_hle.c, xv_hle_DplT001D7600Timed).
 *
 * int dpl_music_cuttracks = 0: with 0 that is all - the lift's behaviour exactly. With 1, a lookup that MISSES for
 * one of the playlist's free names - the 1978 era's MUSIC\17.XA, MUSIC\44.XA .. MUSIC\48.XA and the 2006 era's
 * MUSIC\93.XA .. MUSIC\96.XA, which retail's archives do not have (the playlist build 0x1166B0 names 01..48 / 49..96
 * regardless, and the player skips a name that does not resolve: devtools_cuttracks.txt) - returns a found entry:
 *   the archive dpl_music_cut_archive (3: D:\DRIVER4.L03, a real file, so the game's CreateFile succeeds),
 *   the byte offset dpl_music_cut_base + slot * 0x800 (0x7F000000 + slot * 2 KB: past every archive's end),
 *   the size 0x00100000 (a placeholder; the stream open does not use it).
 * The port's WMA open recognises offset >= dpl_music_cut_base, takes slot = (offset - base) / 0x800 and plays a
 * prototype track of that slot's era (1978: slot <= 48) from list_combined_music.tsv.
 * The found entry is made as the lift's found path makes one (0x1D763A..): the archive's path string
 * ([fs + archive * 0x104 + 0xE]) copied to the out struct, +0x104 the archive's handle ([fs + 0x1258 + archive * 4]),
 * +0x108 the offset, +0x10C the size; eax = the out struct with al = 1, ecx = the size, edx = the offset, the flags of
 * its last and / shl. Everything else (the stack, the callee-saved registers) is the copy's miss path, which is the
 * found path's up to its exit. A name the index has is never touched (the copy finds it).
 * dpl_music_cut_eras gates each era: a reserved entry must always play. Once CreateFile succeeds the open
 * 0x1D2A70 calls 0x1CF980, which sets the stream state [0x375608] = 2 before the WMA create (0x1CEFC0 -> 0x2B542D);
 * a failed create leaves it at 2 and only a close of an OPEN stream (0x1CF9C0, called when [player+0x38] != 0) or
 * the stream object's destructor clears it - and 0x1D2A70 refuses every open while it is not 0: the music stops
 * for the session. A name that does not resolve fails at CreateFile instead, before the state is touched. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_music_cuttracks = 0;                 /* 1: the free playlist names resolve to the cut-track entry (menu) */
uint32_t dpl_music_cut_archive = 3;          /* the archive index of the reserved entry (3 = DRIVER4.L03) */
uint32_t dpl_music_cut_base = 0x7F000000u;   /* its byte offset base: offset = base + slot * 0x800 */
uint32_t dpl_music_cut_eras = 0;             /* bit 0: the 1978 slots (17, 44-48) resolve, bit 1: the 2006 slots (93-96);
                                             * the port sets the bits of the eras it has a playable extra for */
uint32_t dpl_music_cut_hits;                 /* statistics: reserved entries returned */

void xv_hle_DplT001D7600Timed(xctx *restrict c);

/* the slot number of a free playlist name ("MUSIC\NN.XA" exactly, as the playlist build writes it: the index's name
 * hash 0x1D7500 is case-sensitive too), or -1 */
static int cut_slot(xctx *c, uint32_t name)
{
    DPL_LOCAL_BASES(c);
    char s[16];
    for (uint32_t i = 0; i < sizeof s; ++i) {
        const uint8_t ch = X_M8(name + i);
        s[i] = (char)ch;
        if (!ch) break;
        if (i == sizeof s - 1) return -1;
    }
    if (memcmp(s, "MUSIC\\", 6) || s[6] < '0' || s[6] > '9' || s[7] < '0' || s[7] > '9' || strcmp(s + 8, ".XA")) return -1;
    const int n = (s[6] - '0') * 10 + (s[7] - '0');
    return (n == 17 || (n >= 44 && n <= 48) || (n >= 93 && n <= 96)) ? n : -1;
}

void xv_hle_DplImgFind1D7600(xctx *restrict c)
{
    if (!dpl_music_cuttracks) { xv_hle_DplT001D7600Timed(c); return; }
    DPL_LOCAL_BASES(c);
    const uint32_t fs = c->r[1], name = X_M32(c->r[4] + 4u), out = X_M32(c->r[4] + 8u);
    const int slot = cut_slot(c, name);
    xv_hle_DplT001D7600Timed(c);
    if (slot < 0 || !(dpl_music_cut_eras & (slot <= 48 ? 1u : 2u)) || (c->r[0] & 0xFFu) || !out || dpl_music_cut_archive > 0x11u) return;
    /* the lift's found path, for the reserved entry */
    const uint32_t arch = dpl_music_cut_archive, offset = dpl_music_cut_base + (uint32_t)slot * 0x800u;
    const uint32_t loc = ((offset >> 3) & 0xFFFFFF00u) | arch, size = 0x00100000u;
    uint32_t src = fs + arch * 0x104u + 0xEu, i = 0;
    uint8_t ch;
    do { ch = X_M8(src + i); X_W8(out + i) = ch; ++i; } while (ch && i < 0x104u);
    X_W32(out + 0x104u) = X_M32(fs + arch * 4u + 0x1258u);
    { uint32_t r_ = loc & 0xFFFFFF00u; X_FLAGS(XK_LOGIC, 0, 0, r_, 32); c->r[2] = x_shl32(c, r_, 0x3u); }
    X_W32(out + 0x108u) = c->r[2];
    X_W32(out + 0x10Cu) = size;
    c->r[1] = size;
    c->r[0] = (out & 0xFFFFFF00u) | 1u;
    ++dpl_music_cut_hits;
}
