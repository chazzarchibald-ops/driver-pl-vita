/* dpl_physics_memo.c - P2 (physics area), hand-written: the node-point memo of the closest-point query 0x23A600.
 *
 * 0x23A600 samples a segment's curve seven times (0x23A62A: edi = 7, decremented after each sample down to 0; the call
 * to 0x239800 at 0x23A655, returning to 0x23A65A) with the same segment (0x239800's ecx, which it keeps in esi) and the
 * same two nodes and flags (0x239800's arguments 3..6); only the curve parameter t changes. Every sample starts with
 * four calls that do not depend on t:
 *   0x23981B  0x234450  node A's point    ecx = node A, (out, flag A)   returns to 0x239820, pops 8
 *   0x239827  0x235440  the segment start ecx = segment, (out)          returns to 0x23982C, pops 4
 *   0x239833  0x2396D0  the segment end   ecx = segment, (out)          returns to 0x239838, pops 4
 *   0x239844  0x234450  node B's point    ecx = node B, (out, flag B)   returns to 0x239849, pops 8
 * Their closure (14 functions with the curve callbacks 0x235FA0 / 0x235660 from 0x238170 and 0x2352C0 from 0x235560)
 * reads its ecx, its stack arguments and the edx that 0x235660 / 0x235FA0 load for their callees, the segment and node
 * records and the records of the tables at 0x39BEE8 / 0x39BEEC / 0x39C0F0 / 0x39C928, the globals 0x39C904..0x39C90C and
 * .rdata: no register value of its caller (a read-before-write pass over the x86) and no frame slot before its own or a
 * (the game's instructions are left out here)
 * (ebx / ebp / esi / edi restored, xmm5..7 untouched, no x87). Between two samples 0x23A600's loop writes only the stack
 * (the rest of 0x239800 and its D3DXVec4Transform, 0x23A600's own frame) and the scratch pool (the insert 0x23A500 and
 * its list links). Sample 1 records only when that cannot reach what the closure reads (pool_contained: the next six
 * inserts, run on a copy of the pool's links, stay in the pool's seven slots; inputs_clear: the segment, the nodes and
 * every record of the four tables lie outside the pool and this query's stack) - always so for the game's road data
 * and pool; a corrupted pool or road data placed in the pool or the stack makes the query run every call. So within a
 * recorded query the four out vectors are the same in every sample, and:
 *   sample 1 (edi 7) makes the four calls and records their out vectors;
 *   samples 2..6 (edi 6..2) write the recorded vectors and pop like the callee. The registers stay as they are: from
 *     0x239849 to 0x239874 0x239800 writes eax, ecx, edx and every lane of xmm0..4 before anything reads them, and the
 *     calls leave the others;
 *   sample 7 (edi 1) makes the calls again, so the dead stack below 0x239800 (the callees' frames, which hold the saved
 *     edi, the sample counter) is the original's.
 * A replay needs: the call's return address one of the four sites, 0x239800's own return address [ebp + 4] = 0x23A65A,
 * (the game's instructions are left out here)
 * arguments 3..6 equal to the recorded sample's. Every other call of the three functions runs the function.
 * One query at a time: the state is global (0x23A600 runs on the game thread), so on a typed part (xctx.par: the agents'
 * walk on the workers, src/dpl_physics_agentpar.c) every call runs the function, as with the memo off (its checks also
 * read the pool at its own address, which a part's remapped copy is not).
 * dpl_phys_memo = 0 turns the memo off (every call runs: A / B timing on the device). */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

void xv_hle_DplPhys234450(xctx *c);
void xv_hle_DplPhys235440(xctx *c);
void xv_hle_DplPhys2396D0(xctx *c);

int dpl_phys_memo = 1;                  /* the port's in-game menu toggle ("PHYSICS MEMO") writes it through a weak extern */
#if defined(XH_HARNESS)
/* harness self-test only (harness/tests/t_physics_memo.c's mutants): 1 replays sample 7 too, 2 replays without
 * writing the out vectors, 3 pops 4 bytes too few on a replay */
