/* xk_mem.c - guest memory model + Mm/Ex/Nt memory exports.
 *
 * Findings from booting Halo (see architecture addendum "physical vs virtual"): the game asks the kernel for
 * physical memory at fixed addresses (its 22 MB tag cache at physical 0x3A6000, referenced through
 * 0x803A6000 pointers baked into the .map files) while the XBE image occupies the same numbers as VIRTUAL
 * addresses.  So guest addresses go through a 4 KB page table:
 *
 *   arena = [0, 64 MB) physical RAM  |  [64 MB, 64 MB + image) XBE image copy  |  trash page
 *   virtual page -> arena offset; 0x80000000-0x83FFFFFF and 0xF0000000-0xF3FFFFFF alias physical 1:1;
 *   virtual [0, 64 MB) is identity-mapped by default, except the image, and except pages that
 *   NtAllocateVirtualMemory backs with other physical pages.
 */
#include <stdlib.h>
#include <string.h>
#include "xk.h"
#include "xk_fixdt.h"   /* R443 (port, 11-15): FIXED DT: the replay clock's switch (weak until the package is linked) */
#include "../xv_prof_threads.h"   /* r281: XV_PROF_THREADS (the profiling build): xv_cur_fn per host thread */
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
/* Zeroing through a raw arena pointer is a host write too: stamp the pages so a
 * consumer caching derived data (the texture cache) sees a re-allocated buffer change. */
#define ARENA_WRITTEN(off, n) xv_mark_written(g_xram + (off), (n))
#else
#define ARENA_WRITTEN(off, n) ((void)0)
#endif

#define XRAM_SIZE      (64u << 20)
#define NPAGES         (XRAM_SIZE / XK_PAGE)          /* physical pages */
#define KERNEL_VA      0x03D00000u                    /* [KERNEL_VA, 64 MB): identity-mapped kernel objects */
#define MAX_RANGES     2048

uint32_t *g_xpt;                                      /* 1M entries: virtual page -> arena byte offset */
static uint8_t  g_phys_used[NPAGES];                  /* physical page bitmap (byte per page) */
static uint8_t  g_virt_committed[NPAGES];             /* virtual pages below 64 MB that own a private physical page */
static uint32_t g_image_lo, g_image_hi, g_trash_off;
/* 64-byte kernel-pool units: zero = free, length at the head, UINT16_MAX inside.
 * 96 KB of host metadata covers the entire 3 MB pool, with no fixed free-list limit. */
#define KPOOL_UNIT 64u
#define KPOOL_FIXED (UINT16_MAX - 1)
#define KPOOL_UNITS ((XRAM_SIZE - KERNEL_VA) / KPOOL_UNIT)
static uint16_t g_kunits[KPOOL_UNITS];
static uint32_t g_khint;
uint8_t *g_img_base;   /* g_xram + XRAM_SIZE - g_image_lo: flat base for constant image-address access (xv_x86rt.h X_IMG*) */

typedef struct { uint32_t va, size; uint32_t flags; } vrange_t;       /* virtual reservations */
static vrange_t g_vr[MAX_RANGES]; static int g_nvr;
typedef struct { uint32_t pa, size; } prange_t;                       /* physical allocations (for size queries/free) */
static prange_t g_pr[MAX_RANGES]; static int g_npr;

/* Page guards (xv_guard_physical): every virtual alias of a guarded physical page is
 * translated to the trash page so guest accesses take the strict policy's slow path,
 * where the GXM backend lands its surface and asks for the mapping back. The aliases
 * are found through a reverse map of the live page table: up to two virtual pages
 * (below 0x80000000) per physical page - the default identity page and one allocation -
 * plus the fixed 0x80000000/0xF0000000 aliases; a page with more is resolved by a scan. */
typedef struct { uint32_t vpage, off; } guard_entry;
static guard_entry g_guards[8192]; static unsigned g_nguards;
#define NO_VPAGE 0xFFFFFFFFu
static uint32_t g_vpage_of[NPAGES][2];
static uint8_t g_vpage_multi[NPAGES];
static void reverse_unmap(uint32_t vp, uint32_t off)
{
    if (off >= XRAM_SIZE) return;
    for (int k = 0; k < 2; ++k) if (g_vpage_of[off >> 12][k] == vp) g_vpage_of[off >> 12][k] = NO_VPAGE;
}
static void reverse_map(uint32_t vp, uint32_t off)
{
    if (off >= XRAM_SIZE) return;
    uint32_t *slots = g_vpage_of[off >> 12];
    for (int k = 0; k < 2; ++k) if (slots[k] == vp) return;
    for (int k = 0; k < 2; ++k) if (slots[k] == NO_VPAGE) { slots[k] = vp; return; }
    g_vpage_multi[off >> 12] = 1;
}
static uint32_t guard_drop(uint32_t vp)   /* forget a guarded page's entry; returns its real offset */
{
    for (unsigned i = 0; i < g_nguards; ++i)
        if (g_guards[i].vpage == vp) { uint32_t off = g_guards[i].off; g_guards[i] = g_guards[--g_nguards]; return off; }
    return g_trash_off;
}
/* xv_xpt_gen: bumped at every write of g_xpt, so a copy of the table (the port's tick snapshot, dpl_snap_begin) knows
 * when to refresh itself instead of copying all 4 MB per batch */
volatile uint32_t xv_xpt_gen;
/* r264 (TICK THREAD ON): the virtual / physical allocators and the page table's writes under one recursive host lock -
 * the tick thread reaches NtAllocateVirtualMemory / NtFreeVirtualMemory (the game update moved to core 2) while core 0
 * may allocate too. Owner = the host thread (TPIDRURO), recursive (map_page inside virt_commit, the entry points around
 * both). Uncontended it is one compare-and-swap. */
