/* dpl_mmu_debug.c - K5a-c of the kubridge plan (material, 2026-10-30; xita_retail/vita/runs/kubridge_plan_2026-10-30.txt):
 * debug toggles on the MMU, zero cost when off (dpl_menu_frame's one weak call and three loads a frame).
 *  a) WRITE WATCH (menu, PG_DBG): targets from ux0:data/DPLVita/rtrig.txt "watch=ADDR,LEN[,N]" (ADDR guest hex, LEN
 *     bytes, N logged hits before the watch stops, default 16; up to 8 watch= tokens; the file is looked at once a
 *     second while the row is ON and re-read when it changes). The arena pages holding a watch are made read-only;
 *     each store into a watched range is logged - guest address, size, old -> new, the writer's guest function
 *     (xv_fn_table) for its pc and lr, the host pc / lr, the thread, the frame - and EMULATED: the decoded Thumb store
 *     is done through a moment's unprotect, its base writeback applied, the IT state advanced and pc moved past it, so
 *     the page stays armed. A store the decoder does not know (ARM code, VSTM / VST1 / STREX ...) releases its page
 *     until the next frame instead (the log says so). Stores elsewhere on a watched page are emulated silently; a page
 *     with more than 64 of them in a frame is released until the next frame (logged once).
 *  b) IMAGE GUARD (menu, PG_DBG): the guest image's read-only sections (its XBE header: not writable, not *BSS, not
 *     $$XTIMAGE - .text, BINK*, .rdata, DOLBY) made read-only; any store is logged and emulated the same way.
 *  c) STACK LOW WATER (menu, PG_DBG): every 5 s, each thread dpl_cores watches with sceKernelGetThreadStackFreeSize,
 *     "LOW" under 16 KB. Not an MMU guard page: kubridge protects only blocks made by kuKernelMemReserve, and the
 *     kernel allocates every thread's stack itself. Needs no kubridge.
 * The fault side is a hook of the port's crash handler (dpl_crash.c, K5d: dpl_abort_add): it claims write permission
 * faults and translation faults on the arena and returns 0 for anything else (the crash log). It runs on
 * the faulting thread: no locks, no malloc, a small stack; its records go through a lock-free ring that
 * dpl_mmu_frame() writes to the log on the game thread.
 * Needs kubridge (weak: without its stubs or plugin the rows log "unavailable" and do nothing) AND an arena made by
 * kuKernelMemReserve + Commit (K1; menu ARENA IN 1 MB BLOCKS): the first ON protects one page as a probe and says so if
 * the arena cannot be.
 * Every protect / unprotect unmaps its kubridge entry for a moment (membench B2+rd: FSR 7 on another core; no early-out
 * for an unchanged protection), and a store can fault on a page that is opened before the hook runs: the hook retries
 * both from any thread, up to MMU_STALL retries with no protect returning (about 1 s), so a page that really stays
 * unmapped still reaches the crash log. A kernel read that lands in such a moment returns an error: xk_os_read's
 * [fail] line says so.
 * Kernel writes: sceIoPread into a protected guest buffer would get an error return, not a fault - xk_os_read calls
 * dpl_mmu_kwrite first, which opens those pages until the next frame and logs the read as their writer; any other
 * syscall that writes guest memory is not covered (none known in the port besides the file read).
 * Not seen: a store by another thread while an emulation has the page open; job threads writing their own page copies
 * (XV_CTX_XPT snapshots). MMU_DECODE_ONLY: the store decoder alone (the host test). */
#include <stdint.h>
#include <string.h>

/* ---- the Thumb store decoder (pure: the host test includes this part alone) ------------------------------------ */
typedef struct {
    uint32_t r[16];                 /* r0-r12, sp, lr, pc (the faulting instruction for a data abort) */
    uint64_t d[32];                 /* d0-d31 */
    uint32_t spsr, fpscr, fpexc, fsr, far, type;
} mmu_kctx;                         /* kubridge's KuKernelExceptionContext (exceptions_mprotect), 0x158 bytes */
_Static_assert(sizeof(mmu_kctx) == 0x158, "KuKernelExceptionContext is 0x158 bytes");

typedef struct {
    uint32_t addr, len;             /* the store: guest-visible host address and bytes */
    uint32_t ilen;                  /* the instruction's length (2 or 4) */
    int wb; uint32_t wbreg, wbval;  /* base register writeback */
    uint8_t data[64];               /* the bytes stored, in memory order */
} mmu_st;

static inline uint32_t mmu_reg(const mmu_kctx *c, unsigned i) { return c->r[i & 15u]; }
static void mmu_put(mmu_st *s, unsigned at, uint32_t v, unsigned n) { for (unsigned k = 0; k < n; ++k) s->data[at + k] = (uint8_t)(v >> (8u * k)); }

/* Decodes the Thumb store at c->pc: 1 with *s filled, 0 when it is not a store this knows (the caller releases the
 * page instead). ARM state is never decoded. */
