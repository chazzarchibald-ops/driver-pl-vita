/* dpl_asyncrd.c - ASYNC ARCHIVE READS (material, 2026-11-02; results/staged_asyncrd/README.txt), menu row, default off.
 * The game's archive reader (0x1D7C00) is built for asynchronous I/O: it issues ReadFile with an OVERLAPPED (0x1D7460,
 * ERROR_IO_PENDING is success) and polls GetOverlappedResult with bWait 0 (0x241E4B, its only direct caller), trying
 * again at the next tick. xk_NtReadFile always finished the read inside the call, so a 5.4 MB read is 360-400 ms on
 * core 0 (device r387). With the row on, a read of the archive files over 32 KB goes to a worker off core 0:
 *  - xk_NtReadFile (xk_file.c) asks dpl_asyncrd_try on the game thread: yes = STATUS_PENDING, the OVERLAPPED's Internal
 *    stays the 0x103 the XDK's ReadFile stored. No = the old synchronous path, unchanged.
 *  - The worker reads in 128 KB slices (the I/O mutex and the card are free between them) and sets a private done flag.
 *    It never touches the OVERLAPPED.
 *  - The row of 0x241E4B (src/dpl_material_ovl_hle.c) calls dpl_asyncrd_poll first: on the polling thread, with an acquire
 *    on the done flag, it stores Information and Internal, and the function then runs as it always did. So the reader
 *    cannot see "done" before the data, and no other core stores into the OVERLAPPED.
 * The buffer is still written by another core while the game runs. So reads stay synchronous while a row that compares,
 * merges or protects guest memory is on (dpl_menu.c's k_async_block: the snapshot jobs, the unchecked parts, the MMU
 * rows, the arena in blocks), in-flight reads are finished before such a row takes effect (dpl_asyncrd_frame, at the frame
 * boundary before any job forks), and they stay synchronous outside game frames (menus, pause: one completion a poll
 * would slow them). NtClose waits for its file's reads (xk_file.c). DPL_ASYNCRD_HOST: test/asyncrd_host.h's shims. */
#include <stdint.h>
#include <string.h>
#include "dpl_hitch.h"                          /* R443 (port, 11-15): dpl_asyncrd_wait_us (HITCH LOG) */
#ifdef DPL_ASYNCRD_HOST
#include "asyncrd_host.h"
#else
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include "xv_x86rt.h"
#include "xk.h"
#include "dpl_menu.h"
extern void (*dpl_ovl_poll)(xctx *c);          /* src/dpl_material_ovl_hle.c */
extern int (*xk_file_async_read)(xk_obj *o, uint64_t pos, uint32_t buf, uint32_t len, uint32_t ovl);   /* xk_file.c */
extern void (*xk_file_async_close)(xk_obj *o);
int64_t xk_file_guest_read(xk_file *f, uint64_t pos, uint32_t buf, uint32_t len);
int dpl_cores_create(const char *name, SceKernelThreadEntry entry, int priority, int stack, int role);
extern int dpl_arena_blocks;                   /* vita/dpl_main.c: this boot's arena is made of 1 MB blocks */
extern const uint32_t xv_row_addrs[];          /* xv_fn_table.c: this build's rows */
extern const unsigned xv_row_count;
#define AR_NOW() sceKernelGetProcessTimeWide()
#define AR_SLEEP(us) sceKernelDelayThread(us)
static SceUID g_sema = -1;
static int ar_worker(SceSize args, void *argp);
static int ar_start_worker(void)
{
    g_sema = sceKernelCreateSema("dpl_asyncrd", 0, 0, 64, NULL);
    if (g_sema < 0) return -1;
    const int t = dpl_cores_create("dpl_asyncrd", ar_worker, 0x10000100 - 10, 0x10000, 2 /* DPL_ROLE_HELPER */);
    return t < 0 ? -1 : sceKernelStartThread(t, 0, NULL) < 0 ? -1 : 0;
}
#define AR_SIGNAL() sceKernelSignalSema(g_sema, 1)
#define AR_WAIT() sceKernelWaitSema(g_sema, 1, NULL)
#define AR_FRAME_CLASS() dpl_render_get(DPL_RS_FRAME)
#define AR_GUEST_TABLE_OK() (XV_HOST_XPT() == (const uint32_t *)g_xpt)
#define AR_PATH(o) ((o)->u.file.path)
#define AR_FILE(o) ((o)->u.file.f)
#define AR_LOG xk_os_log
#define AR_POLL_OVL(c) X_M32((c)->r[4] + 8u)
#define AR_PUBLISH(ovl, st, info) do { X_W32((ovl) + 4u) = (info); X_W32(ovl) = (st); } while (0)
#define AR_SET_POS(o, p) ((o)->u.file.pos = (p))
#define AR_REF(o) xk_obj_ref(o)
#define AR_DEREF(o) xk_obj_deref(o)
#define AR_ARENA_BLOCKS() dpl_arena_blocks
#endif