#if defined(__vita__)
static volatile uint32_t g_vm_owner;
static uint32_t g_vm_depth;
static inline void vm_lock(void)
{
    const uint32_t me = xk_host_tp();
    if (__atomic_load_n(&g_vm_owner, __ATOMIC_ACQUIRE) == me) { ++g_vm_depth; return; }
    for (uint32_t free_ = 0; !__atomic_compare_exchange_n(&g_vm_owner, &free_, me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED); free_ = 0) { }
    g_vm_depth = 1;
}
static inline void vm_unlock(void) { if (!--g_vm_depth) __atomic_store_n(&g_vm_owner, 0u, __ATOMIC_RELEASE); }
#else
static inline void vm_lock(void) { }
static inline void vm_unlock(void) { }
#endif
/* r284: per-context page tables (xv_ctx_table.h: dpl_par's typed parts, the M3 copy-on-first-write) - each a host copy
 * of g_xpt kept in step by every write below except at its private pages (a bitmap a table) - and more write hooks. */
#include "../xv_ctx_table.h"
#define CT_MAX 8u
static uint32_t *g_ct_t[CT_MAX], *g_ct_priv[CT_MAX];
static volatile unsigned g_ct_n;                          /* live tables */
static void (*volatile g_map_hooks[4])(uint32_t vpage, uint32_t arena_off);
static inline void xpt_notes(uint32_t vp, uint32_t off)  /* after g_xpt[vp] = off: the hook list, then every live table */
{
    for (unsigned i = 0; i < 4u; ++i) { void (*const h)(uint32_t, uint32_t) = g_map_hooks[i]; if (h) h(vp, off); }
    if (!g_ct_n) return;
    for (unsigned i = 0; i < CT_MAX; ++i) {
        uint32_t *const t = g_ct_t[i];
        if (t && !((g_ct_priv[i][vp >> 5] >> (vp & 31u)) & 1u)) t[vp] = off;
    }
}
/* r264: called after every page-table write (the coordinator's dpl_snap_map_page: a batch's T gets the new entry of a
 * page outside its snapshot, else the batch keeps seeing the old one until the next begin). NULL: none. */
void (*xk_map_hook)(uint32_t vpage, uint32_t arena_off);
static inline void map_page(uint32_t va, uint32_t arena_off)
{
    vm_lock();
    uint32_t vp = va >> 12, old = g_xpt[vp];
    if (g_nguards && old == g_trash_off) old = guard_drop(vp);   /* remapping a guarded page: the new mapping wins */
    if (vp < 0x80000u) { reverse_unmap(vp, old); reverse_map(vp, arena_off); }
    g_xpt[vp] = arena_off;
    xv_xpt_gen++;
    { void (*const h)(uint32_t, uint32_t) = xk_map_hook; if (h) h(vp, arena_off); }
    xpt_notes(vp, arena_off);
    vm_unlock();
}
/* ---- r284: per-context page tables (xv_ctx_table.h) ---- */
static int ct_slot(const uint32_t *t) { for (unsigned i = 0; i < CT_MAX; ++i) if (g_ct_t[i] == t) return (int)i; return -1; }
uint32_t *xv_ctx_table_new(void)
{
    uint32_t *t = malloc((1u << 20) * sizeof(uint32_t)), *pv = calloc((1u << 20) / 32u, sizeof(uint32_t));
    if (!t || !pv) { free(t); free(pv); XK_LOG("[fail] xv_ctx_table_new: no host memory (4 MB + 128 KB)\n"); return NULL; }
    vm_lock();
    unsigned i = 0;
    while (i < CT_MAX && g_ct_t[i]) ++i;
    if (i == CT_MAX) { vm_unlock(); free(t); free(pv); XK_LOG("[fail] xv_ctx_table_new: %u tables live already\n", CT_MAX); return NULL; }
    memcpy(t, g_xpt, (1u << 20) * sizeof(uint32_t));
    g_ct_priv[i] = pv; g_ct_t[i] = t; g_ct_n++;
    vm_unlock();
    return t;
}
void xv_ctx_table_free(uint32_t *t)
{
    if (!t) return;
    vm_lock();
    const int i = ct_slot(t);
    uint32_t *pv = NULL;
    if (i >= 0) { pv = g_ct_priv[i]; g_ct_t[i] = NULL; g_ct_priv[i] = NULL; g_ct_n--; }
    vm_unlock();
    if (i < 0) { XK_LOG("[fail] xv_ctx_table_free: %p is not a live table\n", (void *)t); return; }
    free(t); free(pv);
}
void xv_ctx_table_private(uint32_t *t, uint32_t vpage, uint32_t n, uint32_t arena_off)
{
    vm_lock();                                            /* uncontended: one compare-and-swap */
    const int i = ct_slot(t);
    if (i >= 0)
        for (uint32_t k = 0; k < n && vpage + k < (1u << 20); ++k) {
            const uint32_t vp = vpage + k;
            g_ct_priv[i][vp >> 5] |= 1u << (vp & 31u);
            t[vp] = arena_off + k * XK_PAGE;
        }
    vm_unlock();
    if (i < 0) XK_LOG("[fail] xv_ctx_table_private: %p is not a live table\n", (void *)t);
}
void xv_ctx_table_shared(uint32_t *t, uint32_t vpage, uint32_t n)
{
    vm_lock();
    const int i = ct_slot(t);
    if (i >= 0)
        for (uint32_t k = 0; k < n && vpage + k < (1u << 20); ++k) {
            const uint32_t vp = vpage + k;
            g_ct_priv[i][vp >> 5] &= ~(1u << (vp & 31u));
            t[vp] = g_xpt[vp];
        }
    vm_unlock();
}
/* the private pages: a first-fit bitmap over the snapshot pool (xk_mem_snap_pool, below) */
static uint32_t g_ctp_used[(64u << 20) / XK_PAGE / 32u];
uint32_t xk_mem_snap_pool(uint32_t *pages);
uint32_t xv_ctx_pool_base(void) { return xk_mem_snap_pool(NULL); }
uint32_t xv_ctx_pages_alloc(uint32_t n)
{
    uint32_t pages = 0;
    const uint32_t base = xk_mem_snap_pool(&pages);
    if (pages > sizeof g_ctp_used * 8u) pages = sizeof g_ctp_used * 8u;
    if (!base || !n || n > pages) { XK_LOG("[fail] xv_ctx_pages_alloc: %u pages asked, the pool has %u (DPL_SNAP_POOL_MB)\n", n, pages); return 0; }
    vm_lock();
    for (uint32_t p = 0, run = 0; p < pages; ++p) {
        if ((g_ctp_used[p >> 5] >> (p & 31u)) & 1u) { run = 0; continue; }
        if (++run == n) {
            const uint32_t first = p + 1u - n;
            for (uint32_t q = first; q <= p; ++q) g_ctp_used[q >> 5] |= 1u << (q & 31u);
            vm_unlock();
            return base + first * XK_PAGE;
        }
    }
    vm_unlock();
    XK_LOG("[fail] xv_ctx_pages_alloc: no %u free contiguous pages in the %u-page pool\n", n, pages);
    return 0;
}
void xv_ctx_pages_free(uint32_t off, uint32_t n)
{
    uint32_t pages = 0;
    const uint32_t base = xk_mem_snap_pool(&pages);
    if (!base || off < base || (off - base) % XK_PAGE) { XK_LOG("[fail] xv_ctx_pages_free: %08X is not a pool page\n", off); return; }
    vm_lock();
    for (uint32_t p = (off - base) / XK_PAGE, k = 0; k < n && p < pages && p < sizeof g_ctp_used * 8u; ++k, ++p)
        g_ctp_used[p >> 5] &= ~(1u << (p & 31u));
    vm_unlock();
}
int xk_map_hook_add(void (*fn)(uint32_t vpage, uint32_t arena_off))
{
    vm_lock();
    int r = -1;
    for (unsigned i = 0; i < 4u && r < 0; ++i) if (g_map_hooks[i] == fn) r = 0;
    for (unsigned i = 0; i < 4u && r < 0; ++i) if (!g_map_hooks[i]) { g_map_hooks[i] = fn; r = 0; }
    vm_unlock();
    if (r < 0) XK_LOG("[fail] xk_map_hook_add: four hooks already\n");
    return r;
}
void xk_map_hook_remove(void (*fn)(uint32_t vpage, uint32_t arena_off))
{
    vm_lock();
    for (unsigned i = 0; i < 4u; ++i) if (g_map_hooks[i] == fn) g_map_hooks[i] = NULL;
    vm_unlock();
}
/* Map one virtual page onto an arena offset (a mirror of another page, or the trash page
 * to unmap it). Kernel helpers must use this rather than writing the table, so the guard
 * reverse map stays exact. */