static int mmu_decode(const mmu_kctx *c, const uint16_t *code, mmu_st *s)
{
    memset(s, 0, sizeof *s);
    if (!(c->spsr & 0x20u)) return 0;                                  /* ARM state */
    const uint32_t h1 = code[0];
    if ((h1 >> 11) < 0x1Du) {                                          /* 16-bit */
        s->ilen = 2;
        const uint32_t rt = h1 & 7u, rn = (h1 >> 3) & 7u, imm5 = (h1 >> 6) & 31u, rm = (h1 >> 6) & 7u;
        switch (h1 & 0xF800u) {
        case 0x6000u: s->addr = mmu_reg(c, rn) + (imm5 << 2); s->len = 4; mmu_put(s, 0, mmu_reg(c, rt), 4); return 1;   /* STR imm */
        case 0x7000u: s->addr = mmu_reg(c, rn) + imm5;        s->len = 1; mmu_put(s, 0, mmu_reg(c, rt), 1); return 1;   /* STRB imm */
        case 0x8000u: s->addr = mmu_reg(c, rn) + (imm5 << 1); s->len = 2; mmu_put(s, 0, mmu_reg(c, rt), 2); return 1;   /* STRH imm */
        case 0x9000u: s->addr = mmu_reg(c, 13) + ((h1 & 0xFFu) << 2); s->len = 4;                                       /* STR sp-rel */
                      mmu_put(s, 0, mmu_reg(c, (h1 >> 8) & 7u), 4); return 1;
        case 0xC000u: {                                                                                                  /* STMIA Rn! */
            const uint32_t rb = (h1 >> 8) & 7u, list = h1 & 0xFFu;
            if (!list || ((list >> rb) & 1u && (list & ((1u << rb) - 1u)))) return 0;   /* Rn in the list, not lowest: unknown */
            unsigned n = 0;
            for (unsigned i = 0; i < 8; ++i) if ((list >> i) & 1u) { mmu_put(s, 4u * n, mmu_reg(c, i), 4); ++n; }
            s->addr = mmu_reg(c, rb); s->len = 4u * n; s->wb = 1; s->wbreg = rb; s->wbval = s->addr + 4u * n;
            return 1; }
        }
        switch (h1 & 0xFE00u) {
        case 0x5000u: s->addr = mmu_reg(c, rn) + mmu_reg(c, rm); s->len = 4; mmu_put(s, 0, mmu_reg(c, rt), 4); return 1;   /* STR reg */
        case 0x5200u: s->addr = mmu_reg(c, rn) + mmu_reg(c, rm); s->len = 2; mmu_put(s, 0, mmu_reg(c, rt), 2); return 1;   /* STRH reg */
        case 0x5400u: s->addr = mmu_reg(c, rn) + mmu_reg(c, rm); s->len = 1; mmu_put(s, 0, mmu_reg(c, rt), 1); return 1;   /* STRB reg */
        }
        return 0;
    }
    const uint32_t h2 = code[1], rn = h1 & 15u, rt = h2 >> 12;
    s->ilen = 4;
    if (rn == 15u) return 0;                                           /* pc-relative: not a store form */
    const uint32_t top = h1 & 0xFFF0u;
    if (top == 0xF8C0u || top == 0xF880u || top == 0xF8A0u) {          /* STR / STRB / STRH .W imm12 */
        s->len = top == 0xF8C0u ? 4u : top == 0xF8A0u ? 2u : 1u;
        s->addr = mmu_reg(c, rn) + (h2 & 0xFFFu); mmu_put(s, 0, mmu_reg(c, rt), s->len);
        return 1;
    }
    if (top == 0xF840u || top == 0xF800u || top == 0xF820u) {          /* STR / STRB / STRH: imm8 P/U/W, or register */
        s->len = top == 0xF840u ? 4u : top == 0xF820u ? 2u : 1u;
        const uint32_t base = mmu_reg(c, rn);
        if (h2 & 0x800u) {
            const uint32_t p = (h2 >> 10) & 1u, u = (h2 >> 9) & 1u, w = (h2 >> 8) & 1u, imm = h2 & 0xFFu;
            if (!p && !w) return 0;
            const uint32_t oa = u ? base + imm : base - imm;
            s->addr = p ? oa : base;
            if (w) { if (rn == rt) return 0; s->wb = 1; s->wbreg = rn; s->wbval = oa; }
        } else if ((h2 & 0x0FC0u) == 0) {
            s->addr = base + (mmu_reg(c, h2 & 15u) << ((h2 >> 4) & 3u));
        } else return 0;
        mmu_put(s, 0, mmu_reg(c, rt), s->len);
        return 1;
    }
    if ((h1 & 0xFE50u) == 0xE840u && (h1 & 0x0120u)) {                /* STRD imm (P or W set; else the exclusives) */
        const uint32_t p = (h1 >> 8) & 1u, u = (h1 >> 7) & 1u, w = (h1 >> 5) & 1u, imm = (h2 & 0xFFu) << 2, base = mmu_reg(c, rn);
        const uint32_t oa = u ? base + imm : base - imm;
        s->addr = p ? oa : base; s->len = 8;
        mmu_put(s, 0, mmu_reg(c, rt), 4); mmu_put(s, 4, mmu_reg(c, (h2 >> 8) & 15u), 4);
        if (w) { if (rn == rt || rn == ((h2 >> 8) & 15u)) return 0; s->wb = 1; s->wbreg = rn; s->wbval = oa; }
        return 1;
    }
    if ((h1 & 0xFFD0u) == 0xE880u || (h1 & 0xFFD0u) == 0xE900u) {      /* STM.W (IA) / STMDB */
        const uint32_t list = h2 & 0x5FFFu, w = (h1 >> 5) & 1u, db = (h1 & 0xFFD0u) == 0xE900u;
        if (h2 & 0xA000u || !list || (w && ((list >> rn) & 1u))) return 0;
        unsigned n = 0;
        for (unsigned i = 0; i < 15; ++i) if ((list >> i) & 1u) { mmu_put(s, 4u * n, mmu_reg(c, i), 4); ++n; }
        const uint32_t base = mmu_reg(c, rn);
        s->addr = db ? base - 4u * n : base; s->len = 4u * n;
        if (w) { s->wb = 1; s->wbreg = rn; s->wbval = db ? base - 4u * n : base + 4u * n; }
        return 1;
    }
    if ((h1 & 0xFF30u) == 0xED00u && (h2 & 0x0E00u) == 0x0A00u) {      /* VSTR (single / double) */
        const uint32_t u = (h1 >> 7) & 1u, dbit = (h1 >> 6) & 1u, vd = (h2 >> 12) & 15u, imm = (h2 & 0xFFu) << 2, base = mmu_reg(c, rn);
        s->addr = u ? base + imm : base - imm;
        if (h2 & 0x100u) { const uint64_t v = c->d[(dbit << 4) | vd]; s->len = 8; mmu_put(s, 0, (uint32_t)v, 4); mmu_put(s, 4, (uint32_t)(v >> 32), 4); }
        else { const uint32_t sr = (vd << 1) | dbit; s->len = 4; mmu_put(s, 0, (uint32_t)(c->d[sr >> 1] >> (32u * (sr & 1u))), 4); }
        return 1;
    }
    return 0;
}
/* pc past the emulated instruction, with the Thumb IT state advanced as the instruction would have (ITAdvance) */
static void mmu_skip(mmu_kctx *c, const mmu_st *s)
{
    if (s->wb) c->r[s->wbreg] = s->wbval;
    c->r[15] += s->ilen;
    uint32_t it = ((c->spsr >> 25) & 3u) | ((c->spsr >> 8) & 0xFCu);
    if (it) {
        it = (it & 7u) == 0 ? 0u : (it & 0xE0u) | ((it << 1) & 0x1Fu);
        c->spsr = (c->spsr & ~((3u << 25) | (0x3Fu << 10))) | ((it & 3u) << 25) | ((it >> 2) << 10);
    }
}