enum { AR_SLOTS = 16, AR_MIN = 32768, AR_SLICE = 128 * 1024, AR_FREE = 0, AR_QUEUED = 1, AR_DONE = 2 };
#define AR_ST_SUCCESS 0x00000000u
#define AR_ST_EOF 0xC0000011u
#define AR_ST_FAIL 0xC0000001u

int dpl_async_reads = 1;                       /* menu ASYNC ARCHIVE READS; r393: default on */

typedef struct {
    volatile uint32_t state;
    xk_obj *o; xk_file *f;
    uint64_t pos;
    uint32_t buf, len, ovl;
    int64_t got;                               /* the worker's result: bytes, or the first read's error */
    uint64_t t_issue, t_read_us;
} ar_slot;
static ar_slot g_s[AR_SLOTS];
static uint32_t g_head;                        /* the game thread's next slot */
static uint32_t g_tail;                        /* the worker's next slot */
static uint32_t g_inflight;                    /* issued and not yet published (the game thread's) */
static const char *g_block;                    /* the row that forces synchronous reads, or NULL (the game thread's) */
static int g_worker_state;                     /* 0 not made, 1 running, -1 failed */
/* the [io] async line (the game thread's, except where marked) */
static struct { unsigned n, refused_rows, refused_screen, refused_ring, inflight_max, closes_waited; uint64_t kb, wait_max_us, wait_sum_us; } g_st;
static volatile uint64_t g_st_read_us;         /* the worker's */

static int ar_is_archive(const char *path)     /* DRIVER4.L00 .. L09 */
{
    const size_t n = path ? strlen(path) : 0;
    return n >= 4 && path[n - 4] == '.' && (path[n - 3] == 'L' || path[n - 3] == 'l') && path[n - 2] == '0' && path[n - 1] >= '0' && path[n - 1] <= '9';
}

/* Game thread, from xk_NtReadFile: 1 = queued (STATUS_PENDING), 0 = read it synchronously as ever. */
int dpl_asyncrd_try(xk_obj *o, uint64_t pos, uint32_t buf, uint32_t len, uint32_t ovl)
{
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES)
    return 0;                                  /* the checked / stamping builds: the worker would stamp as core 0 */
#endif
    if (!dpl_async_reads || len <= AR_MIN || !ar_is_archive(AR_PATH(o))) return 0;
    if (g_block) { ++g_st.refused_rows; return 0; }
    if (AR_FRAME_CLASS() != 0) { ++g_st.refused_screen; return 0; }
    if (!AR_GUEST_TABLE_OK()) return 0;        /* a job's snapshot table: the worker would miss its shadows */
    ar_slot *s = &g_s[g_head % AR_SLOTS];
    if (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != AR_FREE) { ++g_st.refused_ring; return 0; }
    if (!g_worker_state) {
        g_worker_state = ar_start_worker() < 0 ? -1 : 1;
        if (g_worker_state < 0) AR_LOG("[fail] [io] ASYNC ARCHIVE READS: no worker thread - reads stay synchronous\n");
    }
    if (g_worker_state < 0) return 0;
    AR_REF(o);
    s->o = o; s->f = AR_FILE(o); s->pos = pos; s->buf = buf; s->len = len; s->ovl = ovl; s->got = 0; s->t_read_us = 0;
    s->t_issue = AR_NOW();
    __atomic_store_n(&s->state, AR_QUEUED, __ATOMIC_RELEASE);
    ++g_head; ++g_inflight;
    if (g_inflight > g_st.inflight_max) g_st.inflight_max = g_inflight;
    AR_SIGNAL();
    return 1;
}