void xk_mem_map_alias(uint32_t va, uint32_t arena_off) { map_page(va, arena_off); }

void xk_mem_init(uint32_t image_end)
{
    (void)image_end;
}

/* called by the runtime with the image location (virtual) before anything else */
void xk_mem_setup(uint32_t image_base, uint32_t image_size)
{
    g_image_lo = image_base & ~(XK_PAGE - 1);
    g_image_hi = (image_base + image_size + XK_PAGE - 1) & ~(XK_PAGE - 1);
    g_trash_off = XRAM_SIZE + (g_image_hi - g_image_lo);
    g_xpt = malloc((1u << 20) * sizeof(uint32_t));
    for (uint32_t p = 0; p < (1u << 20); ++p) g_xpt[p] = g_trash_off;
    xv_xpt_gen++;
    memset(g_vpage_of, 0xFF, sizeof g_vpage_of); memset(g_vpage_multi, 0, sizeof g_vpage_multi); g_nguards = 0;
    for (uint32_t va = 0; va < XRAM_SIZE; va += XK_PAGE) {
        map_page(va, va);                                         /* identity by default */
        map_page(0x80000000u + va, va);                           /* MmGetPhysicalAddress|0x80000000 alias */
        map_page(0xF0000000u + va, va);                           /* GPU/write-combined alias */
    }
    for (uint32_t va = g_image_lo; va < g_image_hi; va += XK_PAGE) map_page(va, XRAM_SIZE + (va - g_image_lo));
    g_img_base = 0;   /* set once g_xram exists (xk_mem_bind_arena); until then X_IMG must not be used */
    memset(g_phys_used, 0, sizeof g_phys_used);
    for (uint32_t pa = KERNEL_VA; pa < XRAM_SIZE; pa += XK_PAGE) g_phys_used[pa / XK_PAGE] = 1;   /* kernel area: identity, reserved */
    g_nvr = 0; g_npr = 0;
    memset(g_kunits, 0, sizeof g_kunits); g_khint = 0;
    /* the image's virtual range is reserved (never handed out) */
    g_vr[g_nvr++] = (vrange_t){ g_image_lo, g_image_hi - g_image_lo, 0xFFFFFFFFu };
    g_vr[g_nvr++] = (vrange_t){ KERNEL_VA, XRAM_SIZE - KERNEL_VA, 0xFFFFFFFFu };
}
uint32_t xk_mem_image_arena_offset(void) { return XRAM_SIZE; }
/* The guest pages an arena page holds (the tick snapshot's learning, dpl_tick.c): RAM pages from the reverse map (up to
 * two aliases), image pages by their fixed place after RAM; 0 for the trash page, the snapshot pool, unmapped RAM */