uint32_t dpl_phys_memo_mut;
#define MUT(k) (dpl_phys_memo_mut == (k))
#else
#define MUT(k) 0
#endif

static struct {
    uint32_t valid, rec, replay, n, esp, ebp, esi, args[4], out[4], vec[4][4];
} m_;

static const uint32_t site_ret[4] = { 0x00239820u, 0x0023982Cu, 0x00239838u, 0x00239849u };

/* where the inserts after the next samples write. The pool is seven slots of 0x20 bytes at 0x311C50 and a header: 0x311D30
 * the next slot (the free list's head, or a bump pointer while the free count 0x311D34 is 0), 0x311D38 the count in use,
 * 0x311D3C / 0x311D40 the list's sentinel (first, last). Each sample's insert (0x23A500) takes the next slot (with a free
 * count, the next slot after it is the slot's first word), copies the sample to its +8..+0x1F, and the loop links it in
 * (0x23A734..0x23A75A: [slot] = first, [slot + 4] = sentinel, [first + 4] = slot, first = slot). Run here on a copy of
 * the link words for the next six inserts: 1 when every slot they take is one of the seven (0x20-aligned) and every
 * first is the sentinel or one of them - then everything they write is inside the pool and the samples' data (+8..)
 * never touches a link or the header, so the copy follows the real inserts exactly. Every state the game leaves the
 * pool in passes; a corrupted pool (a header or link pointing elsewhere) could put a slot on what the four calls read,
 * so that query makes every call */
static int pool_contained(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t P = 0x00311C50u, S = 0x00311D3Cu;
    uint32_t link[7];                                    /* each slot's first word (+4 is never read) */
    for (unsigned k = 0; k < 7u; ++k) link[k] = X_M32(P + 0x20u * k);
    uint32_t next = X_M32(0x00311D30u), nfree = X_M32(0x00311D34u), first = X_M32(S);
    for (unsigned n = 0; n < 6u; ++n) {
        const uint32_t s = next - P;
        if (s >= 0xE0u || (s & 0x1Fu)) return 0;         /* the slot taken: one of the seven */
        if (nfree) { next = link[s >> 5]; --nfree; } else next += 0x20u;
        const uint32_t f = first - P;
        if (first != S && (f >= 0xE0u || (f & 0x1Fu))) return 0;
        link[s >> 5] = first;                            /* [slot] = first; [first + 4] = slot (not read again) */
        first = P + s;
    }
    return 1;
}

/* [lo, lo + len) clear of what the loop writes between samples (with pool_contained): the pool [0x311C50, 0x311D44)
 * and the stack around this query (0x23A600's frame and arguments above the first call's esp, the frames of 0x239800,
 * its callees, D3DXVec4Transform and 0x23A500 below it: all within [esp - 0x1000, esp + 0x400)) */
static int clear(uint32_t lo, uint32_t len, uint32_t esp)
{
    const uint64_t a = lo, b = (uint64_t)lo + len;
    if (a < 0x00311D44u && b > 0x00311C50u) return 0;
    if (a < (uint64_t)esp + 0x400u && b + 0x1000u > (uint64_t)esp) return 0;
    return 1;
}

/* the memory the four calls read besides their arguments and their own frames: the segment (ecx of 0x235440 /
 * 0x2396D0, up to +0x10), the two nodes (+8), and the records of the four tables they index (0x234450: [0x39BEEC] +
 * word * 40, [0x39BEE8] + byte * 8; the curve callbacks: [0x39C0F0] + (word + byte) * 20, 0x238170: [0x39C928] +
 * (word + byte) * 16), each over every index; the other globals they read (0x39C904..0x39C90C) and .rdata are fixed.
 * In the game these are road data; a state with any of them in the pool or this stack would see the calls' inputs
 * change from sample to sample, so that query makes every call */