/* The worker: slots in issue order; a slice at a time through the file layer's own read. */
#ifdef DPL_ASYNCRD_HOST
int ar_worker(unsigned args, void *argp)
#else
static int ar_worker(SceSize args, void *argp)
#endif
{
    (void)args; (void)argp;
    for (;;) {
        AR_WAIT();
        ar_slot *s = &g_s[g_tail % AR_SLOTS];
        if (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != AR_QUEUED) continue;   /* (cannot happen: a signal per slot) */
        const uint64_t t0 = AR_NOW();
        uint32_t done = 0;
        int64_t r = 0;
        while (done < s->len) {
            const uint32_t left = s->len - done, n = left < AR_SLICE ? left : AR_SLICE;
            r = xk_file_guest_read(s->f, s->pos + done, s->buf + done, n);
            if (r <= 0) break;
            done += (uint32_t)r;
            if ((uint32_t)r < n) break;
        }
        s->got = done ? (int64_t)done : r;
        const uint64_t us = AR_NOW() - t0;
        s->t_read_us = us;
        __atomic_add_fetch(&g_st_read_us, us, __ATOMIC_RELAXED);
        ++g_tail;
        __atomic_store_n(&s->state, AR_DONE, __ATOMIC_RELEASE);     /* last: everything above is seen with it */
    }
    return 0;
}

static void ar_free_slot(ar_slot *s)
{
    AR_DEREF(s->o);
    --g_inflight;
    __atomic_store_n(&s->state, AR_FREE, __ATOMIC_RELEASE);
}
/* The polling thread, from 0x241E4B's row: a finished read's status goes into its OVERLAPPED here. No read in flight:
 * one load. Not finished: nothing (Internal stays 0x103, the function answers ERROR_IO_INCOMPLETE as on the console). */
#ifndef DPL_ASYNCRD_HOST
void dpl_asyncrd_poll(xctx *c)
#else
void dpl_asyncrd_poll_ovl(uint32_t ovl)
#endif
{
    if (!g_inflight) return;
#ifndef DPL_ASYNCRD_HOST
    if (c->par) return;                        /* a job's or part's context: the queue is the game thread's */
    const uint32_t ovl = AR_POLL_OVL(c);
#endif
    for (unsigned i = 0; i < AR_SLOTS; ++i) {
        ar_slot *s = &g_s[i];
        if (s->ovl != ovl || __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != AR_DONE) continue;
        const int64_t got = s->got;
        const uint32_t st = got < 0 ? AR_ST_FAIL : got == 0 ? AR_ST_EOF : AR_ST_SUCCESS;
        if (got < 0) AR_LOG("[fail] [io] async read %s @%llu, %u B: 0x%08X\n", AR_PATH(s->o), (unsigned long long)s->pos, s->len, (unsigned)got);
        AR_PUBLISH(ovl, st, got > 0 ? (uint32_t)got : 0u);
        if (got > 0) AR_SET_POS(s->o, s->pos + (uint64_t)got);
        const uint64_t w = AR_NOW() - s->t_issue;
        ++g_st.n; g_st.kb += (got > 0 ? (uint64_t)got : 0u) >> 10; g_st.wait_sum_us += w;
        if (w > g_st.wait_max_us) g_st.wait_max_us = w;
        ar_free_slot(s);
        return;
    }
}
/* R443 (port, 11-15): HITCH LOG (dpl_hitch.c) - the game thread's time in ar_wait_done, us since boot (never reset; the
 * clock is read only when a read is still queued, so a call that waits for nothing costs nothing more) */