unsigned xk_mem_vpages_of(uint32_t arena_page, uint32_t out[2])
{
    unsigned n = 0;
    if (arena_page < NPAGES) {
        for (int k = 0; k < 2; ++k) if (g_vpage_of[arena_page][k] != NO_VPAGE) out[n++] = g_vpage_of[arena_page][k];
    } else if ((arena_page << 12) < g_trash_off) {
        out[n++] = (g_image_lo >> 12) + (arena_page - NPAGES);
    }
    return n;
}
extern uint8_t *g_xram;
/* Call after g_xram is allocated: fixes the flat base for constant image-address access (X_IMG*).
 * g_img_base + a == X_G(a) for every a in [g_image_lo, g_image_hi) (the image is mapped at arena
 * offset XRAM_SIZE and never remapped). */
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
uint32_t xv_page_epoch[XV_PAGE_EPOCH_ENTRIES], xv_page_count, xv_write_epoch = 1;
uint32_t xv_trash_off = 0xFFFFFFFFu;   /* arena offset of the trash page; set when the arena is bound */
uint32_t xv_watch_off, xv_watch_len;
#ifndef xv_cur_fn
extern volatile uint32_t xv_cur_fn __attribute__((weak));
#endif
void xv_watch_store(uint32_t address, uint32_t off)
{
    static unsigned logs; if (logs++ < 48)
        XK_LOG("[watch-store] guest=%08X arena=%08X fn=%08X epoch=%u\n", address, off, &xv_cur_fn ? xv_cur_fn : 0, xv_write_epoch);
}
void xv_mark_written(const void *host, uint32_t bytes)
{
    if (!bytes || (uintptr_t)host < (uintptr_t)g_xram) return;
    uintptr_t off = (uintptr_t)host - (uintptr_t)g_xram;
    if (xv_watch_len && off < xv_watch_off + xv_watch_len && off + bytes > xv_watch_off) {
        static unsigned logs; if (logs++ < 48)
            XK_LOG("[watch-host] arena=%08X bytes=%u caller=%p fn=%08X epoch=%u\n", (unsigned)off, bytes, __builtin_return_address(0), &xv_cur_fn ? xv_cur_fn : 0, xv_write_epoch);
    }
    for (uint32_t p = (uint32_t)(off >> 12), e = (uint32_t)((off + bytes - 1) >> 12); p <= e && p < xv_page_count; ++p)
        xv_page_epoch[p] = XV_HOST_EPOCH();   /* the tick thread's host writes carry its batch's stamp (xv_x86rt.h) */
}
#endif
static void guard_alias(uint32_t vp, uint32_t off)
{
    if (vp >= (1u << 20) || g_xpt[vp] != off) return;            /* not (or no longer) mapped there */
    if (g_nguards >= sizeof g_guards / sizeof g_guards[0]) { XK_LOG("page guard table full\n"); abort(); }
    g_guards[g_nguards].vpage = vp; g_guards[g_nguards].off = off; ++g_nguards;
    g_xpt[vp] = g_trash_off;
    xv_xpt_gen++;
    xpt_notes(vp, g_trash_off);
}
/* Guard or restore every virtual alias of a range of physical RAM pages (see the reverse
 * map above). Guarded aliases translate to the trash page; restoring puts each alias
 * back exactly where it was. */
void xv_guard_physical(uint32_t physical, uint32_t bytes, int guard)
{
    if (!bytes || physical >= XRAM_SIZE) return;
    uint32_t first = physical >> 12, last = (physical + bytes - 1) >> 12;
    if (last >= NPAGES) last = NPAGES - 1;
    if (guard) {
        int multi = 0;
        for (uint32_t page = first; page <= last; ++page) if (g_vpage_multi[page]) multi = 1;
        if (multi)                                                /* rare: one scan covers every page of the range */
            for (uint32_t vp = 0; vp < 0x80000u; ++vp) { uint32_t o = g_xpt[vp]; if (o < XRAM_SIZE && (o >> 12) >= first && (o >> 12) <= last) guard_alias(vp, o); }
        for (uint32_t page = first; page <= last; ++page) {
            uint32_t off = page << 12;
            guard_alias(0x80000u + page, off); guard_alias(0xF0000u + page, off);
            if (!multi) for (int k = 0; k < 2; ++k) if (g_vpage_of[page][k] != NO_VPAGE) guard_alias(g_vpage_of[page][k], off);
        }
    } else {
        for (unsigned i = 0; i < g_nguards;) {
            uint32_t page = g_guards[i].off >> 12;
            if (page >= first && page <= last) { g_xpt[g_guards[i].vpage] = g_guards[i].off; xpt_notes(g_guards[i].vpage, g_guards[i].off); g_guards[i] = g_guards[--g_nguards]; xv_xpt_gen++; }
            else ++i;
        }
    }
}
/* The physical address behind a guarded virtual address, or 0xFFFFFFFF if it is not guarded. */
uint32_t xv_guarded_physical(uint32_t address)
{
    uint32_t vp = address >> 12;
    for (unsigned i = 0; i < g_nguards; ++i) if (g_guards[i].vpage == vp) return g_guards[i].off | (address & 4095);
    return 0xFFFFFFFFu;
}
void xk_mem_bind_arena(void)
{
    g_img_base = g_xram + XRAM_SIZE - g_image_lo;
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
    xv_page_count = xk_mem_arena_size() / XK_PAGE + 1;
    if (xv_page_count > XV_PAGE_EPOCH_ENTRIES) { XK_LOG("arena %u pages exceeds the write-epoch table\n", xv_page_count); abort(); }
    xv_trash_off = g_trash_off;
#endif
}
uint32_t xk_mem_image_lo(void) { return g_image_lo; }
uint32_t xk_mem_image_hi(void) { return g_image_hi; }
/* The tick snapshot's pool (the port's dpl_snap_pool, Phase 4 ON mode): arena pages past the trash page that no guest
 * address maps - only a context's own page table (xctx.xpt) can reach them. Its size is set before the arena is
 * allocated (xk_mem_set_snap_pool; 0 = none, the default: nothing changes, the snapshots' arena included); the port
 * falls back to 0 when the bigger arena does not fit. */
static uint32_t g_snap_pool_bytes;
void xk_mem_set_snap_pool(uint32_t bytes) { g_snap_pool_bytes = (bytes + XK_PAGE - 1) & ~(XK_PAGE - 1); }
uint32_t xk_mem_snap_pool(uint32_t *pages)
{
    if (pages) *pages = g_snap_pool_bytes / XK_PAGE;
    return g_snap_pool_bytes ? g_trash_off + XK_PAGE : 0u;
}
uint32_t xk_mem_arena_size(void) { return g_trash_off + XK_PAGE + g_snap_pool_bytes; }

/* ---- physical --------------------------------------------------------------------------------- */
static int phys_range_free(uint32_t pa, uint32_t size) { for (uint32_t p = pa / XK_PAGE, n = size / XK_PAGE; n; --n, ++p) if (p >= NPAGES || g_phys_used[p]) return 0; return 1; }
static void phys_mark(uint32_t pa, uint32_t size, int used) { for (uint32_t p = pa / XK_PAGE, n = size / XK_PAGE; n; --n, ++p) g_phys_used[p] = (uint8_t)used; }