#ifndef MMU_DECODE_ONLY
#include <stdio.h>
#include <stdlib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>

void xk_os_log(const char *fmt, ...);
extern uint8_t *g_xram;
extern uint32_t *g_xpt;
uint32_t xk_mem_image_lo(void);
uint32_t xk_mem_arena_size(void);
unsigned xk_mem_vpages_of(uint32_t arena_page, uint32_t out[2]);
typedef struct { uint32_t eip; void *fn; } mmu_fn_entry;              /* xv_x86rt.h's xv_fn_entry_t */
extern const mmu_fn_entry xv_fn_table[];
extern const unsigned xv_fn_table_count;

/* kubridge (bythos14/kubridge, exceptions_mprotect; linked against kubridge_stub_weak) and the port's crash handler
 * (dpl_crash.c, K5d): weak here too, so this file links into a build without either */
#include "dpl_crash.h"
#if __has_include(<kubridge.h>)
#include <kubridge.h>
#include <stddef.h>
_Static_assert(sizeof(KuKernelExceptionContext) == sizeof(mmu_kctx), "mmu_kctx mirrors KuKernelExceptionContext");
_Static_assert(offsetof(KuKernelExceptionContext, pc) == offsetof(mmu_kctx, r) + 15 * 4, "pc");
_Static_assert(offsetof(KuKernelExceptionContext, vfpRegisters) == offsetof(mmu_kctx, d), "d0-d31");
_Static_assert(offsetof(KuKernelExceptionContext, SPSR) == offsetof(mmu_kctx, spsr), "SPSR");
_Static_assert(KU_KERNEL_PROT_READ == 0x40 && KU_KERNEL_PROT_WRITE == 0x20, "the protection bits");
#endif
int kuKernelMemProtect(void *addr, unsigned int len, unsigned int prot) __attribute__((weak));
int dpl_abort_add(dpl_abort_hook h, const char *name) __attribute__((weak));
int dpl_cores_list(int *thid, const char **name, int max) __attribute__((weak));   /* dpl_cores.c (this package) */
#define MMU_PROT_RO 0x40u                                                 /* KU_KERNEL_PROT_READ */
#define MMU_PROT_RW 0x60u                                                 /* READ | WRITE */

int dpl_mmu_watch = 0;              /* menu WRITE WATCH */
int dpl_mmu_image = 0;              /* menu IMAGE GUARD */
int dpl_mmu_stack = 0;              /* menu STACK LOW WATER */