static int inputs_clear(xctx *restrict c, uint32_t esp, const uint32_t *args)
{
    DPL_LOCAL_BASES(c);
    return clear(c->r[6], 0x10u, esp) && clear(args[0], 8u, esp) && clear(args[2], 8u, esp) &&
           clear(X_M32(0x0039BEECu), 0x10000u * 40u + 40u, esp) && clear(X_M32(0x0039BEE8u), 0x100u * 8u + 8u, esp) &&
           clear(X_M32(0x0039C0F0u), 0x10100u * 20u + 20u, esp) && clear(X_M32(0x0039C928u), 0x10100u * 16u + 16u, esp);
}

/* the call at site i (its return address on the stack): 1 when it was replayed */
static int memo(xctx *restrict c, unsigned i, uint32_t pops)
{
    DPL_LOCAL_BASES(c);
    const uint32_t esp = c->r[4], edi = c->r[7], ebp = c->r[5];
    if (i == 0u) {
        m_.replay = 0u;
        uint32_t args[4];
        for (unsigned k = 0; k < 4u; ++k) args[k] = DPL_SM32(ebp + 0x10u + 4u * k);   /* node A, flag A, node B, flag B */
        const int loop = DPL_SM32(ebp + 4u) == 0x0023A65Au;
        const uint32_t last = MUT(1) ? 1u : 2u;
        if (loop && edi >= last && edi <= 6u && m_.valid && m_.n == edi + 1u && m_.esp == esp && m_.ebp == ebp &&
            m_.esi == c->r[6] && !memcmp(m_.args, args, sizeof args)) {
            m_.replay = 1u;
            m_.n = edi;
        } else {
            m_.valid = 0u;
            m_.rec = loop && edi == 7u && pool_contained(c) && inputs_clear(c, esp, args);
            if (m_.rec) { m_.esp = esp; m_.ebp = ebp; m_.esi = c->r[6]; memcpy(m_.args, args, sizeof args); }
        }
    }
    const uint32_t out = DPL_SM32(esp + 4u);
    if (m_.replay && out == m_.out[i]) {
        if (!MUT(2))
            for (unsigned k = 0; k < 4u; ++k) X_W32(out + 4u * k) = m_.vec[i][k];
        c->r[4] = esp + 4u + pops - (MUT(3) ? 4u : 0u);
        return 1;
    }
    m_.replay = 0u;
    return 0;
}

/* after the call at site i of the recorded sample: its out vector */
static void after(xctx *restrict c, unsigned i, uint32_t out)
{
    DPL_LOCAL_BASES(c);
    if (!m_.rec) return;
    m_.out[i] = out;
    for (unsigned k = 0; k < 4u; ++k) m_.vec[i][k] = X_M32(out + 4u * k);
    if (i == 3u) { m_.rec = 0u; m_.valid = 1u; m_.n = 7u; }
}

/* the site of a call (its return address), 4 when it is not one of 0x239800's four */
static unsigned site_of(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t ret = DPL_SM32(c->r[4]);
    for (unsigned i = 0; i < 4u; ++i)
        if (ret == site_ret[i]) return i;
    return 4u;
}

static void run(xctx *restrict c, unsigned want0, unsigned want1, uint32_t pops, void (*fn)(xctx *))
{
    const unsigned i = dpl_phys_memo && !c->par ? site_of(c) : 4u;
    if (i != want0 && i != want1) { fn(c); return; }
    if (memo(c, i, pops)) return;
    DPL_LOCAL_BASES(c);
    const uint32_t out = DPL_SM32(c->r[4] + 4u);
    fn(c);
    after(c, i, out);
}

void xv_hle_DplPhys234450m(xctx *restrict c) { run(c, 0u, 3u, 8u, xv_hle_DplPhys234450); }
void xv_hle_DplPhys235440m(xctx *restrict c) { run(c, 1u, 1u, 4u, xv_hle_DplPhys235440); }
void xv_hle_DplPhys2396D0m(xctx *restrict c) { run(c, 2u, 2u, 4u, xv_hle_DplPhys2396D0); }