static uint32_t phys_alloc_unl(uint32_t size, uint32_t align, uint32_t lowest, uint32_t highest, int top_down);
uint32_t xk_phys_alloc(uint32_t size, uint32_t align, uint32_t lowest, uint32_t highest, int top_down)
{
    vm_lock(); const uint32_t a = phys_alloc_unl(size, align, lowest, highest, top_down); vm_unlock();
    return a;
}
static uint32_t phys_alloc_unl(uint32_t size, uint32_t align, uint32_t lowest, uint32_t highest, int top_down)
{
    size = (size + XK_PAGE - 1) & ~(XK_PAGE - 1);
    if (align < XK_PAGE) align = XK_PAGE;
    if (!size) return 0;
    if (highest == 0 || highest == 0xFFFFFFFFu || highest >= KERNEL_VA) highest = KERNEL_VA - 1;
    lowest &= 0x03FFFFFFu; highest &= 0x03FFFFFFu;
    uint32_t first = (lowest + align - 1) & ~(align - 1);
    if (highest + 1 < size) return 0;
    uint32_t last = ((highest + 1 - size) & ~(align - 1));
    if (first > last) return 0;
    if (top_down) { for (uint32_t a = last; ; a -= align) { if (phys_range_free(a, size)) { phys_mark(a, size, 1); memset(g_xram + a, 0, size); ARENA_WRITTEN(a, size); if (g_npr < MAX_RANGES) g_pr[g_npr++] = (prange_t){ a, size }; return a; } if (a < first + align) break; } }
    else { for (uint32_t a = first; a <= last; a += align) if (phys_range_free(a, size)) { phys_mark(a, size, 1); memset(g_xram + a, 0, size); ARENA_WRITTEN(a, size); if (g_npr < MAX_RANGES) g_pr[g_npr++] = (prange_t){ a, size }; return a; } }
    return 0;
}
int xk_phys_free(uint32_t pa)
{
    pa &= 0x03FFFFFFu;
    vm_lock();
    for (int i = 0; i < g_npr; ++i) if (g_pr[i].pa == pa) { phys_mark(pa, g_pr[i].size, 0); g_pr[i] = g_pr[--g_npr]; vm_unlock(); return 0; }
    vm_unlock();
    return -1;
}
static uint32_t phys_size(uint32_t pa) { pa &= 0x03FFFFFFu; for (int i = 0; i < g_npr; ++i) if (g_pr[i].pa == pa) return g_pr[i].size; return 0; }
static uint32_t phys_free_pages(void) { uint32_t n = 0; for (uint32_t p = 0; p < NPAGES; ++p) if (!g_phys_used[p]) n++; return n; }

/* ---- virtual --------------------------------------------------------------------------------------- */
static int vr_find(uint32_t va) { for (int i = 0; i < g_nvr; ++i) if (g_vr[i].va <= va && va < g_vr[i].va + g_vr[i].size) return i; return -1; }
static int vr_range_free(uint32_t va, uint32_t size) { for (int i = 0; i < g_nvr; ++i) if (va < g_vr[i].va + g_vr[i].size && g_vr[i].va < va + size) return 0; return va + size <= XRAM_SIZE && va >= 0x10000; }

static uint32_t virt_reserve(uint32_t size, uint32_t hint, int top_down)
{
    size = (size + XK_PAGE - 1) & ~(XK_PAGE - 1);
    if (hint) { hint &= ~(XK_PAGE - 1); if (vr_range_free(hint, size)) goto ok; return 0; }
    if (top_down) {
        /* Last fit, same 64 KB grid, just below the kernel area. Kernel-owned
         * guest objects (e.g. the DirectSound device) live here, away from the
         * game's heap which grows up from the image: the game frees and reuses
         * its own low virtual pages, and a stale pointer into one must never
         * land on a live kernel object we placed at the same address. */
        if (KERNEL_VA < g_image_hi + size) return 0;
        hint = KERNEL_VA - size;
        hint -= (hint - g_image_hi) % 0x10000;                 /* keep the g_image_hi + k*64 KB grid */
        for (; hint >= g_image_hi; hint -= 0x10000) if (vr_range_free(hint, size)) goto ok;
        return 0;
    }
    /* first fit, 64 KB granularity, above the image */
    for (hint = g_image_hi; hint + size <= KERNEL_VA; hint += 0x10000) if (vr_range_free(hint, size)) goto ok;
    return 0;
ok:
    if (g_nvr >= MAX_RANGES) return 0;
    g_vr[g_nvr++] = (vrange_t){ hint, size, 0 };
    return hint;
}
/* back [va, va+size) with private physical pages (top-down, so the game's fixed physical ranges stay free) */
static int virt_commit(uint32_t va, uint32_t size)
{
    /* Back the whole commit with ONE ascending run of arena pages when possible.  The per-page path below
     * hands out pages top-down, so consecutive virtual pages (heap, thread stacks) landed in DESCENDING
     * arena pages: any block crossing 4 KB was scrambled by host-contiguous copies (rep movs fast path,
     * HLE bulk readers) - e.g. the portal clipper's in-place polygon copy came back empty and whole map
     * clusters were culled.  With ascending runs, virtual order == arena order inside a commit. */
    {
        uint32_t need = 0;
        for (uint32_t p = va; p < va + size; p += XK_PAGE) if (!g_virt_committed[p / XK_PAGE]) need++;
        if (need) {
            uint32_t bytes = need * XK_PAGE, a = 0;
            for (uint32_t cand = (KERNEL_VA - bytes) & ~(XK_PAGE - 1); ; cand -= XK_PAGE) {
                if (phys_range_free(cand, bytes)) { a = cand; break; }
                if (cand < XK_PAGE) break;
            }
            if (a) {
                uint32_t q = a;
                for (uint32_t p = va; p < va + size; p += XK_PAGE) {
                    if (g_virt_committed[p / XK_PAGE]) continue;
                    g_phys_used[q / XK_PAGE] = 1; g_virt_committed[p / XK_PAGE] = 1;
                    memset(g_xram + q, 0, XK_PAGE); ARENA_WRITTEN(q, XK_PAGE); map_page(p, q); q += XK_PAGE;
                }
                return 0;
            }
        }
    }
    for (uint32_t p = va; p < va + size; p += XK_PAGE) {
        if (g_virt_committed[p / XK_PAGE]) continue;
        uint32_t pa = 0;
        static uint32_t hint = KERNEL_VA / XK_PAGE;
        for (uint32_t q = hint; q-- > 0; ) if (!g_phys_used[q]) { pa = q * XK_PAGE; hint = q; break; }
        if (!pa) { for (uint32_t q = KERNEL_VA / XK_PAGE; q-- > 0; ) if (!g_phys_used[q]) { pa = q * XK_PAGE; break; } }
        if (!pa) return -1;
        g_phys_used[pa / XK_PAGE] = 1; g_virt_committed[p / XK_PAGE] = 1;
        memset(g_xram + pa, 0, XK_PAGE); ARENA_WRITTEN(pa, XK_PAGE); map_page(p, pa);
    }
    return 0;
}
static void virt_release(uint32_t va, uint32_t size)
{
    for (uint32_t p = va; p < va + size; p += XK_PAGE) {
        if (g_virt_committed[p / XK_PAGE]) { uint32_t off = g_xpt[p >> 12]; if (off < XRAM_SIZE) g_phys_used[off / XK_PAGE] = 0; g_virt_committed[p / XK_PAGE] = 0; }
        map_page(p, p);
    }
}