enum { PG_PROT = 1, PG_WATCH = 2, PG_IMAGE = 4, PG_RELEASED = 8, PG_FLOOD = 16 };
#define MMU_MAX_PAGES 32768u                                              /* 128 MB of arena */
static uint8_t g_pg[MMU_MAX_PAGES];
static uint8_t g_near[MMU_MAX_PAGES], g_neartag[MMU_MAX_PAGES];           /* silent stores on the page in the frame tagged */
static uint32_t g_npages;
static volatile uint32_t g_xlat, g_xlat_stall;                            /* faults the hook retried: all, since a protect returned */
#define MMU_STALL 100000u                                                 /* ~1 s at 9.3 us a retry (a window is 16 at most) */
static volatile int g_live;                                               /* the hook may claim faults */
static int g_ok = -1, g_img_on, g_watch_on;                               /* g_ok: -1 not tried, 0 unavailable, 1 ready */
static volatile uint32_t g_frame;
static uint32_t g_rel[256]; static volatile uint32_t g_nrel, g_rel_over;  /* pages released until the next frame */

typedef struct { uint32_t addr, len, max; volatile uint32_t hits; uint32_t host; } mmu_watch_t;
static mmu_watch_t g_w[8]; static int g_nw;

enum { K_WATCH = 1, K_IMAGE = 2 };
enum { H_EMULATED = 0, H_RELEASED = 1, H_FLOOD = 2, H_KERNEL = 3 };
typedef struct { volatile uint32_t seq; uint8_t kind, how, watch, len; uint32_t guest, pc, lr, insn, thid, frame; uint64_t old, val; } mmu_rec;
#define MMU_RING 256u
static mmu_rec g_ring[MMU_RING];
static volatile uint32_t g_ring_w, g_ring_r, g_ring_drop;

static uint32_t mmu_guest_of(uint32_t host)                               /* the guest address an arena address holds */
{
    const uint32_t off = host - (uint32_t)(uintptr_t)g_xram;
    uint32_t vp[2];
    return xk_mem_vpages_of(off >> 12, vp) ? (vp[0] << 12) | (off & 0xFFFu) : 0xFFFFFFFFu;
}
static int mmu_prot(uint32_t pg, uint32_t n, int ro)
{
    const int r = kuKernelMemProtect(g_xram + ((size_t)pg << 12), n << 12, ro ? MMU_PROT_RO : MMU_PROT_RW);
    __atomic_store_n(&g_xlat_stall, 0u, __ATOMIC_RELAXED);
    return r;
}
static int mmu_retry(void)                                                /* 1: resume, the instruction runs again */
{
    __atomic_add_fetch(&g_xlat, 1u, __ATOMIC_RELAXED);
    return __atomic_add_fetch(&g_xlat_stall, 1u, __ATOMIC_RELAXED) < MMU_STALL;
}
static void mmu_release(uint32_t pg)                                      /* open until the next frame */
{
    mmu_prot(pg, 1, 0);
    g_pg[pg] = (uint8_t)((g_pg[pg] & ~PG_PROT) | PG_RELEASED);
    const uint32_t i = __atomic_fetch_add(&g_nrel, 1u, __ATOMIC_ACQ_REL);
    if (i < 256u) g_rel[i] = pg; else g_rel_over = 1;
}
static void mmu_record(int kind, int how, int watch, uint32_t pc, uint32_t lr, uint32_t host, uint32_t len, uint64_t old, uint64_t val, uint32_t insn)
{
    const uint32_t i = __atomic_fetch_add(&g_ring_w, 1u, __ATOMIC_ACQ_REL);
    if (i - g_ring_r >= MMU_RING) { __atomic_fetch_add(&g_ring_drop, 1u, __ATOMIC_RELAXED); return; }
    mmu_rec *r = &g_ring[i % MMU_RING];
    r->kind = (uint8_t)kind; r->how = (uint8_t)how; r->watch = (uint8_t)watch; r->len = (uint8_t)(len > 255u ? 255u : len);
    r->guest = mmu_guest_of(host); r->pc = pc; r->lr = lr; r->insn = insn;
    r->thid = (uint32_t)sceKernelGetThreadId(); r->frame = g_frame; r->old = old; r->val = val;
    __atomic_store_n(&r->seq, i + 1u, __ATOMIC_RELEASE);
}