static uint64_t g_ar_wait_us;
uint64_t dpl_asyncrd_wait_us(void) { return g_ar_wait_us; }
/* Waits for the queued reads (of one file, or all): the game thread, briefly. */
static unsigned ar_wait_done(const xk_obj *o)
{
    unsigned waited = 0;
    uint64_t t0 = 0;
    for (unsigned i = 0; i < AR_SLOTS; ++i) {
        ar_slot *s = &g_s[i];
        if (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != AR_QUEUED || (o && s->o != o)) continue;
        ++waited;
        if (!t0) t0 = AR_NOW();                    /* R443 (port, 11-15): the first wait's start */
        while (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) == AR_QUEUED) AR_SLEEP(200);
    }
    if (t0) g_ar_wait_us += AR_NOW() - t0;
    return waited;
}
/* The game thread, from xk_NtClose: its file's reads finish first; a finished read nobody polled is dropped (nothing is
 * stored into its OVERLAPPED after the close). */
void dpl_asyncrd_close(xk_obj *o)
{
    if (!g_inflight) return;
    g_st.closes_waited += ar_wait_done(o);
    for (unsigned i = 0; i < AR_SLOTS; ++i)
        if (g_s[i].o == o && __atomic_load_n(&g_s[i].state, __ATOMIC_ACQUIRE) == AR_DONE) ar_free_slot(&g_s[i]);
}
/* Once a frame on the game thread, after the menu's rows applied (dpl_menu_frame), before any job forks. blocked: the
 * name of a row that forces synchronous reads, or NULL. */
void dpl_asyncrd_frame(const char *blocked)
{
#ifndef DPL_ASYNCRD_HOST
    static int hooked;
    if (!dpl_async_reads && !hooked) return;
    if (!hooked) {
        hooked = 1; dpl_ovl_poll = dpl_asyncrd_poll; xk_file_async_close = dpl_asyncrd_close;
        /* the completion point must be this build's row: without it a read would stay pending for ever */
        int row = 0;
        for (unsigned i = 0; i < xv_row_count && !row; ++i) row = xv_row_addrs[i] == 0x00241E4Bu;
        if (!row) { g_worker_state = -1; AR_LOG("[fail] [io] ASYNC ARCHIVE READS: 0x241E4B is not a row in this build - reads stay synchronous\n"); }
    }
    xk_file_async_read = dpl_async_reads && g_worker_state >= 0 ? dpl_asyncrd_try : NULL;
    if (AR_ARENA_BLOCKS() && !blocked) blocked = "arena1mb (this boot)";
#endif
    static const char *said = "?";             /* what the log last said; "off" is the row off */
    const int on = dpl_async_reads && g_worker_state >= 0;
    const char *now_says = !on ? "off" : blocked;
    if (now_says != said) {
        if (!on) AR_LOG("[io] ASYNC ARCHIVE READS: off\n");
        else if (blocked) AR_LOG("[io] ASYNC ARCHIVE READS: synchronous while %s is on\n", blocked);
        else AR_LOG("[io] ASYNC ARCHIVE READS: on\n");
        said = now_says;
    }
    if (blocked && g_inflight) ar_wait_done(NULL);        /* nothing lands after the row takes effect */
    g_block = blocked;
    static uint64_t last;
    const uint64_t now = AR_NOW();
    if (now - last < 5000000u) return;
    last = now;
    if (g_st.n | g_st.refused_rows | g_st.refused_screen | g_st.refused_ring)
        AR_LOG("[io] async 5 s: %u reads, %llu KB, worker read %llu ms, issue to done %llu ms on average, %llu ms at worst, up to %u in flight; "
               "synchronous instead: rows %u, menus %u, ring %u; closes waited %u\n",
               g_st.n, (unsigned long long)g_st.kb, (unsigned long long)(__atomic_exchange_n(&g_st_read_us, 0u, __ATOMIC_RELAXED) / 1000u),
               (unsigned long long)(g_st.n ? g_st.wait_sum_us / g_st.n / 1000u : 0u), (unsigned long long)(g_st.wait_max_us / 1000u), g_st.inflight_max,
               g_st.refused_rows, g_st.refused_screen, g_st.refused_ring, g_st.closes_waited);
    memset(&g_st, 0, sizeof g_st);
}