/* generic helpers used by the kernel itself (stacks, TLS) */
static int mem_free_unl(uint32_t va);
static uint32_t mem_alloc_unl(uint32_t size, int top_down)
{
    uint32_t va = virt_reserve(size, 0, top_down);
    if (!va) return 0;
    if (virt_commit(va, (size + XK_PAGE - 1) & ~(XK_PAGE - 1)) != 0) { mem_free_unl(va); return 0; }
    return va;
}
uint32_t xk_mem_alloc(uint32_t size, uint32_t align, uint32_t lowest, uint32_t highest, int top_down)
{
    (void)align; (void)lowest; (void)highest; (void)top_down;
    vm_lock(); const uint32_t va = mem_alloc_unl(size, 0); vm_unlock();
    return va;
}

/* Kernel-owned, game-visible allocation placed high (just below the kernel area),
 * away from the game's low, reuse-prone heap. Freed with the same xk_mem_free. */
uint32_t xk_mem_alloc_high(uint32_t size, uint32_t align)
{
    (void)align;
    vm_lock(); const uint32_t va = mem_alloc_unl(size, 1); vm_unlock();
    return va;
}
static int mem_free_unl(uint32_t va)
{
    int i = vr_find(va);
    if (i < 0 || g_vr[i].flags == 0xFFFFFFFFu) return -1;
    virt_release(g_vr[i].va, g_vr[i].size); g_vr[i] = g_vr[--g_nvr]; return 0;
}
int xk_mem_free(uint32_t va) { vm_lock(); const int r = mem_free_unl(va); vm_unlock(); return r; }
uint32_t xk_mem_size(uint32_t va) { int i = vr_find(va); return i >= 0 ? g_vr[i].size : 0; }
uint32_t xk_mem_available(void) { return phys_free_pages() * XK_PAGE; }

/* Kernel objects remain identity-mapped; adjacent freed units can serve larger requests.
 * A spin lock around the pool: the D3D HLE's resource headers are allocated and freed from the game thread and, with
 * the draw passes on the render thread (DPL's dpl_offload.c), from that one too. */
static int g_klock;
static inline void klock(void) { while (__atomic_exchange_n(&g_klock, 1, __ATOMIC_ACQUIRE)) while (__atomic_load_n(&g_klock, __ATOMIC_RELAXED)) { } }
static inline void kunlock(void) { __atomic_store_n(&g_klock, 0, __ATOMIC_RELEASE); }
static uint32_t kalloc_locked(uint32_t size);
/* R443 (port, 11-15): FIXED DT evidence for a heap-order risk. The pool is one first-fit table from g_khint, shared by
 * every host thread, so with FIXED DT on (the replay mode) an allocation on another host thread (the draw passes' region
 * thread: D3D resource headers) that interleaves with the game thread's (DirectSound, WMA and Bink objects, whose
 * addresses the guest keeps) makes those addresses depend on thread timing. Counted (atomic), one [fail] line at the
 * first; no 5 s line (the kernel's 5 s block is xd3d.c's, not this file's), so the line repeats at the 10th, 100th, 1000th ...
 * call with the running count. Frees there count too (a free moves g_khint back, which moves the game thread's next first-fit
 * address just as an allocation does). Off: the switch test, one predictable branch. */