/* The crash handler's hook: translation faults (a protect's moment) and write permission faults on the arena. */
static int mmu_hook(void *kc, uint32_t far, uint32_t fsr)
{
    const uint32_t fs = (fsr & 0xFu) | ((fsr >> 6) & 0x10u);
    if ((fs == 0x05u || fs == 0x07u) && far - (uint32_t)(uintptr_t)g_xram < g_npages << 12)   /* a moment's unmap: retry (bounded) */
        return mmu_retry();
    if (!g_live) return 0;
    if (!(fsr & 0x800u) || (fs != 0x0Du && fs != 0x0Fu)) return 0;       /* WnR + section / page permission fault */
    const uint32_t base = (uint32_t)(uintptr_t)g_xram, off = far - base;
    if (off >= g_npages << 12) return 0;
    const uint32_t pg = off >> 12;
    if (!(g_pg[pg] & PG_PROT)) return mmu_retry();                        /* opened while this fault was on its way */
    mmu_kctx *c = kc;
    const uint16_t *code = (const uint16_t *)(uintptr_t)(c->r[15] & ~1u);
    const uint32_t insn = (c->spsr & 0x20u) ? ((uint32_t)code[0] << 16 | ((code[0] >> 11) >= 0x1Du ? code[1] : 0u)) : *(const uint32_t *)code;
    mmu_st s;
    int ok = mmu_decode(c, code, &s) && far - s.addr < s.len && s.addr - base < g_npages << 12 && s.addr + s.len - 1u - base < g_npages << 12;
    /* what it hits: a watch (logged while it has hits left), the image (logged), or neither (silent) */
    int kind = 0, wi = -1;
    const uint32_t lo = ok ? s.addr : far, hi = ok ? s.addr + s.len : far + 1u;
    for (int i = 0; i < g_nw; ++i)
        if (g_w[i].host < hi && lo < g_w[i].host + g_w[i].len) {
            if (__atomic_fetch_add(&g_w[i].hits, 1u, __ATOMIC_ACQ_REL) < g_w[i].max) { kind = K_WATCH; wi = i; }
            break;
        }
    if (!kind && (g_pg[pg] & PG_IMAGE)) kind = K_IMAGE;
    uint64_t old = 0, val = 0;
    if (ok) {
        const uint32_t n = s.len < 8u ? s.len : 8u;
        memcpy(&old, (const void *)(uintptr_t)s.addr, n); memcpy(&val, s.data, n);
    } else memcpy(&old, (const void *)(uintptr_t)(far & ~3u), 4);
    if (!ok) {                                                            /* unknown store: open the page, retry it */
        mmu_release(pg);
        if (kind) mmu_record(kind, H_RELEASED, wi, c->r[15], c->r[14], far, 0, old, 0, insn);
        return 1;
    }
    if (!kind && g_neartag[pg] != (uint8_t)g_frame) { g_neartag[pg] = (uint8_t)g_frame; g_near[pg] = 0; }
    if (!kind && ++g_near[pg] > 64u) {                                    /* a busy neighbour: open until the next frame */
        mmu_release(pg); g_pg[pg] |= PG_FLOOD;
        mmu_record(K_WATCH, H_FLOOD, -1, c->r[15], c->r[14], far, 0, 0, 0, insn);
        return 1;
    }
    const uint32_t p0 = (s.addr - base) >> 12, p1 = (s.addr + s.len - 1u - base) >> 12;
    for (uint32_t p = p0; p <= p1; ++p) if (g_pg[p] & PG_PROT) mmu_prot(p, 1, 0);
    memcpy((void *)(uintptr_t)s.addr, s.data, s.len);
    for (uint32_t p = p0; p <= p1; ++p) if (g_pg[p] & PG_PROT) mmu_prot(p, 1, 1);
    if (kind) mmu_record(kind, H_EMULATED, wi, c->r[15], c->r[14], s.addr, s.len, old, val, insn);
    mmu_skip(c, &s);
    return 1;
}
/* A KERNEL write into guest memory - sceIoPread straight into a guest buffer (xk_os_read) - gets an error return on a
 * protected page, not a fault (the GPU session's kubridge review; M3's B8-2 measures it). xk_os_read calls this first:
 * the protected pages of [host, host + n) are opened until the next frame and the read logged as their writer.
 * Off (nothing protected): one load and a return. */
void dpl_mmu_kwrite(void *host, uint32_t n)
{
    if (!g_live || !n) return;
    const uint32_t base = (uint32_t)(uintptr_t)g_xram, a = (uint32_t)(uintptr_t)host;
    if (a - base >= g_npages << 12) return;
    uint32_t p1 = (a + n - 1u - base) >> 12;
    if (p1 >= g_npages) p1 = g_npages - 1u;
    const uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    for (uint32_t p = (a - base) >> 12; p <= p1; ++p) {
        if (!(g_pg[p] & PG_PROT)) continue;
        const uint32_t at = p == (a - base) >> 12 ? a : base + (p << 12);
        int kind = (g_pg[p] & PG_IMAGE) ? K_IMAGE : K_WATCH, wi = -1;
        for (int i = 0; i < g_nw; ++i)
            if (g_w[i].host < a + n && a < g_w[i].host + g_w[i].len) { wi = i; break; }
        mmu_release(p);
        mmu_record(kind, H_KERNEL, wi, lr, lr, at, 0, n, 0, 0);   /* (the read's size in .old) */
    }
}