int xk_on_port_thread(void);                          /* xk_thread.c: the tick's or a foreign host thread, not core 0's */
#if defined(__vita__)
void xk_os_thread_name(char *out, unsigned cap);      /* vita/xk_os_vita_dpl.c */
#endif
static uint32_t g_kalloc_port_n;                      /* such calls (allocations and frees) */
static void __attribute__((noinline, cold)) kalloc_port_note(uint32_t size, int is_free)
{
    const uint32_t n = __atomic_add_fetch(&g_kalloc_port_n, 1u, __ATOMIC_RELAXED);
    uint32_t p10 = 1; while (p10 < n && p10 <= 100000000u) p10 *= 10u;
    if (n != p10) return;                              /* the 1st, 10th, 100th ... call: one line each */
    char who[32] = "?";
#if defined(__vita__)
    xk_os_thread_name(who, sizeof who);
#endif
    XK_LOG("[fixdt] [fail] %s of %u bytes on the %s thread (%u such calls so far): kernel-pool addresses now depend on thread timing\n",
           is_free ? "kfree" : "kalloc", (unsigned)size, strcmp(who, "dpl_region") ? who : "region", (unsigned)n);
}
uint32_t xk_kalloc(uint32_t size)
{
    if (xk_fixdt_on() && xk_on_port_thread()) kalloc_port_note(size, 0);   /* R443 (port, 11-15): FIXED DT (above) */
    klock(); uint32_t a = kalloc_locked(size); kunlock(); return a;
}
static uint32_t kalloc_locked(uint32_t size)
{
    if (!size) size = 1;
    if (size > XRAM_SIZE - KERNEL_VA) return 0;
    uint32_t need = (size + KPOOL_UNIT - 1) / KPOOL_UNIT;
    uint32_t run = 0;
    for (uint32_t i = g_khint; i < KPOOL_UNITS; ) {
        if (g_kunits[i]) { run = 0; i += g_kunits[i] >= KPOOL_FIXED ? 1 : g_kunits[i]; continue; }
        ++i;
        if (++run < need) continue;
        uint32_t start = i - need;
        g_kunits[start] = (uint16_t)need;
        for (uint32_t j = start + 1; j < i; ++j) g_kunits[j] = UINT16_MAX;
        /* Preserve earlier holes that were too small for this request. */
        if (start == g_khint) g_khint = i;
        uint32_t a = KERNEL_VA + start * KPOOL_UNIT;
        for (uint32_t z = a, left = need * KPOOL_UNIT; left; ) {   /* page by page (the tick's snapshot table: r257x) */
            uint32_t k = 4096u - (z & 0xFFFu);
            if (k > left) k = left;
            memset(X_GWN(z, k), 0, k);
            z += k; left -= k;
        }
        return a;
    }
    XK_LOG("kalloc: out of kernel memory\n"); return 0;
}
void xk_kfree(uint32_t addr)
{
    if (addr < KERNEL_VA || addr >= XRAM_SIZE || (addr & (KPOOL_UNIT - 1))) return;
    uint32_t start = (addr - KERNEL_VA) / KPOOL_UNIT;
    if (xk_fixdt_on() && xk_on_port_thread()) kalloc_port_note(0, 1);   /* R443 (port, 11-15): FIXED DT (kalloc_port_note) */
    klock();
    uint16_t n = g_kunits[start];
    if (!n || n >= KPOOL_FIXED) { kunlock(); return; } /* null, duplicate or interior free */
    memset(&g_kunits[start], 0, n * sizeof g_kunits[0]);
    if (start < g_khint) g_khint = start;
    kunlock();
}

/* Optional fixed physical ranges inside the kernel arena. Unused by default.
 * Reservation markers cannot be freed as allocations; release checks ownership
 * of the entire range before mutation. Existing guest bytes are preserved. */
static int kfixed_bounds(uint32_t address, uint32_t bytes)
{
    return address >= KERNEL_VA && address < XRAM_SIZE && bytes &&
           bytes <= XRAM_SIZE - address && !(address & (KPOOL_UNIT - 1)) &&
           !(bytes & (KPOOL_UNIT - 1));
}
int xk_kreserve_fixed(uint32_t address, uint32_t bytes)
{
    if (!kfixed_bounds(address, bytes)) return -1;
    uint32_t first = (address - KERNEL_VA) / KPOOL_UNIT, units = bytes / KPOOL_UNIT;
    for (uint32_t i = first; i < first + units; ++i) if (g_kunits[i]) return -1;
    for (uint32_t i = first; i < first + units; ++i) g_kunits[i] = KPOOL_FIXED;
    return 0;
}
int xk_krelease_fixed(uint32_t address, uint32_t bytes)
{
    if (!kfixed_bounds(address, bytes)) return -1;
    uint32_t first = (address - KERNEL_VA) / KPOOL_UNIT, units = bytes / KPOOL_UNIT;
    for (uint32_t i = first; i < first + units; ++i)
        if (g_kunits[i] != KPOOL_FIXED) return -1;
    memset(&g_kunits[first], 0, units * sizeof g_kunits[0]);
    if (first < g_khint) g_khint = first;
    return 0;
}