/* ---- the game thread's side (dpl_menu_frame) -------------------------------------------------------------------- */
typedef struct { uint32_t host, eip; } mmu_fn_ix;
static mmu_fn_ix *g_fix; static unsigned g_nfix;
static int fix_cmp(const void *a, const void *b) { const uint32_t x = ((const mmu_fn_ix *)a)->host, y = ((const mmu_fn_ix *)b)->host; return x < y ? -1 : x > y; }
static const char *mmu_fn_name(uint32_t pc, char *buf, unsigned cap)      /* the lifted function / row holding pc */
{
    pc &= ~1u;
    unsigned lo = 0, hi = g_nfix;
    while (lo < hi) { const unsigned m = (lo + hi) / 2; if (g_fix[m].host <= pc) lo = m + 1; else hi = m; }
    if (!lo || pc - g_fix[lo - 1].host > 0x40000u) { snprintf(buf, cap, "?"); return buf; }
    snprintf(buf, cap, "guest %08X+0x%X", g_fix[lo - 1].eip, pc - g_fix[lo - 1].host);
    return buf;
}
static void mmu_setup(void)
{
    if (!kuKernelMemProtect || !dpl_abort_add) {
        xk_os_log("[mmu] unavailable: %s%s - WRITE WATCH / IMAGE GUARD do nothing\n", kuKernelMemProtect ? "" : "no kubridge stubs linked; ",
                  dpl_abort_add ? "" : "no dpl_crash.c hook point");
        g_ok = 0; return;
    }
    g_npages = xk_mem_arena_size() >> 12;
    if (g_npages > MMU_MAX_PAGES) g_npages = MMU_MAX_PAGES;
    const int h = dpl_abort_add(mmu_hook, "mmu debug (K5a-c)");            /* before the probe: the probe unmaps its page too */
    if (h < 0) { xk_os_log("[mmu] unavailable: dpl_abort_add refused 0x%08X\n", (unsigned)h); g_npages = 0; g_ok = 0; return; }
    const int r = mmu_prot(g_npages - 1u, 1, 0);                          /* a no-op change: is the arena protectable? */
    if (r < 0) {
        g_npages = 0;                                                     /* the hook stays in the chain and claims nothing */
        xk_os_log("[mmu] unavailable: kuKernelMemProtect on the arena failed 0x%08X (the plugin missing, or the arena is not a "
                  "kuKernelMemReserve + Commit block: menu ARENA IN 1 MB BLOCKS, next boot)\n", (unsigned)r);
        g_ok = 0; return;
    }
    g_fix = malloc(sizeof *g_fix * xv_fn_table_count);
    if (g_fix) {
        for (unsigned i = 0; i < xv_fn_table_count; ++i) { g_fix[i].host = (uint32_t)(uintptr_t)xv_fn_table[i].fn & ~1u; g_fix[i].eip = xv_fn_table[i].eip; }
        g_nfix = xv_fn_table_count;
        qsort(g_fix, g_nfix, sizeof *g_fix, fix_cmp);
    }
    void dpl_mmu_frame(void);
    xk_os_log("[mmu] ready: arena %u pages at %p; %u functions indexed; dpl_mmu_frame at %p (the ELF's offset for offline "
              "symbols)\n", g_npages, (void *)g_xram, g_nfix, (void *)(uintptr_t)dpl_mmu_frame);
    g_ok = 1;
}
static void mmu_drain(void)
{
    char a[40], b[40], ov[24], nv[24];
    for (;;) {
        const uint32_t r = g_ring_r;
        mmu_rec *e = &g_ring[r % MMU_RING];
        if (r == __atomic_load_n(&g_ring_w, __ATOMIC_ACQUIRE) || __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE) != r + 1u) break;
        if (e->how == H_FLOOD)
            xk_os_log("[mmu] page of %08X: over 64 other stores in frame %u - open until the next frame (last by %s)\n",
                      e->guest, e->frame, mmu_fn_name(e->pc, a, sizeof a));
        else if (e->how == H_KERNEL)
            xk_os_log("[mmu] %s%s %08X: a file read of %u B lands here (kernel write, xk_os_read called from host %08X), "
                      "thread %08X, frame %u - page open until the next frame\n", e->kind == K_IMAGE ? "IMAGE" : "WATCH",
                      e->watch < 8u ? " (a watched range)" : "", e->guest, (unsigned)e->old, e->pc, e->thid, e->frame);
        else {
            const unsigned n = e->len < 8u ? e->len : 8u;
            if (n == 8u) { snprintf(ov, sizeof ov, "%016llX", (unsigned long long)e->old); snprintf(nv, sizeof nv, "%016llX", (unsigned long long)e->val); }
            else { snprintf(ov, sizeof ov, "%0*llX", (int)(2u * (n ? n : 4u)), (unsigned long long)e->old); snprintf(nv, sizeof nv, "%0*llX", (int)(2u * (n ? n : 4u)), (unsigned long long)e->val); }
            char wn[16] = "";
            if (e->kind == K_WATCH && e->watch < 8u) snprintf(wn, sizeof wn, " #%u", e->watch + 1u);
            xk_os_log("[mmu] %s%s %08X %u B: %s -> %s, by %s (lr %s), host pc %08X lr %08X, thread %08X, frame %u%s\n",
                      e->kind == K_IMAGE ? "IMAGE" : "WATCH", wn, e->guest, e->len, ov,
                      e->how == H_RELEASED ? "?" : nv, mmu_fn_name(e->pc, a, sizeof a), mmu_fn_name(e->lr, b, sizeof b),
                      e->pc, e->lr, e->thid, e->frame, e->how == H_RELEASED ? " - not decoded (insn shown): page open until the next frame" : "");
            if (e->how == H_RELEASED) xk_os_log("[mmu]   insn %08X\n", e->insn);
        }
        __atomic_store_n(&e->seq, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ring_r, r + 1u, __ATOMIC_RELEASE);
    }
    const uint32_t d = __atomic_exchange_n(&g_ring_drop, 0u, __ATOMIC_ACQ_REL);
    if (d) xk_os_log("[mmu] %u records dropped (the ring was full)\n", d);
}
static void mmu_rearm(void)                                               /* released pages back to read-only */
{
    uint32_t n = __atomic_exchange_n(&g_nrel, 0u, __ATOMIC_ACQ_REL);
    if (n > 256u) n = 256u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t pg = g_rel[i];
        if ((g_pg[pg] & PG_RELEASED) && (g_pg[pg] & (PG_WATCH | PG_IMAGE))) { g_pg[pg] = (uint8_t)((g_pg[pg] & ~(PG_RELEASED | PG_FLOOD)) | PG_PROT); mmu_prot(pg, 1, 1); }
    }
    if (g_rel_over) {
        g_rel_over = 0;
        for (uint32_t pg = 0; pg < g_npages; ++pg)
            if ((g_pg[pg] & PG_RELEASED) && (g_pg[pg] & (PG_WATCH | PG_IMAGE))) { g_pg[pg] = (uint8_t)((g_pg[pg] & ~(PG_RELEASED | PG_FLOOD)) | PG_PROT); mmu_prot(pg, 1, 1); }
    }
}
static void mmu_set(uint32_t pg, uint8_t flag, int on)                    /* one page's role; protected while any role */
{
    if (pg >= g_npages) return;
    const int was = (g_pg[pg] & (PG_WATCH | PG_IMAGE)) != 0;
    if (on) g_pg[pg] |= flag; else g_pg[pg] &= (uint8_t)~flag;
    const int now = (g_pg[pg] & (PG_WATCH | PG_IMAGE)) != 0;
    if (now && !was) { g_pg[pg] |= PG_PROT; mmu_prot(pg, 1, 1); }        /* the flags first: a fault may come at once */
    else if (!now && was) { mmu_prot(pg, 1, 0); g_pg[pg] &= (uint8_t)~(PG_PROT | PG_RELEASED | PG_FLOOD); }
}
static uint8_t *mmu_gp(uint32_t a) { return g_xram + g_xpt[a >> 12] + (a & 0xFFFu); }
static uint32_t mmu_g32(uint32_t a) { uint32_t v; memcpy(&v, mmu_gp(a), 4); return v; }
static uint32_t mmu_arena_page(uint32_t guest_page)                      /* the arena page of a guest page; ~0 if shared */
{
    const uint32_t ap = g_xpt[guest_page] >> 12;
    uint32_t vp[2];
    const unsigned n = xk_mem_vpages_of(ap, vp);
    for (unsigned i = 0; i < n; ++i) if (vp[i] == guest_page) return ap;
    return 0xFFFFFFFFu;
}
static void mmu_image(int on)
{
    const uint32_t base = xk_mem_image_lo();
    unsigned pages = 0, secs = 0;
    if (mmu_g32(base) != 0x48454258u) { xk_os_log("[mmu] IMAGE GUARD: no XBE header at %08X\n", base); g_img_on = on; return; }
    const uint32_t nsec = mmu_g32(base + 0x11Cu), sh = mmu_g32(base + 0x120u);
    for (uint32_t i = 0; i < nsec && i < 64u; ++i) {
        const uint32_t e = sh + 56u * i, flags = mmu_g32(e), va = mmu_g32(e + 4u), vs = mmu_g32(e + 8u), na = mmu_g32(e + 20u);
        char name[16]; memcpy(name, mmu_gp(na), sizeof name - 1); name[sizeof name - 1] = 0;
        if ((flags & 1u) || strstr(name, "BSS") || !strcmp(name, "$$XTIMAGE") || !vs) continue;
        ++secs;
        for (uint32_t p = (va + 0xFFFu) >> 12; p < (va + vs) >> 12; ++p) {    /* pages wholly inside the section */
            const uint32_t ap = mmu_arena_page(p);
            if (ap != 0xFFFFFFFFu) { mmu_set(ap, PG_IMAGE, on); ++pages; }
        }
    }
    g_img_on = on;
    xk_os_log("[mmu] IMAGE GUARD %s: %u pages of %u read-only sections\n", on ? "on" : "off", pages, secs);
}
static void mmu_unwatch_all(void)
{
    for (uint32_t pg = 0; pg < g_npages; ++pg) if (g_pg[pg] & PG_WATCH) mmu_set(pg, PG_WATCH, 0);
    g_nw = 0;
}
static void mmu_arm(uint32_t addr, uint32_t len, uint32_t max)
{
    if (g_nw >= 8 || !len || len > 0x100000u) return;
    const uint32_t ap = mmu_arena_page(addr >> 12);
    if (ap == 0xFFFFFFFFu) { xk_os_log("[mmu] watch %08X: not a mapped guest page of its own - skipped\n", addr); return; }
    mmu_watch_t *w = &g_w[g_nw];
    w->addr = addr; w->len = len; w->max = max ? max : 16u; w->hits = 0;
    w->host = (uint32_t)(uintptr_t)mmu_gp(addr);
    unsigned pages = 0;
    for (uint32_t p = addr >> 12; p <= (addr + len - 1u) >> 12; ++p) {
        const uint32_t a = mmu_arena_page(p);
        if (a == 0xFFFFFFFFu || (p > addr >> 12 && a != ap + (p - (addr >> 12)))) {
            xk_os_log("[mmu] watch %08X,%u: its pages are not contiguous in the arena - cut at %08X\n", addr, len, p << 12);
            w->len = (p << 12) - addr; break;
        }
        mmu_set(a, PG_WATCH, 1); ++pages;
    }
    __atomic_store_n(&g_nw, g_nw + 1, __ATOMIC_RELEASE);
    xk_os_log("[mmu] watch #%d: %08X, %u B (%u pages), the first %u stores logged\n", g_nw, addr, w->len, pages, w->max);
}
static void mmu_rtrig(int force)                                          /* rtrig.txt's watch= tokens */
{
    static SceDateTime mt; static SceOff sz = -1;
    SceIoStat st;
    if (sceIoGetstat("ux0:data/DPLVita/rtrig.txt", &st) < 0) { if (force) xk_os_log("[mmu] WRITE WATCH: no rtrig.txt\n"); return; }
    if (!force && st.st_size == sz && !memcmp(&st.st_mtime, &mt, sizeof mt)) return;
    mt = st.st_mtime; sz = st.st_size;
    char buf[1024];
    const SceUID fd = sceIoOpen("ux0:data/DPLVita/rtrig.txt", SCE_O_RDONLY, 0);
    if (fd < 0) return;
    const int n = sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    buf[n > 0 ? n : 0] = 0;
    mmu_unwatch_all();                                                    /* (the hook keys on the page flags: safe meanwhile) */
    for (const char *p = buf; (p = strstr(p, "watch=")) != NULL; ) {
        const int token = p == buf || p[-1] == ' ' || p[-1] == '\n' || p[-1] == '\r' || p[-1] == '\t';
        p += 6;
        if (!token) continue;                                             /* another key ending in "watch=" */
        char *e;
        const uint32_t addr = (uint32_t)strtoul(p, &e, 16);
        uint32_t len = 4, max = 16;
        if (*e == ',') { len = (uint32_t)strtoul(e + 1, &e, 0); if (*e == ',') max = (uint32_t)strtoul(e + 1, &e, 10); }
        mmu_arm(addr, len, max);
        p = e;
    }
    if (!g_nw) xk_os_log("[mmu] WRITE WATCH on: no watch= in rtrig.txt (watch=ADDR,LEN[,N], guest hex)\n");
}
static void mmu_stack(void)
{
    static uint64_t last; static int warned;
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (now - last < 5000000u) return;
    last = now;
    if (!dpl_cores_list) { if (!warned++) xk_os_log("[mmu] STACK LOW WATER: no dpl_cores_list in this build\n"); return; }
    int th[24]; const char *nm[24];
    const int n = dpl_cores_list(th, nm, 24);
    char line[1024]; unsigned k = (unsigned)snprintf(line, sizeof line, "[mmu] stacks, free KB:");
    int low = 0;
    for (int i = 0; i < n && k + 48u < sizeof line; ++i) {
        const int f = sceKernelGetThreadStackFreeSize(th[i]);
        if (f < 0) { k += (unsigned)snprintf(line + k, sizeof line - k, " %s gone;", nm[i]); continue; }
        low += f < 16384;
        k += (unsigned)snprintf(line + k, sizeof line - k, " %s %d%s;", nm[i], f >> 10, f < 16384 ? " LOW" : "");
    }
    xk_os_log("%s%s\n", line, low ? " - LOW: under 16 KB left" : "");
}
/* Once a frame on the game thread (dpl_menu_frame). Off: three loads and a return. */
void dpl_mmu_frame(void)
{
    if (!(dpl_mmu_watch | dpl_mmu_image | dpl_mmu_stack | g_img_on | g_watch_on)) return;
    ++g_frame;
    if (dpl_mmu_stack) mmu_stack();
    if (!(dpl_mmu_watch | dpl_mmu_image | g_img_on | g_watch_on)) return;
    if (g_ok < 0) mmu_setup();
    if (g_ok <= 0) return;
    mmu_drain();
    {   static uint32_t seen;
        const uint32_t x = g_xlat;
        if (x != seen && !(g_frame & 255u)) { seen = x; xk_os_log("[mmu] faults retried: %u\n", (unsigned)x); } }
    mmu_rearm();
    g_live = 1;                                     /* stays on: the hook claims only pages whose flags say PG_PROT */
    if ((dpl_mmu_image != 0) != g_img_on) mmu_image(dpl_mmu_image != 0);
    if ((dpl_mmu_watch != 0) != g_watch_on) {
        g_watch_on = dpl_mmu_watch != 0;
        if (g_watch_on) mmu_rtrig(1); else { mmu_unwatch_all(); xk_os_log("[mmu] WRITE WATCH off\n"); }
    } else if (g_watch_on && !(g_frame & 31u)) mmu_rtrig(0);
    int done = 0;                                   /* a watch with its N hits logged: released (the others re-armed) */
    for (int i = 0; i < g_nw; ++i) done |= g_w[i].hits >= g_w[i].max;
    if (done) {
        mmu_watch_t keep[8]; int nk = 0;
        for (int i = 0; i < g_nw; ++i)
            if (g_w[i].hits >= g_w[i].max) xk_os_log("[mmu] watch #%d %08X: its %u hits logged - released (change rtrig.txt to re-arm)\n", i + 1, g_w[i].addr, g_w[i].max);
            else keep[nk++] = g_w[i];
        mmu_unwatch_all();
        for (int i = 0; i < nk; ++i) { mmu_arm(keep[i].addr, keep[i].len, keep[i].max); g_w[g_nw - 1].hits = keep[i].hits; }
    }
}
#endif