/* ---- exports ------------------------------------------------------------------------------------ */
/* PVOID MmAllocateContiguousMemoryEx(NumberOfBytes, LowestAcceptable, HighestAcceptable, Alignment, Protect) */
void xk_MmAllocateContiguousMemoryEx(xctx *c)
{
    uint32_t n = X_ARG(0), lo = X_ARG(1), hi = X_ARG(2), al = X_ARG(3);
    uint32_t a = xk_phys_alloc(n, al, lo, hi, 1);
    XK_LOG("MmAllocateContiguousMemoryEx(%u KB, %08X..%08X, align %X) -> %08X\n", n >> 10, lo, hi, al, a ? 0x80000000u | a : 0);
    c->r[0] = a ? 0x80000000u | a : 0; X_RET(5);
}
void xk_MmAllocateContiguousMemory(xctx *c) { uint32_t a = xk_phys_alloc(X_ARG(0), 0, 0, 0, 1); XK_LOG("MmAllocateContiguousMemory(%u KB) -> %08X\n", X_ARG(0) >> 10, a ? 0x80000000u | a : 0); c->r[0] = a ? 0x80000000u | a : 0; X_RET(1); }
void xk_MmFreeContiguousMemory(xctx *c) { xk_phys_free(X_ARG(0)); X_RET(1); }
void xk_MmAllocateSystemMemory(xctx *c) { uint32_t a = xk_mem_alloc(X_ARG(0), 0, 0, 0, 0); c->r[0] = a; X_RET(2); }
void xk_MmFreeSystemMemory(xctx *c) { xk_mem_free(X_ARG(0)); c->r[0] = X_ARG(1); X_RET(2); }
void xk_MmQueryAllocationSize(xctx *c) { uint32_t a = X_ARG(0); c->r[0] = (a & 0x80000000u) ? phys_size(a) : xk_mem_size(a); X_RET(1); }
void xk_MmGetPhysicalAddress(xctx *c) { uint32_t va = X_ARG(0); uint32_t off = g_xpt[va >> 12]; c->r[0] = (off < XRAM_SIZE ? off : (va & 0x03FFFFFFu)) | (va & 0xFFF); X_RET(1); }
void xk_MmPersistContiguousMemory(xctx *c) { X_RET(3); }
void xk_MmLockUnlockBufferPages(xctx *c) { X_RET(3); }
void xk_MmLockUnlockPhysicalPage(xctx *c) { X_RET(2); }
void xk_MmSetAddressProtect(xctx *c) { X_RET(3); }
void xk_MmQueryAddressProtect(xctx *c) { c->r[0] = 0x04; X_RET(1); }
void xk_MmIsAddressValid(xctx *c) { c->r[0] = g_xpt[X_ARG(0) >> 12] != g_trash_off; X_RET(1); }
void xk_MmMapIoSpace(xctx *c) { c->r[0] = X_ARG(0) | 0x80000000u; X_RET(3); }
void xk_MmUnmapIoSpace(xctx *c) { X_RET(2); }
void xk_MmClaimGpuInstanceMemory(xctx *c) { c->r[0] = 0x83FF0000u; X_RET(2); }
void xk_MmQueryStatistics(xctx *c)
{
    uint32_t s = X_ARG(0);
    if (X_M32(s) >= 36) {
        X_W32(s + 4) = NPAGES; X_W32(s + 8) = phys_free_pages(); X_W32(s + 12) = (NPAGES - phys_free_pages()) * XK_PAGE;
        X_W32(s + 16) = 0; X_W32(s + 20) = 0; X_W32(s + 24) = 0; X_W32(s + 28) = 0; X_W32(s + 32) = (g_image_hi - g_image_lo) / XK_PAGE;
        c->r[0] = STATUS_SUCCESS;
    } else c->r[0] = STATUS_INVALID_PARAMETER;
    X_RET(1);
}
/* NTSTATUS NtAllocateVirtualMemory(PVOID *BaseAddress, ULONG ZeroBits, PULONG RegionSize, ULONG AllocationType, ULONG Protect) */
static void nt_alloc_vm_unl(xctx *c);
void xk_NtAllocateVirtualMemory(xctx *c) { vm_lock(); nt_alloc_vm_unl(c); vm_unlock(); }   /* r264: under the lock */
static void nt_alloc_vm_unl(xctx *c)
{
    uint32_t pbase = X_ARG(0), psize = X_ARG(2), type = X_ARG(3);
    uint32_t base = X_M32(pbase), size = X_M32(psize);
    uint32_t va;
    if (base) {                                            /* commit (or re-reserve) inside an existing reservation */
        uint32_t lo = base & ~(XK_PAGE - 1), hi = (base + size + XK_PAGE - 1) & ~(XK_PAGE - 1);
        int i = vr_find(lo);
        if (i >= 0 && g_vr[i].flags != 0xFFFFFFFFu) { va = lo; }
        else { va = virt_reserve(hi - lo, lo, 0); if (!va) { XK_LOG("NtAllocateVirtualMemory: hint %08X busy\n", base); va = virt_reserve(hi - lo, 0, 0); } }
        if (!va) { c->r[0] = STATUS_NO_MEMORY; X_RET(5); }
        if ((type & 0x1000) && virt_commit(va, hi - lo) != 0) { c->r[0] = STATUS_NO_MEMORY; X_RET(5); }
        X_W32(pbase) = va; X_W32(psize) = hi - lo;
    } else {
        va = virt_reserve(size, 0, 0);
        if (!va) { XK_LOG("NtAllocateVirtualMemory: out of address space (%u KB)\n", size >> 10); c->r[0] = STATUS_NO_MEMORY; X_RET(5); }
        size = (size + XK_PAGE - 1) & ~(XK_PAGE - 1);
        if ((type & 0x1000) && virt_commit(va, size) != 0) { c->r[0] = STATUS_NO_MEMORY; X_RET(5); }
        X_W32(pbase) = va; X_W32(psize) = size;
    }
    XK_LOG("NtAllocateVirtualMemory(base %08X, %u KB, type %X) -> %08X\n", base, size >> 10, type, va);
    c->r[0] = STATUS_SUCCESS; X_RET(5);
}
void xk_NtFreeVirtualMemory(xctx *c)
{
    uint32_t base = X_M32(X_ARG(0)) & ~(XK_PAGE - 1), type = X_ARG(2);
    vm_lock();                                                                       /* r264 */
    if (type & 0x8000) mem_free_unl(base);                                           /* MEM_RELEASE */
    else if (type & 0x4000) { uint32_t n = (X_M32(X_ARG(1)) + XK_PAGE - 1) & ~(XK_PAGE - 1); virt_release(base, n); }   /* MEM_DECOMMIT */
    vm_unlock();
    c->r[0] = STATUS_SUCCESS; X_RET(3);
}
void xk_NtQueryVirtualMemory(xctx *c)
{
    uint32_t va = X_ARG(0), info = X_ARG(1); int i = vr_find(va);
    /* MEMORY_BASIC_INFORMATION { BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type } */
    X_W32(info) = va & ~(XK_PAGE - 1); X_W32(info + 4) = i >= 0 ? g_vr[i].va : 0; X_W32(info + 8) = 4;
    X_W32(info + 12) = i >= 0 ? g_vr[i].size : XK_PAGE; X_W32(info + 16) = i >= 0 ? 0x1000 : 0x10000; X_W32(info + 20) = 4; X_W32(info + 24) = 0x20000;
    c->r[0] = STATUS_SUCCESS; X_RET(3);
}
void xk_NtProtectVirtualMemory(xctx *c) { if (X_ARG(3)) X_W32(X_ARG(3)) = 4; c->r[0] = STATUS_SUCCESS; X_RET(4); }
void xk_ExAllocatePoolWithTag(xctx *c) { uint32_t n = X_ARG(0); c->r[0] = n >= XK_PAGE ? xk_mem_alloc(n, 0, 0, 0, 0) : xk_kalloc(n); X_RET(2); }
void xk_ExAllocatePool(xctx *c) { uint32_t n = X_ARG(0); c->r[0] = n >= XK_PAGE ? xk_mem_alloc(n, 0, 0, 0, 0) : xk_kalloc(n); X_RET(1); }
void xk_ExFreePool(xctx *c) { if (X_ARG(0) < KERNEL_VA) xk_mem_free(X_ARG(0)); else xk_kfree(X_ARG(0)); X_RET(1); }
void xk_ExQueryPoolBlockSize(xctx *c) { c->r[0] = X_ARG(0) < KERNEL_VA ? xk_mem_size(X_ARG(0)) : 64; X_RET(1); }
