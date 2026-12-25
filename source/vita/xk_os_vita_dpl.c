/* xk_os_vita_dpl.c - the Vita implementation of xk_os.h for the DPL port.
 *
 * Adapted from Xita's recomp/kernel/xk_os_vita.c (GPL-3.0, like this port): the same sceIo descriptor
 * cache with positional reads, clocks, scheduler event, and guest fibers as kernel threads passed a
 * semaphore baton (Xita found real hardware kills the process when a syscall runs on a hand-made stack).
 * Halo's pieces are gone (map-file profiling, checkpoint sizing, look sensitivity, lobby diagnostics, the
 * app's settings/benchmark/remote modules); the pad is the DualShock layout of the prototype DPL port
 * (rear touch top-left/right = White/Black, front touch bottom-left/right = L3/R3). */
#ifdef __vita__
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/audioout.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/error.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>

#include "xk_os.h"
#include "xk_read_retry.h"
#include "xk_audio.h"
#include "dpl_log.h"
#include "dpl_hitch.h"   /* R443 (port, 11-15): HITCH LOG's file and audio lock totals (xk_os_hitch_io, below) */
#include "dpl_menu.h"    /* R443 (port, 11-15): DPL_RS_SCALE_GAME, for PAD RECORD / REPLAY's DYNAMIC note */
#if __has_include("dpl_build_tag.h")
#include "dpl_build_tag.h"   /* R443 (port, 11-15): the revision, for pad_rec.txt's header line (as dpl_main.c) */
#endif
#ifndef DPL_BUILD_TAG
#define DPL_BUILD_TAG "R?"
#endif

void xk_os_log_batch(const char *text, unsigned length) { dpl_log_write(text, length); }
/* r354: a line longer than the 512-byte buffer is formatted again into a heap buffer of its own size (M7 10-29: the
 * long [m7] / timing lines lost their tails silently); no stack growth for the common case. If even that fails the
 * kept part ends in "[TRUNC]". dpl_logf's own 1 KB line is bypassed: the text goes straight to dpl_log_write. */
void xk_os_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap, ap2; va_start(ap, fmt); va_copy(ap2, ap);
    int n = vsnprintf(buf + 5, sizeof buf - 5, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return; }
    memcpy(buf, "[xk] ", 5);
    if (n < (int)sizeof buf - 5) { va_end(ap2); dpl_log_write(buf, (unsigned)n + 5u); return; }
    char *big = (char *)malloc((size_t)n + 6u);
    if (big) {
        memcpy(big, "[xk] ", 5);
        vsnprintf(big + 5, (size_t)n + 1u, fmt, ap2);
        va_end(ap2);
        dpl_log_write(big, (unsigned)n + 5u);
        free(big);
        return;
    }
    va_end(ap2);
    static const char tag[] = " [TRUNC]\n";
    memcpy(buf + sizeof buf - sizeof tag, tag, sizeof tag - 1);
    dpl_log_write(buf, sizeof buf - 1);
}

/* ---- files --------------------------------------------------------------------------------- */
/* Three caches, all under one mutex (the WMA decoder reads its track from another core):
 *  - media: one sceIo descriptor per PATH, shared by every guest handle on it and kept after the last
 *    close - DPL opens DRIVER4.L02/L03 thousands of times a mission (open, a few reads, close), and a
 *    sceIoOpen on the memory card is the cost of a frame.  The least recently used descriptor is closed
 *    once XK_FD_CACHE are live (SceIofilemgr's per-process table is small).  All I/O is positional.
 *  - blocks: 64 KB read-ahead blocks serving reads of up to 32 KB (the game's 2-4 KB record reads, often
 *    a header at one offset and the payload a few KB on), read-only media only.
 *  - stat: sceIoGetstat answers for paths under game/ (the disc never changes; NtCreateFile stats twice
 *    per open), including misses.
 * Writable handles (saves) bypass the block cache and drop any blocks cached for their path.
 * r3xx (material 10-30): BIG READ CACHE (dpl_io_bigcache, menu, default off) - 256 blocks (16 MB; 8 MB if that
 * allocation fails) serving reads of up to 1 MB too (the archive's chunk reads, > 32 KB, went straight to sceIo on
 * core 0); its blocks are taken in FIFO order so a run of missing blocks is one sceIoPread into adjacent slots.
 * The [io] line every 5 s (always on) sizes the big reads: game thread vs others, repeats, forward-sequential. */
typedef struct media {
    SceUID fd; int flags; char path[160];
    int refs;                                   /* guest handles on it; pool entries outlive refs == 0 */
    int pooled, writable, dirty;                /* dirty: written since its descriptor opened */
    uint32_t last_use;
    struct media *lru_prev, *lru_next;          /* descriptors live */
    uint32_t ph;                                /* [io] line: the path's hash (0: not yet) */
    uint64_t big_end;                           /* [io] line: where the last big read ended (0: none yet) */
} media;
struct xk_file { media *m; int64_t lsize; int wr; };   /* wr: ideas_1129 RESTART NOW (rev 2): opened for writing */
struct xk_dir  { SceUID d; };

#define XK_FD_CACHE 20
#define MEDIA_POOL 32
#define BLK_SHIFT 16
#define BLK_SIZE (1u << BLK_SHIFT)
#define BLK_SLOTS 32                            /* 2 MB */
#define BLK_MAX_REQ 32768u                      /* larger reads go straight to sceIo */
#define BIG_SLOTS 256                           /* BIG READ CACHE: 16 MB (128 = 8 MB if 16 MB is refused) */
#define BIG_MAX_REQ (1u << 20)                  /* BIG READ CACHE: reads up to 1 MB through the blocks */
#define STAT_CACHE 48

static media g_pool[MEDIA_POOL];
static media *g_lru_head, *g_lru_tail;
static int g_fds_live;
static int g_io_dirty;                          /* some open descriptor holds writes */
static int g_wr_open;                           /* ideas_1129 RESTART NOW (rev 2, Q18): guest handles open for writing (the I/O mutex) */
static char g_wr_path[160];                     /* ... and the last such open's path */
static void written_close(xk_file *f);          /* ideas_1129 RESTART NOW (verify 11-30): the guest's NtClose ends a write handle there */
extern void (*xk_file_written_close)(xk_file *f);
static uint32_t g_use_clock;
static SceUID g_io_mutex = -1;
static struct { media *m; uint64_t blk; uint32_t len, use; } g_blk[BIG_SLOTS];
static uint8_t *g_blk_mem;
/* the blocks in use: g_blk_n slots of g_blk_base (the 2 MB g_blk_mem, or g_big_mem while BIG READ CACHE is on) */
int dpl_io_bigcache = 0;                        /* menu BIG READ CACHE (dpl_menu.c); read under the I/O mutex */
static int g_big_seen, g_big_on, g_blk_n = BLK_SLOTS, g_big_next;   /* seen: the switch's value last acted on */
static uint8_t *g_blk_base, *g_big_mem;
static uint32_t g_big_slots;
static int io_game_thread(void);                /* the caller holds the guest baton (core 0's game) - the fibers' part */
static struct { char path[160]; int present, is_dir; uint64_t size, mtime; } g_stat[STAT_CACHE];
static unsigned g_stat_n, g_stat_next;
static struct { unsigned opens, pooled, reads, hits, fills, direct, verified, mismatches; } g_io;
/* DPL_IO_CACHE: 0 = every cache off (plain per-handle descriptors, as before r53), 1 = on (default),
 * 2 = on, and every cached read is repeated straight from the file and compared (mismatches logged). */
static int g_io_mode = -1, g_io_pool, g_io_blocks, g_io_stat;

static void io_lock(void)
{
    if (g_io_mutex < 0) {                                   /* first use: main thread, before the decoder exists */
        g_io_mutex = sceKernelCreateMutex("xk_io", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
        const char *e = getenv("DPL_IO_CACHE");
        g_io_mode = e ? atoi(e) : 1;
        /* each layer can also be turned off alone: DPL_IO_POOL=0, DPL_IO_BLOCKS=0, DPL_IO_STAT=0 */
        e = getenv("DPL_IO_POOL");   g_io_pool = g_io_mode && !(e && !atoi(e));
        e = getenv("DPL_IO_BLOCKS"); g_io_blocks = g_io_mode && !(e && !atoi(e));
        e = getenv("DPL_IO_STAT");   g_io_stat = g_io_mode && !(e && !atoi(e));
        for (int i = 0; i < MEDIA_POOL; ++i) g_pool[i].fd = -1;
        xk_os_log("[io] file caches: descriptor pool %s, read-ahead blocks %s%s, stat cache %s (DPL_IO_CACHE=%d); mutex %08X\n",
                  g_io_pool ? "on" : "off", g_io_blocks ? "on" : "off", g_io_blocks && g_io_mode == 2 ? " (verifying every cached read)" : "",
                  g_io_stat ? "on" : "off", g_io_mode, (unsigned)g_io_mutex);
    }
    if (g_io_mutex >= 0) sceKernelLockMutex(g_io_mutex, 1, NULL);
}
static void io_unlock(void) { if (g_io_mutex >= 0) sceKernelUnlockMutex(g_io_mutex, 1); }

static void lru_unlink(media *m)
{
    if (m->lru_prev) m->lru_prev->lru_next = m->lru_next; else if (g_lru_head == m) g_lru_head = m->lru_next;
    if (m->lru_next) m->lru_next->lru_prev = m->lru_prev; else if (g_lru_tail == m) g_lru_tail = m->lru_prev;
    m->lru_prev = m->lru_next = NULL;
}
static void lru_push_front(media *m)
{
    m->lru_next = g_lru_head; m->lru_prev = NULL;
    if (g_lru_head) g_lru_head->lru_prev = m;
    g_lru_head = m;
    if (!g_lru_tail) g_lru_tail = m;
}
static void fd_release(media *m)
{
    if (m->fd < 0) return;
    sceIoClose(m->fd); m->fd = -1; g_fds_live--; m->dirty = 0;
    lru_unlink(m);
}
static SceUID fd_acquire(media *m)
{
    if (m->fd >= 0) { lru_unlink(m); lru_push_front(m); return m->fd; }
    while (g_fds_live >= XK_FD_CACHE && g_lru_tail) fd_release(g_lru_tail);
    m->fd = sceIoOpen(m->path, m->flags, 0777);
    if (m->fd < 0) { xk_os_log("reopen %s failed %08X\n", m->path, (unsigned)m->fd); return m->fd; }
    g_fds_live++; lru_push_front(m);
    return m->fd;
}
static void blocks_drop(media *m) { for (int i = 0; i < g_blk_n; ++i) if (g_blk[i].m == m) g_blk[i].m = NULL; }
static void blocks_drop_path(const char *path)
{
    for (int i = 0; i < g_blk_n; ++i) if (g_blk[i].m && !strcmp(g_blk[i].m->path, path)) g_blk[i].m = NULL;
}
/* BIG READ CACHE on / off (from xk_os_read, under the mutex): every block is dropped; the big memory is freed when off */
static void blocks_switch(int on)
{
    for (int i = 0; i < BIG_SLOTS; ++i) g_blk[i].m = NULL;
    g_big_next = 0; g_big_seen = on;
    if (on) {
        g_big_slots = BIG_SLOTS;
        if (!g_big_mem) g_big_mem = malloc((size_t)BIG_SLOTS * BLK_SIZE);
        if (!g_big_mem) { g_big_slots = BIG_SLOTS / 2; g_big_mem = malloc((size_t)g_big_slots * BLK_SIZE); }
        if (!g_big_mem) {   /* stays small; g_big_seen keeps it from retrying every read */
            xk_os_log("[io] BIG READ CACHE: no memory for %u MB or %u MB - stays off\n", BIG_SLOTS * BLK_SIZE >> 20, (BIG_SLOTS / 2) * BLK_SIZE >> 20);
            g_big_on = 0; g_blk_n = BLK_SLOTS; g_blk_base = g_blk_mem;
            return;
        }
        g_big_on = 1; g_blk_n = (int)g_big_slots; g_blk_base = g_big_mem;
        xk_os_log("[io] BIG READ CACHE on: %u blocks x 64 KB = %u MB, reads up to %u KB through them\n",
                  g_big_slots, g_big_slots * BLK_SIZE >> 20, BIG_MAX_REQ >> 10);
    } else {
        free(g_big_mem); g_big_mem = NULL;
        g_big_on = 0; g_blk_n = BLK_SLOTS; g_blk_base = g_blk_mem;
        xk_os_log("[io] BIG READ CACHE off: 2 MB, reads up to 32 KB through the blocks\n");
    }
}

/* R443 (port, 11-15): HITCH LOG (dpl/dpl_hitch.c) - the game thread's file time as running totals for its records, never
 * reset: every xk_os_read (io_note's us, the I/O mutex wait included: one add a read, always), and while the log is on the
 * opens, stats and writes (two clock reads each; off: one load a call), with the slowest open's file name since the last
 * take. Only the game thread (io_game_thread: the guest fiber holding the baton) adds; dpl_hitch.c reads on it too. */
static struct { uint64_t read_us, open_us, stat_us, write_us; uint32_t reads, opens, slow_us; char slow[24]; } g_hio;
extern int dpl_hitch_log __attribute__((weak));   /* dpl/dpl_hitch.c: the menu's HITCH LOG */
static inline int hitch_on(void) { return &dpl_hitch_log != NULL && dpl_hitch_log; }
static void hitch_open_note(const char *path, uint64_t us)
{
    if (!io_game_thread()) return;
    g_hio.open_us += us; ++g_hio.opens;
    if (us > g_hio.slow_us) {
        const char *b = path;
        for (const char *p = path; *p; ++p) if (*p == '/' || *p == ':' || *p == '\\') b = p + 1;
        g_hio.slow_us = us > 0xFFFFFFFEu ? 0xFFFFFFFEu : (uint32_t)us;
        snprintf(g_hio.slow, sizeof g_hio.slow, "%s", b);
    }
}
void xk_os_hitch_io(dpl_hitch_io_t *o)               /* the game thread, at the frame start: the totals; the slowest open taken */
{
    o->read_us = g_hio.read_us; o->open_us = g_hio.open_us; o->stat_us = g_hio.stat_us; o->write_us = g_hio.write_us;
    o->reads = g_hio.reads; o->opens = g_hio.opens; o->slow_us = g_hio.slow_us;
    memcpy(o->slow_name, g_hio.slow, sizeof o->slow_name);
    o->slow_name[sizeof o->slow_name - 1] = 0;
    g_hio.slow_us = 0; g_hio.slow[0] = 0;
}

static xk_file *os_open_now(const char *path, int write, int create, int truncate, int *err_is_missing)   /* R443 (port, 11-15): xk_os_open's body */
{
    int flags = write ? SCE_O_RDWR : SCE_O_RDONLY;
    if (create) flags |= SCE_O_CREAT;
    if (truncate) flags |= SCE_O_TRUNC;
    io_lock();
    g_io.opens++;
    media *m = NULL;
    if (g_io_pool && !write && !create && !truncate) {      /* read-only: share the pool entry for this path */
        media *victim = NULL;
        for (int i = 0; i < MEDIA_POOL; ++i) {
            media *p = &g_pool[i];
            if (p->path[0] && !strcmp(p->path, path)) { m = p; break; }
            if (p->refs == 0 && (!victim || !p->path[0] || (victim->path[0] && p->last_use < victim->last_use))) victim = p;
        }
        if (m) {
            if (m->fd < 0 && fd_acquire(m) < 0) m = NULL;    /* the path vanished (reopen failed) */
            else g_io.pooled++;
        } else if (victim) {
            m = victim;
            fd_release(m); blocks_drop(m);
            memset(m, 0, sizeof *m);
            m->fd = -1; m->pooled = 1;
            snprintf(m->path, sizeof m->path, "%s", path);
            m->flags = flags;
            if (fd_acquire(m) < 0) { m->path[0] = 0; m = NULL; }
        }
        if (!m) { io_unlock(); if (err_is_missing) *err_is_missing = 1; return NULL; }
    } else {
        while (g_fds_live >= XK_FD_CACHE && g_lru_tail) fd_release(g_lru_tail);
        SceUID fd = sceIoOpen(path, flags, 0777);
        if (fd < 0) { io_unlock(); if (err_is_missing) *err_is_missing = 1; return NULL; }
        m = calloc(1, sizeof *m);
        m->fd = fd; m->writable = write || create || truncate || !g_io_mode;   /* writable: never block-cached */
        m->flags = flags & ~(SCE_O_CREAT | SCE_O_TRUNC);     /* a later reopen must not recreate or clobber */
        snprintf(m->path, sizeof m->path, "%s", path);
        g_fds_live++; lru_push_front(m);
        if (write || create || truncate) blocks_drop_path(path);   /* readers of this path must not see stale data */
    }
    m->refs++; m->last_use = ++g_use_clock;
    xk_file *f = calloc(1, sizeof *f);
    f->m = m; f->lsize = -1;
    if (write || create || truncate) {          /* ideas_1129 RESTART NOW: a write handle until the guest's NtClose (written_close) */
        f->wr = 1; ++g_wr_open; snprintf(g_wr_path, sizeof g_wr_path, "%s", path);
        xk_file_written_close = written_close;  /* (verify 11-30) the NtClose hook from the first write OPEN, not only the first write */
    }
    if (g_io.opens % 2000 == 0)
        xk_os_log("[io] opens %u (pooled %u) reads %u: block hits %u fills %u direct %u; verified %u, %u mismatched; %d fds live\n",
                  g_io.opens, g_io.pooled, g_io.reads, g_io.hits, g_io.fills, g_io.direct, g_io.verified, g_io.mismatches, g_fds_live);
    io_unlock();
    return f;
}
xk_file *xk_os_open(const char *path, int write, int create, int truncate, int *err_is_missing)
{
    if (__builtin_expect(!hitch_on(), 1)) return os_open_now(path, write, create, truncate, err_is_missing);
    const uint64_t t0 = sceKernelGetProcessTimeWide();   /* R443 (port, 11-15): HITCH LOG on - the open timed, the I/O mutex wait included */
    xk_file *f = os_open_now(path, write, create, truncate, err_is_missing);
    hitch_open_note(path, sceKernelGetProcessTimeWide() - t0);
    return f;
}
void xk_os_close(xk_file *f)
{
    if (!f) return;
    io_lock();
    media *m = f->m;
    m->refs--;
    if (f->wr) --g_wr_open;                     /* ideas_1129 RESTART NOW (a handle the guest's NtClose did not end) */
    if (!m->pooled) { fd_release(m); blocks_drop(m); free(m); }   /* pool entries keep their descriptor for the next open */
    io_unlock();
    free(f);
}
static int64_t file_read_once(void *handle, uint64_t pos, void *buf, uint32_t n)
{
    return sceIoPread(*(SceUID *)handle, buf, n, (SceOff)pos);
}
static int64_t direct_read(media *m, uint64_t pos, void *buf, uint32_t n)
{
    SceUID fd = fd_acquire(m);
    if (fd < 0) return -1;
    unsigned retries;
    g_io.direct++;
    return xk_read_retry(&fd, pos, buf, n, file_read_once, &retries);
}
static unsigned g_fill_blocks;                  /* [io] line: blocks read in (a big-cache fill reads a run of them) */
/* The block holding file offset pos, read in if missing; NULL when the read failed. */
static int block_get(media *m, uint64_t blk)
{
    int victim = -1;
    for (int i = 0; i < BLK_SLOTS; ++i) {
        if (g_blk[i].m == m && g_blk[i].blk == blk) { g_blk[i].use = ++g_use_clock; g_io.hits++; return i; }
        if (victim < 0 || !g_blk[i].m || (g_blk[victim].m && g_blk[i].use < g_blk[victim].use)) victim = i;
    }
    if (!g_blk_mem) { g_blk_mem = malloc((size_t)BLK_SLOTS * BLK_SIZE); if (!g_blk_mem) return -1; }
    g_blk_base = g_blk_mem;
    SceUID fd = fd_acquire(m);
    if (fd < 0) return -1;
    int64_t got = sceIoPread(fd, g_blk_mem + (size_t)victim * BLK_SIZE, BLK_SIZE, (SceOff)(blk << BLK_SHIFT));
    if (got < 0) { g_blk[victim].m = NULL; return -1; }
    g_io.fills++; g_fill_blocks++;
    g_blk[victim].m = m; g_blk[victim].blk = blk; g_blk[victim].len = (uint32_t)got; g_blk[victim].use = ++g_use_clock;
    return victim;
}
static int blk_find(media *m, uint64_t blk)
{
    for (int i = 0; i < g_blk_n; ++i) if (g_blk[i].m == m && g_blk[i].blk == blk) return i;
    return -1;
}
/* BIG READ CACHE: the block blk; when missing, it and the missing blocks after it (up to last, the request's last
 * block) are read with ONE sceIoPread into the next FIFO slots, which are adjacent (the run stops at the array's end). */
static int big_get(media *m, uint64_t blk, uint64_t last)
{
    int s = blk_find(m, blk);
    if (s >= 0) { g_io.hits++; return s; }
    if ((uint32_t)g_big_next >= g_big_slots) g_big_next = 0;
    uint32_t k = 1;
    while (blk + k <= last && (uint32_t)g_big_next + k < g_big_slots && blk_find(m, blk + k) < 0) ++k;
    const int first = g_big_next;
    for (uint32_t i = 0; i < k; ++i) g_blk[first + (int)i].m = NULL;   /* their memory is about to be overwritten */
    SceUID fd = fd_acquire(m);
    if (fd < 0) return -1;
    int64_t got = sceIoPread(fd, g_big_mem + (size_t)first * BLK_SIZE, k * BLK_SIZE, (SceOff)(blk << BLK_SHIFT));
    if (got < 0) return -1;
    g_io.fills++; g_fill_blocks += k;
    for (uint32_t i = 0; i < k; ++i) {
        const int64_t left = got - (int64_t)i * BLK_SIZE;
        g_blk[first + (int)i].m = m; g_blk[first + (int)i].blk = blk + i; g_blk[first + (int)i].use = ++g_use_clock;
        g_blk[first + (int)i].len = left <= 0 ? 0u : left >= (int64_t)BLK_SIZE ? BLK_SIZE : (uint32_t)left;
    }
    g_big_next = first + (int)k;
    return first;
}
static int64_t cached_read(media *m, uint64_t pos, void *buf, uint32_t n)
{
    uint32_t done = 0;
    while (done < n) {
        uint64_t at = pos + done, blk = at >> BLK_SHIFT;
        uint32_t off = (uint32_t)(at & (BLK_SIZE - 1)), want = n - done;
        if (want > BLK_SIZE - off) want = BLK_SIZE - off;
        int s = g_big_on ? big_get(m, blk, (pos + n - 1u) >> BLK_SHIFT) : block_get(m, blk);
        if (s < 0) {                                        /* fall back to the plain read for the rest */
            int64_t r = direct_read(m, at, (uint8_t *)buf + done, n - done);
            return r < 0 ? (done ? (int64_t)done : r) : (int64_t)(done + (uint32_t)r);
        }
        if (g_blk[s].len <= off) break;                     /* past EOF */
        uint32_t take = g_blk[s].len - off; if (take > want) take = want;
        memcpy((uint8_t *)buf + done, g_blk_base + (size_t)s * BLK_SIZE + off, take);
        done += take;
        if (take < want) break;                             /* short block: EOF inside it */
    }
    return done;
}
/* The [io] line, every 5 s while there are reads (always on; material 10-30). A "big" read is over 32 KB - the
 * archive's chunk reads, which went straight to sceIo before BIG READ CACHE. "game" = the thread holding the guest
 * baton (core 0); "other" = the WMA decoder and the rest. us = the whole xk_os_read, the I/O mutex wait included.
 * "read before" = the big read's first 64 KB block was touched by an earlier big read this session (a lossy
 * 16 K-entry hash: a lower bound); "sequential" = it starts 0..64 KB after the same file's last big read ended. */
enum { IO_SEEN = 16384 };
static uint32_t g_seen[IO_SEEN];
static struct {
    uint64_t t0, sec, sec_us, worst_sec_us, big_max;
    uint64_t big_b[2], big_us[2], small_us[2], direct_us;
    unsigned big_n[2], small_n[2], direct_n, big_rep, big_seq, big_fwd, hits0, fills0, blocks0;
} g_iw;
static uint32_t io_seen_key(media *m, uint64_t blk)
{
    if (!m->ph) { uint32_t h = 2166136261u; for (const char *p = m->path; *p; ++p) h = (h ^ (uint8_t)*p) * 16777619u; m->ph = h | 1u; }
    return (m->ph ^ ((uint32_t)blk * 0x9E3779B1u)) | 1u;
}
uint32_t xk_io_game_reads(void) { return g_hio.reads + g_hio.opens; }   /* FREEZE REPORT (port, 12-24; dpl/dpl_freeze.inc): a load's sign of life */
static void io_note(media *m, uint64_t pos, uint32_t n, int cached, uint64_t us, uint64_t now)
{
    const int g = io_game_thread() ? 0 : 1;
    if (!g) { g_hio.read_us += us; ++g_hio.reads; }   /* R443 (port, 11-15): HITCH LOG's running total (one add) */
    if (!g_iw.t0) { g_iw.t0 = now; g_iw.hits0 = g_io.hits; g_iw.fills0 = g_io.fills; g_iw.blocks0 = g_fill_blocks; }
    if (n > BLK_MAX_REQ) {
        g_iw.big_n[g]++; g_iw.big_b[g] += n; g_iw.big_us[g] += us;
        if (n > g_iw.big_max) g_iw.big_max = n;
        if (!g) {
            if (now / 1000000u != g_iw.sec) { g_iw.sec = now / 1000000u; g_iw.sec_us = 0; }
            g_iw.sec_us += us;
            if (g_iw.sec_us > g_iw.worst_sec_us) g_iw.worst_sec_us = g_iw.sec_us;
        }
        const uint64_t b0 = pos >> BLK_SHIFT, b1 = (pos + n - 1u) >> BLK_SHIFT;
        uint32_t key = io_seen_key(m, b0);
        if (g_seen[(key >> 7) & (IO_SEEN - 1)] == key) g_iw.big_rep++;
        for (uint64_t b = b0; b <= b1; ++b) { key = io_seen_key(m, b); g_seen[(key >> 7) & (IO_SEEN - 1)] = key; }
        if (m->big_end && pos >= m->big_end) { if (pos - m->big_end <= BLK_SIZE) g_iw.big_seq++; else g_iw.big_fwd++; }
        m->big_end = pos + n;
    } else {
        g_iw.small_n[g]++; g_iw.small_us[g] += us;
    }
    if (!cached) { g_iw.direct_n++; g_iw.direct_us += us; }
    if (now - g_iw.t0 < 5000000u) return;
    xk_os_log("[io] 5 s: big reads (> 32 KB) game %u / %llu KB / %llu us (largest %llu KB, worst second %llu us), other %u / %llu KB / %llu us;"
              " of them %u start in a block read before, %u sequential, %u forward further; small reads game %u / %llu us, other %u / %llu us;"
              " uncached %u / %llu us; BIG READ CACHE %s: block hits %u, fills %u (%u blocks)\n",
              g_iw.big_n[0], (unsigned long long)(g_iw.big_b[0] >> 10), (unsigned long long)g_iw.big_us[0], (unsigned long long)(g_iw.big_max >> 10),
              (unsigned long long)g_iw.worst_sec_us, g_iw.big_n[1], (unsigned long long)(g_iw.big_b[1] >> 10), (unsigned long long)g_iw.big_us[1],
              g_iw.big_rep, g_iw.big_seq, g_iw.big_fwd, g_iw.small_n[0], (unsigned long long)g_iw.small_us[0], g_iw.small_n[1],
              (unsigned long long)g_iw.small_us[1], g_iw.direct_n, (unsigned long long)g_iw.direct_us, g_big_on ? "on" : "off",
              g_io.hits - g_iw.hits0, g_io.fills - g_iw.fills0, g_fill_blocks - g_iw.blocks0);
    memset(&g_iw, 0, sizeof g_iw);
}
int64_t xk_os_read(xk_file *f, uint64_t pos, void *buf, uint32_t n)
{
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    io_lock();
    media *m = f->m;
    g_io.reads++;
    m->last_use = ++g_use_clock;
    if ((dpl_io_bigcache != 0) != g_big_seen) blocks_switch(dpl_io_bigcache != 0);   /* menu BIG READ CACHE */
    int cached = g_io_blocks && n <= (g_big_on ? BIG_MAX_REQ : BLK_MAX_REQ) && !m->writable && f->lsize < 0;
    {   /* material (10-30, K5a-c): a kernel read into a page dpl_mmu_debug.c protected would return an error, not fault:
         * it opens those pages until the next frame first (off: one load) */
        extern void dpl_mmu_kwrite(void *host, uint32_t n) __attribute__((weak));
        if (dpl_mmu_kwrite) dpl_mmu_kwrite(buf, n); }
    int64_t r = cached ? cached_read(m, pos, buf, n) : direct_read(m, pos, buf, n);
    if (r < 0) {   /* material (10-30): a failed read was silent (xk_file.c returns it to the guest) */
        static unsigned fails;
        if (fails++ < 20 || !(fails % 1000))
            xk_os_log("[fail] [io] read %s @%llu, %u B: 0x%08X (%u failed reads so far)\n", m->path, (unsigned long long)pos, n,
                      (unsigned)r, fails);
    }
    if (cached && g_io_mode == 2 && n <= BLK_MAX_REQ) {   /* verify: the same bytes straight from the file */
        static uint8_t check[BLK_MAX_REQ];
        int64_t r2 = direct_read(m, pos, check, n);
        g_io.verified++;
        if (r2 != r || (r > 0 && memcmp(check, buf, (size_t)r))) {
            uint32_t at = 0;
            while (r > 0 && r2 > 0 && at < (uint32_t)(r < r2 ? r : r2) && check[at] == ((uint8_t *)buf)[at]) at++;
            if (g_io.mismatches++ < 30)
                xk_os_log("[io] MISMATCH %s @%llu len %u: cached %lld vs file %lld, first difference at +%u\n",
                          m->path, (unsigned long long)pos, n, (long long)r, (long long)r2, at);
            if (r2 >= 0) { memcpy(buf, check, (size_t)r2); r = r2; }   /* hand the guest the file's bytes */
        }
    }
    if (f->lsize >= 0) {                                  /* logical size set by SetEndOfFile: zero-fill */
        if (r < 0) r = 0;
        if ((uint64_t)r < n && pos + (uint64_t)r < (uint64_t)f->lsize) {
            uint64_t want = (uint64_t)f->lsize - pos; if (want > n) want = n;
            memset((uint8_t *)buf + r, 0, (size_t)(want - (uint64_t)r));
            r = (int64_t)want;
        }
    }
    {   const uint64_t now = sceKernelGetProcessTimeWide();
        io_note(m, pos, n, cached, now - t0, now); }
    io_unlock();
    return r;
}
/* r398: the guest closed a written file: close its descriptor now, so the card's entry holds the real size even if
 * the power goes before anything else touches the file. A later use reopens by path. */
extern void (*xk_file_written_close)(xk_file *f);
static void written_close(xk_file *f)
{
    io_lock();
    media *m = f->m;
    if (f->wr) { f->wr = 0; --g_wr_open; }      /* ideas_1129 RESTART NOW (verify 11-30): the guest's NtClose ends the write handle. DPL
                                                 * never frees a guest file object (xita/recomp/kernel/xk_file.c: balanced_lifetime off,
                                                 * the creator's reference kept), so xk_os_close never runs for it; wr cleared, so a later
                                                 * xk_os_close does not count it again */
    int was = m->dirty;
    if (was) fd_release(m);
    io_unlock();
    if (was) xk_os_log("[io] written file closed with its handle: %s\n", m->path);
}
/* r405: the calling thread's name, for xk_foreign_register's log lines */
void xk_os_thread_name(char *out, unsigned cap)
{
    SceKernelThreadInfo ti;
    memset(&ti, 0, sizeof ti);
    ti.size = sizeof ti;
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) >= 0) snprintf(out, cap, "%s", ti.name);
    else snprintf(out, cap, "?");
}
static int64_t os_write_now(xk_file *f, uint64_t pos, const void *buf, uint32_t n)   /* R443 (port, 11-15): xk_os_write's body */
{
    xk_file_written_close = written_close;
    io_lock();
    media *m = f->m;
    SceUID fd = fd_acquire(m);
    if (fd < 0) { io_unlock(); return -1; }
    int64_t r = sceIoPwrite(fd, buf, n, (SceOff)pos);
    if (r > 0) { m->dirty = 1; g_io_dirty = 1; }
    if (r > 0 && f->lsize >= 0 && (int64_t)(pos + (uint64_t)r) > f->lsize) f->lsize = (int64_t)(pos + (uint64_t)r);
    blocks_drop_path(m->path);
    io_unlock();
    return r;
}
int64_t xk_os_write(xk_file *f, uint64_t pos, const void *buf, uint32_t n)
{
    if (__builtin_expect(!hitch_on(), 1)) return os_write_now(f, pos, buf, n);
    const uint64_t t0 = sceKernelGetProcessTimeWide();   /* R443 (port, 11-15): HITCH LOG on - the write timed (a save's) */
    const int64_t r = os_write_now(f, pos, buf, n);
    if (io_game_thread()) g_hio.write_us += sceKernelGetProcessTimeWide() - t0;
    return r;
}
int64_t xk_os_size(xk_file *f)
{
    if (f->lsize >= 0) return f->lsize;
    io_lock();
    SceUID fd = fd_acquire(f->m);
    if (fd < 0) { io_unlock(); return 0; }
    SceOff cur = sceIoLseek(fd, 0, SCE_SEEK_CUR), end = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, cur, SCE_SEEK_SET);
    io_unlock();
    return end;
}
/* exFAT has no sparse files: keep a pre-sized file's length logical (reads past the physical end are zero,
 * a write past it extends the file for real), as Xita does */
int xk_os_truncate(xk_file *f, uint64_t size) { f->lsize = (int64_t)size; return 0; }
int xk_os_flush(xk_file *f)
{
    const uint64_t t0 = hitch_on() ? sceKernelGetProcessTimeWide() : 0u;   /* R443 (port, 11-15): HITCH LOG on - the card commit timed (a write) */
    io_lock(); if (f->m->fd >= 0) sceIoSyncByFd(f->m->fd, 0); io_unlock();
    if (t0 && io_game_thread()) g_hio.write_us += sceKernelGetProcessTimeWide() - t0;
    return 0;
}
/* r397: the card's directory entry shows a written file's size only once its descriptor closes, and NtClose keeps
 * descriptors open (XK_FD_CACHE), so a directory read right after a save saw 0 bytes and the game took the save for
 * a damaged one. Close written descriptors first; the handles reopen by path (flags without CREAT/TRUNC). */
static void dirty_close(void)
{
    if (!g_io_dirty) return;
    io_lock();
    unsigned closed = 0;
    for (media *m = g_lru_head, *next; m; m = next) {
        next = m->lru_next;
        if (m->dirty) { fd_release(m); closed++; }
    }
    g_io_dirty = 0;
    io_unlock();
    if (closed) xk_os_log("[io] %u written file(s) closed before a directory read or stat\n", closed);
}
static int os_stat_now(const char *path, int *is_dir, uint64_t *size, uint64_t *mtime_100ns)   /* R443 (port, 11-15): xk_os_stat's body */
{
    if (g_io_mode < 0) { io_lock(); io_unlock(); }         /* reads DPL_IO_CACHE */
    int cacheable = g_io_stat && strstr(path, "/game/") != NULL && strlen(path) < 160;   /* the disc image: immutable */
    if (cacheable) {
        io_lock();
        for (unsigned i = 0; i < g_stat_n; ++i) {
            if (strcmp(g_stat[i].path, path)) continue;
            int present = g_stat[i].present;
            if (present) { if (is_dir) *is_dir = g_stat[i].is_dir; if (size) *size = g_stat[i].size; if (mtime_100ns) *mtime_100ns = g_stat[i].mtime; }
            io_unlock();
            return present ? 0 : -1;
        }
        io_unlock();
    } else dirty_close();
    SceIoStat st;
    int present = sceIoGetstat(path, &st) >= 0;
    uint64_t mtime = 0;
    if (present) { SceUInt64 t = 0; sceRtcGetTick((SceDateTime *)&st.st_mtime, (SceRtcTick *)&t); mtime = t * 10; }
    if (cacheable) {
        io_lock();
        unsigned i = g_stat_n < STAT_CACHE ? g_stat_n++ : g_stat_next++ % STAT_CACHE;
        snprintf(g_stat[i].path, sizeof g_stat[i].path, "%s", path);
        g_stat[i].present = present;
        g_stat[i].is_dir = present && SCE_S_ISDIR(st.st_mode);
        g_stat[i].size = present ? (uint64_t)st.st_size : 0;
        g_stat[i].mtime = mtime;
        io_unlock();
    }
    if (!present) return -1;
    if (is_dir) *is_dir = SCE_S_ISDIR(st.st_mode);
    if (size) *size = (uint64_t)st.st_size;
    if (mtime_100ns) *mtime_100ns = mtime;
    return 0;
}
int xk_os_stat(const char *path, int *is_dir, uint64_t *size, uint64_t *mtime_100ns)
{
    if (__builtin_expect(!hitch_on(), 1)) return os_stat_now(path, is_dir, size, mtime_100ns);
    const uint64_t t0 = sceKernelGetProcessTimeWide();   /* R443 (port, 11-15): HITCH LOG on - the stat timed (NtCreateFile's, the cache's misses) */
    const int r = os_stat_now(path, is_dir, size, mtime_100ns);
    if (io_game_thread()) g_hio.stat_us += sceKernelGetProcessTimeWide() - t0;
    return r;
}
/* A path that is removed or replaced must not keep serving the old file from a pooled descriptor. */
static void pool_forget(const char *path)
{
    io_lock();
    for (int i = 0; i < MEDIA_POOL; ++i) {
        media *p = &g_pool[i];
        if (!p->path[0] || strcmp(p->path, path)) continue;
        fd_release(p); blocks_drop(p);
        if (p->refs == 0) p->path[0] = 0;                   /* free the slot; open handles reopen by path */
    }
    blocks_drop_path(path);
    io_unlock();
}
int xk_os_unlink(const char *path) { pool_forget(path); return sceIoRemove(path) < 0 ? -1 : 0; }
int xk_os_mkdir(const char *path) { int r = sceIoMkdir(path, 0777); return (r < 0 && r != (int)0x80010011) ? -1 : 0; }   /* EEXIST is fine */
int xk_os_rmdir(const char *path) { return sceIoRmdir(path) < 0 ? -1 : 0; }
int xk_os_rename(const char *from, const char *to) { pool_forget(from); pool_forget(to); return sceIoRename(from, to) < 0 ? -1 : 0; }
xk_dir *xk_os_opendir(const char *path)
{
    dirty_close();
    SceUID d = sceIoDopen(path);
    if (d < 0) return NULL;
    xk_dir *x = calloc(1, sizeof *x); x->d = d; return x;
}
int xk_os_readdir(xk_dir *d, char *name, unsigned cap, int *is_dir, uint64_t *size)
{
    SceIoDirent e; memset(&e, 0, sizeof e);
    if (sceIoDread(d->d, &e) <= 0) return 0;
    snprintf(name, cap, "%s", e.d_name);
    *is_dir = SCE_S_ISDIR(e.d_stat.st_mode); *size = (uint64_t)e.d_stat.st_size;
    return 1;
}
void xk_os_closedir(xk_dir *d) { if (d) { sceIoDclose(d->d); free(d); } }
int xk_os_freespace(const char *path, uint64_t *free_bytes, uint64_t *total_bytes)
{
    (void)path;
    *free_bytes = 1ull << 30; *total_bytes = 4ull << 30;
    return 0;
}

/* ---- time ---------------------------------------------------------------------------------- */
uint64_t xk_os_time_100ns(void)
{
    SceRtcTick t; sceRtcGetCurrentTick(&t);               /* microseconds since 0001-01-01 */
    return (t.tick - 50491123200000000ull) * 10;          /* to 100 ns since 1601 */
}
uint64_t xk_os_monotonic_us(void) { return sceKernelGetProcessTimeWide(); }
void xk_os_sleep_us(uint64_t us) { sceKernelDelayThread(us > 0xFFFFFFFFull ? 0xFFFFFFFFu : (SceUInt)us); }

static int g_scheduler_event = -2;
int xk_os_scheduler_prepare(void)
{
    int previous = __atomic_load_n(&g_scheduler_event, __ATOMIC_ACQUIRE);
    if (previous != -2) return previous >= 0;
    int id = sceKernelCreateEventFlag("xk_completion", 0, 0, NULL);
    __atomic_store_n(&g_scheduler_event, id, __ATOMIC_RELEASE);
    return id >= 0;
}
void xk_os_scheduler_notify(void)
{
    int id = __atomic_load_n(&g_scheduler_event, __ATOMIC_ACQUIRE);
    if (id >= 0) sceKernelSetEventFlag(id, 1);
}
void xk_os_scheduler_wait(uint64_t us)
{
    int id = __atomic_load_n(&g_scheduler_event, __ATOMIC_ACQUIRE);
    if (id < 0) { xk_os_sleep_us(us); return; }
    SceUInt timeout = us > UINT32_MAX ? UINT32_MAX : (SceUInt)us;
    unsigned bits;
    int rc = sceKernelWaitEventFlag(id, 1, SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR_PAT, &bits, &timeout);
    if (rc < 0 && timeout) xk_os_sleep_us(timeout > 1000 ? 1000 : timeout);
}

/* ---- fibers -------------------------------------------------------------------------------- */
/* One kernel thread per guest thread; exactly one runs at a time (cooperative), handing a semaphore baton. */
struct xk_fiber { SceUID thid; SceUID wake; void (*entry)(void *); void *arg; int dead; unsigned idx; };
static xk_fiber g_main_fiber = { -1, -1, NULL, NULL, 0, 0 };
static xk_fiber *g_current = &g_main_fiber;
/* Who holds core 0: the guest threads take turns (one baton), so the time each holds it - waits inside it
 * included - per stats period, and the hand-overs. Index 0 is the game's main thread, then creation order. */
#define FIBER_STATS 32
static uint64_t g_fiber_held[FIBER_STATS], g_fiber_since;
static unsigned g_fiber_switches, g_fiber_count = 1;
void xk_os_fiber_stats(char *out, unsigned cap)
{
    uint64_t now = sceKernelGetProcessTimeWide(), tot = 0;
    if (g_fiber_since) { g_fiber_held[g_current->idx < FIBER_STATS ? g_current->idx : FIBER_STATS - 1] += now - g_fiber_since; g_fiber_since = now; }
    for (unsigned i = 0; i < FIBER_STATS; ++i) tot += g_fiber_held[i];
    unsigned n = (unsigned)snprintf(out, cap, "%u guest threads, %u hand-overs:", g_fiber_count, g_fiber_switches);
    for (unsigned i = 0; i < FIBER_STATS && n + 24 < cap; ++i)
        if (g_fiber_held[i] && tot) n += (unsigned)snprintf(out + n, cap - n, " #%u %.1f%%", i, 100.0 * (double)g_fiber_held[i] / (double)tot);
    memset(g_fiber_held, 0, sizeof g_fiber_held); g_fiber_switches = 0;
}
int g_dpl_guest_core = SCE_KERNEL_CPU_MASK_USER_0;       /* all guest threads share one core (dpl_main.c) */

static void fiber_park(xk_fiber *f)
{
    /* r416 (port, 11-10): the baton wait ignored errors, so a spurious one (the r353 VM-profiler mechanism: a wake while the
     * fiber was VM-suspended) let a fiber run without the baton, beside the one holding it. Retried as dpl_jobs.h's waits:
     * the semaphore really gone (UNKNOWN_SEMA_ID / WAIT_DELETE) ends the wait as before; others are counted, 1 ms back-off
     * every 1000 in a row. No error: today's path. */
    extern void dpl_ho_wait_err(int r, unsigned streak) __attribute__((weak));
    for (unsigned streak = 0;;) {
        const int r = sceKernelWaitSema(f->wake, 1, NULL);
        if (r >= 0 || r == (int)0x80028101 || r == (int)0x80028006) break;
        ++streak;
        if (dpl_ho_wait_err) dpl_ho_wait_err(r, streak);
        else if (streak % 1000u == 0) sceKernelDelayThread(1000);
    }
    if (f->dead) sceKernelExitThread(0);
}
/* Guest threads run x86 code: IEEE float behaviour as on the Xbox (denormals kept, NaNs propagated). The
 * Vita starts threads in ARM "RunFast" mode (FPSCR FZ and DN set); Xita's bit-exact SSE helpers (minps,
 * maxps, cmpss, cmpps) refuse to run under those controls and return without finishing the instruction -
 * skipping its `ret n` - so the caller's stack came back 8 bytes off and DPL's mission start called through
 * a null object (TRAP at 0). Halo 2 sets its MXCSR through LDMXCSR, which Xita maps; DPL never does. */
static void x86_float_mode(void)
{
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    fpscr &= ~0x03000000u;                          /* DN (25), FZ (24) off */
    __asm__ volatile("vmsr fpscr, %0" :: "r"(fpscr));
}
static int fiber_thread(SceSize args, void *argp)
{
    (void)args;
    xk_fiber *f = *(xk_fiber **)argp;
    x86_float_mode();
    fiber_park(f);
    f->entry(f->arg);
    xk_os_log("fiber entry returned - switching to scheduler\n");
    xk_os_fiber_switch(&g_main_fiber);
    return 0;
}
static SceUID g_main_thid = -1;                 /* the main fiber's host thread (the first fiber_create's caller) */
static int io_game_thread(void)
{
    const xk_fiber *f = g_current;
    const SceUID t = f->thid >= 0 ? f->thid : g_main_thid;
    return t >= 0 && t == sceKernelGetThreadId();
}
xk_fiber *xk_os_fiber_create(void (*entry)(void *), void *arg, size_t host_stack)
{
    if (g_main_fiber.wake < 0) g_main_fiber.wake = sceKernelCreateSema("xk_main", 0, 0, 1, NULL);
    if (g_main_thid < 0 && g_current == &g_main_fiber) g_main_thid = sceKernelGetThreadId();
    xk_fiber *f = calloc(1, sizeof *f);
    f->entry = entry; f->arg = arg; f->idx = g_fiber_count++;
    f->wake = sceKernelCreateSema("xk_fiber", 0, 0, 1, NULL);
    {   /* r291: the VM attribute (dpl_vmprof.c: the fiber can be sampled), a plain retry when refused */
        extern int dpl_vmprof_attr(void) __attribute__((weak));
        const int vm_attr = dpl_vmprof_attr ? dpl_vmprof_attr() : 0;
        f->thid = sceKernelCreateThread("xk_fiber", fiber_thread, sceKernelGetThreadCurrentPriority(),
                                        (SceSize)host_stack, vm_attr, g_dpl_guest_core, NULL);
        if (f->thid < 0 && vm_attr)
            f->thid = sceKernelCreateThread("xk_fiber", fiber_thread, sceKernelGetThreadCurrentPriority(),
                                            (SceSize)host_stack, 0, g_dpl_guest_core, NULL);
    }
    if (f->thid < 0) { xk_os_log("fiber: sceKernelCreateThread failed %08X\n", (unsigned)f->thid); free(f); return NULL; }
    sceKernelStartThread(f->thid, sizeof f, &f);
    { extern void dpl_cores_watch(const char *, int, int) __attribute__((weak));   /* dpl_cores.c: timed with the game */
      if (dpl_cores_watch) dpl_cores_watch("guest fiber", f->thid, 0 /* DPL_ROLE_GAME */); }
    xk_os_log("guest thread #%u: fiber started (xk_os_fiber_stats)\n", f->idx);
    return f;
}
/* B3 (M4 v2, P-1): the hand-off join's S window belongs to S's fiber - every fiber here is a host thread of its own, so
 * another fiber's D3D calls would be neither deferred nor closers. While a window is open (xd3d.c's xd3d_s_hot.window,
 * one load), the fiber giving the baton away closes it first (dpl_offload.c: join, replay, counted as "fiber"; a
 * return when it is not S's fiber). */
struct xd3d_s_hot { int window; uint32_t tp; uint32_t pad[14]; };
extern struct xd3d_s_hot xd3d_s_hot __attribute__((weak));
void dpl_offload_s_leave(void) __attribute__((weak));
void xk_os_fiber_switch(xk_fiber *to)
{
    xk_fiber *from = g_current;
    if (from == to) return;
    if (__builtin_expect(&xd3d_s_hot != NULL && xd3d_s_hot.window != 0, 0) && dpl_offload_s_leave) dpl_offload_s_leave();
    {   uint64_t now = sceKernelGetProcessTimeWide();
        if (g_fiber_since) g_fiber_held[from->idx < FIBER_STATS ? from->idx : FIBER_STATS - 1] += now - g_fiber_since;
        g_fiber_since = now; g_fiber_switches++; }
    g_current = to;
    sceKernelSignalSema(to->wake, 1);
    fiber_park(from);
}
xk_fiber *xk_os_fiber_current(void) { return g_current; }
xk_fiber *xk_os_fiber_main(void) { return &g_main_fiber; }
int xk_os_fiber_thid(const xk_fiber *f) { return f ? f->thid : -1; }   /* r295: dpl_vmprof.c (a fiber's host thread) */
void xk_os_fiber_destroy(xk_fiber *f)
{
    if (!f || f == &g_main_fiber) return;
    f->dead = 1;
    sceKernelSignalSema(f->wake, 1);
    sceKernelWaitThreadEnd(f->thid, NULL, NULL);
    sceKernelDeleteThread(f->thid);
    sceKernelDeleteSema(f->wake);
    free(f);
}

/* ---- input: sceCtrl (+ touch) -> Xbox gamepad ---------------------------------------------- */
/* xk_os_pad: buttons = wButtons (DPAD_UP 1, DOWN 2, LEFT 4, RIGHT 8, START 0x10, BACK 0x20, LTHUMB 0x40,
 * RTHUMB 0x80); analog[8] = A, B, X, Y, BLACK, WHITE, LTRIGGER, RTRIGGER. */
static SceTouchPanelInfo g_panel[2];
static void pad_init(void)
{
    static int init;
    if (init) return;
    init = 1;
    /* both: sceCtrlPeekBufferPositiveExt2 follows the Ext sampling mode (prototype port, 13 Oct) */
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
    for (int p = SCE_TOUCH_PORT_FRONT; p <= SCE_TOUCH_PORT_BACK; p++) {
        sceTouchSetSamplingState(p, SCE_TOUCH_SAMPLING_STATE_START);
        if (sceTouchGetPanelInfo(p, &g_panel[p]) < 0) memset(&g_panel[p], 0, sizeof g_panel[p]);
    }
}
/* bit 0 top left, 1 top right, 2 bottom left, 3 bottom right */
static unsigned touch_quarters(int port)
{
    const SceTouchPanelInfo *pi = &g_panel[port];
    SceTouchData t;
    unsigned q = 0;
    if (pi->maxAaX <= pi->minAaX || sceTouchPeek(port, &t, 1) < 0) return 0;
    int midx = (pi->minAaX + pi->maxAaX) / 2, midy = (pi->minAaY + pi->maxAaY) / 2;
    for (unsigned i = 0; i < t.reportNum && i < SCE_TOUCH_MAX_REPORT; i++)
        q |= 1u << ((t.report[i].y >= midy) * 2 + (t.report[i].x >= midx));
    return q;
}
/* 0..255 stick reading -> Xbox thumb value. A resting Vita stick reads around 127/123 and drifts a little,
 * so within 24 of the centre it is the centre (the THUG Vita port uses the same deadzone). */
static int16_t axis(unsigned v, int flip)
{
    int c = flip ? 255 - (int)v : (int)v;
    if (c > 128 - 24 && c < 128 + 24) return 0;
    return (int16_t)(c * 257 - 32768);
}

/* Injected presses, for testing on the console without anyone holding it (the THUG Vita port's harness does
 * the same): ux0:data/DPLVita/pad_inject.txt holds button names separated by spaces or lines - up down left
 * right start back a b x y l r black white lup ldown lleft lright, `name*ms` to hold longer, `wait*ms` to pause.
 * Looked for twice a second; read, deleted, then played one press at a time, each held 150 ms with 250 ms
 * between. tools/vita_deploy.py press <names...> writes it.
 * R443 (port, 11-15): dpl_pad_inject (menu PAD INJECT FILE) gates the look: in R440 it cost 2.4-5.2 ms each (a sceIoOpen
 * of the usually missing file, on the game thread), 66-82 % of all pad read time. Presses already read still play.
 * R443b (port, 11-16): the look runs on the helper thread dpl_padinj (core 3, the logger's priority; made at the first pad
 * read with PAD INJECT FILE on). R442 device run t1 (vita/runs/r442/t1/dpl.log lines 4335-4921): with the card busy (the
 * streamer's 6.5 MB of async reads in 5 s) the look took 44-140 ms each on the game thread, 9 in 5 s, and frames of
 * 430-610 ms; with the card idle 4.1-4.6 ms. The thread looks twice a second while the switch is on and no file waits for the
 * game thread; a file found is read, deleted and parsed there into g_injs, then published (g_inj_ready, release). The game
 * thread never calls the card for it: with no press playing it reads g_inj_ready (acquire) and takes the presses over (a
 * copy). A file found while presses play waits until the last one and its 250 ms gap are over, and a file found before the
 * switch went off waits until it is on again (before R443b both stayed on the card until then). A failed read or delete
 * is a [fail] line at the take. If the thread can't be made, the game thread looks itself, as before ([fail] line, once). */
#define INJECT_FILE "ux0:data/DPLVita/pad_inject.txt"
int dpl_pad_inject = 1;   /* PAD INJECT FILE: 1 = look for pad_inject.txt twice a second (R443 (port, 11-15): as before; vita_deploy.py press needs it), 0 = never look */
/* R428 (port, telemetry; plan A10): the pad read's parts in us, summed over every real read (pad_poll_now), for the 5 s
 * "[pad] read split" line (pad_split_report). The spans run end to end from xk_os_pad_poll's clock read to the read's end,
 * so they add up to its dpl_pad_read_us: ctrl = pad_init + sceCtrlPeekBufferPositiveExt2; corner = touch_corner's front
 * sceTouchPeek (with the menu linked); menu = dpl_menu_pad; rear / front = touch_quarters' sceTouchPeek of each panel
 * (not when the menu takes the pad); inject = the button mapping + inject(), whose pad_inject.txt look (twice a second)
 * is also counted and timed alone (files / file). Each span holds ~1 us of its own clock read: 5 clock reads more a read
 * than before with the menu linked (3 without it, 2 when the menu takes the pad, none when the ctrl read fails), 1 more a look. */
typedef struct { uint64_t ctrl, corner, menu, rear, front, inject, file; uint32_t files; } pad_split;
static pad_split g_ps;
typedef struct { char name[8]; unsigned ms; } inj_press;
static inj_press g_inj[64];
static int g_ninj, g_iinj;
static uint64_t g_inj_next, g_inj_check, g_inj_until;
static void inject_press(xk_os_pad *p, const char *b)
{
    if (!strcmp(b, "up")) p->buttons |= 1; else if (!strcmp(b, "down")) p->buttons |= 2;
    else if (!strcmp(b, "left")) p->buttons |= 4; else if (!strcmp(b, "right")) p->buttons |= 8;
    else if (!strcmp(b, "start")) p->buttons |= 0x10; else if (!strcmp(b, "back")) p->buttons |= 0x20;
    else if (!strcmp(b, "a")) p->analog[0] = 255; else if (!strcmp(b, "b")) p->analog[1] = 255;
    else if (!strcmp(b, "x")) p->analog[2] = 255; else if (!strcmp(b, "y")) p->analog[3] = 255;
    else if (!strcmp(b, "black")) p->analog[4] = 255; else if (!strcmp(b, "white")) p->analog[5] = 255;
    else if (!strcmp(b, "l")) p->analog[6] = 255; else if (!strcmp(b, "r")) p->analog[7] = 255;
    else if (!strcmp(b, "lup")) p->ly = 32767; else if (!strcmp(b, "ldown")) p->ly = -32767;
    else if (!strcmp(b, "lleft")) p->lx = -32767; else if (!strcmp(b, "lright")) p->lx = 32767;
}
/* one look (either thread): 1 = the file was there - read, deleted, its presses in out[0 .. *nout) (0 for an empty file);
 * *rd / *rm = sceIoRead's and sceIoRemove's results (R443b review: the game thread logs a [fail] for either < 0) */
static int inj_look(inj_press *out, int *nout, int *rd, int *rm)
{
    const SceUID fd = sceIoOpen(INJECT_FILE, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    char buf[1024];
    const int n = sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    *rd = n;
    *rm = sceIoRemove(INJECT_FILE);
    int k = 0;
    if (n > 0) {
        buf[n] = 0;
        char *save = NULL;                       /* strtok_r: the helper thread parses too (strtok's state is shared) */
        for (char *t = strtok_r(buf, " \t\r\n,", &save); t && k < 64; t = strtok_r(NULL, " \t\r\n,", &save)) {
            char *star = strchr(t, '*');
            out[k].ms = star ? (unsigned)atoi(star + 1) : 150;
            if (star) *star = 0;
            snprintf(out[k].name, sizeof out[k].name, "%s", t);
            k++;
        }
    }
    *nout = k;
    return 1;
}
/* R443b: the helper thread's side. g_injs / g_ninjs are the thread's while g_inj_ready is 0 and the game thread's while it
 * is 1 (the release / acquire pair on it orders the copy). g_inj_looks / g_inj_look_us: the thread's looks, for the 5 s line. */
static inj_press g_injs[64];
static int g_ninjs, g_inj_rd, g_inj_rm;          /* the thread's last file: presses, sceIoRead's and sceIoRemove's results */
static int g_inj_ready;                          /* atomic: 1 = g_injs holds a file's presses for the game thread */
static uint32_t g_inj_looks;                     /* atomics (the helper thread adds, the 5 s line reads) */
static uint64_t g_inj_look_us;
static int g_inj_mode;                           /* game thread: 0 no thread yet, 1 the thread looks, -1 not made: the game thread looks */
static int inj_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        sceKernelDelayThread(500000);            /* twice a second, as the game thread's look was */
        if (!__atomic_load_n(&dpl_pad_inject, __ATOMIC_RELAXED) || __atomic_load_n(&g_inj_ready, __ATOMIC_ACQUIRE)) continue;
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        const int got = inj_look(g_injs, &g_ninjs, &g_inj_rd, &g_inj_rm);
        __atomic_add_fetch(&g_inj_look_us, sceKernelGetProcessTimeWide() - t0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_inj_looks, 1u, __ATOMIC_RELAXED);
        if (got) __atomic_store_n(&g_inj_ready, 1, __ATOMIC_RELEASE);
    }
    return 0;
}
static void inj_start(void)                      /* game thread, once (the first pad read with PAD INJECT FILE on) */
{
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c: a helper's core */
    const SceUID t = dpl_cores_create ? dpl_cores_create("dpl_padinj", inj_thread, 191, 0x4000, 2 /* DPL_ROLE_HELPER */)
                                      : sceKernelCreateThread("dpl_padinj", inj_thread, 191, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    const int s = t >= 0 ? sceKernelStartThread(t, 0, NULL) : (int)t;
    if (s < 0) {
        xk_os_log("[pad] [fail] inject: the helper thread dpl_padinj not made (0x%08X): the game thread looks for %s itself, "
                  "twice a second (4 ms a look, up to 140 ms with the card busy)\n", (unsigned)s, INJECT_FILE);
        if (t >= 0) sceKernelDeleteThread(t);
        g_inj_mode = -1;
        return;
    }
    g_inj_mode = 1;
    xk_os_log("[pad] inject: %s looked for on the helper thread dpl_padinj, twice a second while PAD INJECT FILE is on\n", INJECT_FILE);
}
static void inj_fails(int rd, int rm)           /* game thread: a look's read / delete failures ([fail] lines) */
{
    if (rd < 0) xk_os_log("[pad] [fail] inject: reading %s returned 0x%08X: 0 presses from it\n", INJECT_FILE, (unsigned)rd);
    if (rm < 0) xk_os_log("[pad] [fail] inject: deleting %s returned 0x%08X: it plays again at the next look\n", INJECT_FILE, (unsigned)rm);
}
static void inject(xk_os_pad *p)
{
    uint64_t now = sceKernelGetProcessTimeWide();
    if (g_iinj >= g_ninj) {                      /* no press playing: a new file's presses may start */
        if (!g_inj_mode && dpl_pad_inject) inj_start();
        if (g_inj_mode > 0) {
            /* R443b review (wf_5739814d-fb5): taken once the last press and its 250 ms gap are over (g_inj_next: 0 before any
             * press, now after an empty file), so a file read meanwhile never cuts a hold short; and only with the switch on -
             * a file the thread read before PAD INJECT FILE went off waits for it to come on again, as it waited on the card
             * before R443b (its presses never play while the switch is off) */
            if (dpl_pad_inject && now >= g_inj_next && __atomic_load_n(&g_inj_ready, __ATOMIC_ACQUIRE)) {
                memcpy(g_inj, g_injs, sizeof g_inj);
                g_ninj = g_ninjs; g_iinj = 0;
                const int rd = g_inj_rd, rm = g_inj_rm;
                __atomic_store_n(&g_inj_ready, 0, __ATOMIC_RELEASE);
                xk_os_log("[pad] injecting %d press(es) from %s (read on the helper thread)\n", g_ninj, INJECT_FILE);
                inj_fails(rd, rm);
                g_inj_next = now;
            }
        } else if (g_inj_mode < 0 && dpl_pad_inject && now >= g_inj_check) {   /* no thread: the game thread looks (before R443b) */
            g_inj_check = now + 500000;
            int rd = 0, rm = 0;
            if (inj_look(g_inj, &g_ninj, &rd, &rm)) {
                g_iinj = 0;
                xk_os_log("[pad] injecting %d press(es) from %s\n", g_ninj, INJECT_FILE);
                inj_fails(rd, rm);
                g_inj_next = now;
            }
            ++g_ps.files; g_ps.file += sceKernelGetProcessTimeWide() - now;   /* R428: the look alone (the read split line) */
        }
    }
    if (g_iinj < g_ninj && now >= g_inj_next) {           /* the next press starts */
        g_inj_until = now + (uint64_t)g_inj[g_iinj].ms * 1000u;
        g_inj_next = g_inj_until + 250000;
        g_iinj++;
    }
    if (g_iinj > 0 && g_iinj <= g_ninj && now < g_inj_until && strcmp(g_inj[g_iinj - 1].name, "wait"))
        inject_press(p, g_inj[g_iinj - 1].name);
}
/* the front panel touched in its top-left corner (a sixth of the width, a fifth of the height): the port's options
 * menu (dpl_menu.c) - the game reads only the panel's bottom half (L3 / R3 above) */
static int touch_corner(void)
{
    const SceTouchPanelInfo *pi = &g_panel[SCE_TOUCH_PORT_FRONT];
    SceTouchData t;
    if (pi->maxAaX <= pi->minAaX || sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) < 0) return 0;
    int w = pi->maxAaX - pi->minAaX, h = pi->maxAaY - pi->minAaY;
    for (unsigned i = 0; i < t.reportNum && i < SCE_TOUCH_MAX_REPORT; i++)
        if (t.report[i].x < pi->minAaX + w / 6 && t.report[i].y < pi->minAaY + h / 5) return 1;
    return 0;
}
int dpl_menu_pad(unsigned *vita_buttons, int corner_touch) __attribute__((weak));
/* R428: t0 = xk_os_pad_poll's clock read; returns the clock at the read's end (g_ps's spans run end to end between) */
static uint64_t pad_poll_now(xk_os_pad *p, uint64_t t0)
{
    pad_init();
    memset(p, 0, sizeof *p);
    SceCtrlData c;
    const int got = sceCtrlPeekBufferPositiveExt2(0, &c, 1);
    uint64_t t1 = sceKernelGetProcessTimeWide(); g_ps.ctrl += t1 - t0; t0 = t1;
    if (got < 0) return t1;
    p->connected = 1;
    if (dpl_menu_pad) {
        const int corner = touch_corner();
        t1 = sceKernelGetProcessTimeWide(); g_ps.corner += t1 - t0; t0 = t1;
        const int taken = dpl_menu_pad(&c.buttons, corner);
        t1 = sceKernelGetProcessTimeWide(); g_ps.menu += t1 - t0; t0 = t1;
        if (taken) return t1;                                /* the menu's: a neutral pad for the game */
    }
    const unsigned rear = touch_quarters(SCE_TOUCH_PORT_BACK);
    t1 = sceKernelGetProcessTimeWide(); g_ps.rear += t1 - t0; t0 = t1;
    const unsigned front = touch_quarters(SCE_TOUCH_PORT_FRONT);
    t1 = sceKernelGetProcessTimeWide(); g_ps.front += t1 - t0; t0 = t1;
    unsigned b = c.buttons;
    if (rear & 1) b |= SCE_CTRL_L2;
    if (rear & 2) b |= SCE_CTRL_R2;
    if (front & 4) b |= SCE_CTRL_L3;
    if (front & 8) b |= SCE_CTRL_R3;
    if (b & SCE_CTRL_UP)     p->buttons |= 0x01;
    if (b & SCE_CTRL_DOWN)   p->buttons |= 0x02;
    if (b & SCE_CTRL_LEFT)   p->buttons |= 0x04;
    if (b & SCE_CTRL_RIGHT)  p->buttons |= 0x08;
    if (b & SCE_CTRL_START)  p->buttons |= 0x10;
    if (b & SCE_CTRL_SELECT) p->buttons |= 0x20;
    if (b & SCE_CTRL_L3)     p->buttons |= 0x40;
    if (b & SCE_CTRL_R3)     p->buttons |= 0x80;
    p->analog[0] = (b & SCE_CTRL_CROSS) ? 255 : 0;
    p->analog[1] = (b & SCE_CTRL_CIRCLE) ? 255 : 0;
    p->analog[2] = (b & SCE_CTRL_SQUARE) ? 255 : 0;
    p->analog[3] = (b & SCE_CTRL_TRIANGLE) ? 255 : 0;
    p->analog[4] = (b & SCE_CTRL_R2) ? 255 : 0;            /* Black */
    p->analog[5] = (b & SCE_CTRL_L2) ? 255 : 0;            /* White */
    p->analog[6] = (b & SCE_CTRL_L1) ? 255 : 0;            /* left trigger */
    p->analog[7] = (b & SCE_CTRL_R1) ? 255 : 0;            /* right trigger */
    p->lx = axis(c.lx, 0); p->ly = axis(c.ly, 1);
    p->rx = axis(c.rx, 0); p->ry = axis(c.ry, 1);
    inject(p);
    t1 = sceKernelGetProcessTimeWide(); g_ps.inject += t1 - t0;
    return t1;
}
/* XInputGetState polls per call - the controller, both touch panels, the injected presses - and DPL calls it
 * many times a frame (0.7% of the game's core in a mission): one reading serves for 4 ms (injected presses are
 * held 150 ms, the pad samples at 60 Hz).
 * r354: a device tick is ~12 ms, so every call missed the 4 ms hold (coordinator 10-29: ~11.5 calls a frame).
 * dpl_pad_hold (menu PAD READ ONCE A FRAME): 1 holds a reading 16.7 ms, one pad sample; the counters feed the
 * menu's [pad] line. */
int dpl_pad_hold = 0;
uint32_t dpl_pad_calls, dpl_pad_reads;
uint64_t dpl_pad_read_us;
/* R428 (port, plan A10): every 5 s, each part of a real read in us a read over the window's reads (g_ps, above); the parts
 * add up to the read's own time (the menu's [pad] line, dpl_menu.c: "us a read"). The pad's caller, the game thread. */
static void pad_split_report(uint64_t now)
{
    static uint64_t next_us, u0; static uint32_t r0; static pad_split p0;
    static uint32_t tl0; static uint64_t tus0;   /* R443b: the helper thread's looks at the last line */
    if (now < next_us) return;
    const uint32_t tl = __atomic_load_n(&g_inj_looks, __ATOMIC_RELAXED);
    const uint64_t tus = __atomic_load_n(&g_inj_look_us, __ATOMIC_RELAXED);
    if (next_us) {
        const uint32_t n = dpl_pad_reads - r0, looks = g_ps.files - p0.files + (tl - tl0);
        const uint64_t look_us = g_ps.file - p0.file + (tus - tus0);
        const double s = (double)(now - next_us + 5000000u) / 1e6, per = n ? 1.0 / (double)n : 0.0;
        const double corner = (double)(g_ps.corner - p0.corner), rear = (double)(g_ps.rear - p0.rear), front = (double)(g_ps.front - p0.front);
        xk_os_log("[pad] read split, us a read: ctrl %.1f, touch %.1f (menu corner %.1f, rear %.1f, front %.1f), menu %.1f, "
                  "mapping + inject %.1f (pad_inject.txt looks %u, %.0f us each%s); = %.1f us a read, %u reads, %.3f ms a second in 5 s\n",
                  per * (double)(g_ps.ctrl - p0.ctrl), per * (corner + rear + front), per * corner, per * rear, per * front,
                  per * (double)(g_ps.menu - p0.menu), per * (double)(g_ps.inject - p0.inject),
                  looks, looks ? (double)look_us / (double)looks : 0.0,
                  g_inj_mode > 0 ? ", on the helper thread dpl_padinj" : g_inj_mode < 0 ? ", on the game thread" : "",
                  per * (double)(dpl_pad_read_us - u0), n, (double)(dpl_pad_read_us - u0) / 1000.0 / (s > 0 ? s : 5.0));
    }
    p0 = g_ps; r0 = dpl_pad_reads; u0 = dpl_pad_read_us; tl0 = tl; tus0 = tus; next_us = now + 5000000u;
}

/* R443 (port, 11-15): PAD RECORD / PAD REPLAY (menu rows "padrec" / "padplay", DEBUG page, default 0, not saved): Xita's pad
 * recorder (xita/recomp/kernel/xk_os_vita.c, XV_PAD_REC and pad_play.txt) in DPL's pad layer. A line is the reading the game
 * got (xk_os_pad: buttons, analog[8], lx ly rx ry) at a call where it changed:
 *     <n> <frame> <call> <buttons, hex> <a b x y black white ltrig rtrig> <lx ly rx ry>
 * n = the XInputGetState call's number since the run's start: the replay's key (v3). It is the global call ordinal
 * dpl_pad_calls (xk_os_pad_poll counts every call, and xk_xapi.c's XInputGetState is its one caller; never reset) less the
 * run's call 0: a boot start's call 0 is the first call since boot, a menu start's the first call after its frame 0 starts.
 * The n-th call is the same call in both runs (Recchain, NOTES_coord_1115b: the reads land in the same main-loop passes and
 * order, and the paused passes, where the game reads the pad to unpause, pile up in one frame with a growing call number).
 * frame = dpl_pad_frame less the run's frame 0 (a boot start's frame 0 is dpl_pad_frame 0, before the first frame start) and
 * call = the call's number in that frame, from 0: the check. A replay applies the lines by n and logs a [fail] line at the
 * first call that came in another frame (or as another call of it) than the recording's, then a count each 5 s, so the log
 * names where the run diverged. Every 5 s a recording also writes "# at <n> frame <f> call <c>", a check with no reading
 * (a run with no pad change is checked too).
 * The index's frame: dpl_pad_frame counts the frames started since boot and is never reset (dpl_pad_frame_start, from
 * dpl_menu_frame_start at each DplRenderFire, on the game thread, before the frame's code). The game reads the pad from a timer
 * (0x1D5530 -> 0x1D4E20 -> XInputGetState at 0x1D4E46), ~28 calls a second at any frame rate (R440: 0.5 a frame at 58 fps in
 * the front end, 2-3 a frame at ~10 fps in a mission), so a frame holds several reads and the call number keeps their order.
 * Not dpl_main_frames + dpl_main_paused (decomp dpl_mainloop_hle.c, the main loop's timed and paused passes): the renderer's
 * 5 s block sets both back to 0 (dpl_render_vgl.c, on the render thread when the draw passes are moved), and they count the
 * idle passes too (~115000 a second at boot), which differ from run to run. Nor xd3d_frame (Present's count, on the render
 * thread when the draw passes are moved; xd3d_pad_frame reads Halo's player).
 * A menu start's frame 0 is the first frame started after its row's change (the arm frame + 1), not the frame of its first pad
 * call: the menu holds the game at its frame boundary, so that is the frame after the menu closes in every run, whatever
 * the pad timer's phase.
 * Replay feeds the line due in place of the pad's game input at every call, on both paths of xk_os_pad_poll (the 4 ms /
 * 16.7 ms held reading and a real read; the held copy stays the pad's own), and the record writes what the game then got
 * (after the hold and the replay); each line holds until the next; it ends at the recording's "# end" line (the menu still
 * opens: pad_poll_now ran). It repeats only from the same state (the same save, mission select or the spawner, the same
 * settings): a load in between moves the frames. Record during a replay to check it: the two files match where the run did.
 * v3 header: "# padrec v3 build <tag> fixdt <hz> rows m7lag=<v> physlag=<v> vjlate=<v> tickmode=<v> tickoverlap=<v>
 * tickmid=<v> vehjob=<v> from <boot|menu> start frame <abs>": FIXED DT's rate (decomp dpl_fixeddt_hle.c dpl_fixdt_hz, weak:
 * absent = 0; a replay is exact only with it on), the timing rows' switches ("-": not in the build) and how it started. A
 * replay compares the rates with its own at its start ([fail] lines; setting them is not this tool's job) and its start with
 * the recording's ([fail]: a boot replay of a menu start's recording, or the reverse). v1 ("<frame> <call> ...", no rates)
 * and v2 (rates, the same lines) files still replay as before, by (frame, call) with frame 0 = the arm frame + 1 (a v2 boot
 * start's too, its header's start frame 1). R443 (port, 11-15): with FIXED DT on, a third line "# note vehjob refused: core-0
 * numbers include the vehicle work" (the menu refuses VEHICLES OWN CORE then; the boot start logs it too), which a replay skips.
 * While a run runs, its switches (the header's) are read at each call: a change (a menu change, A/B ROW, VEHICLE JOB LATE
 * JOIN's A/B at value 3, which flips VEHICLE JOB each time the renderer's 5 s table resets) is logged with its call, the first
 * of each key, then a count each 5 s, and the recording writes "# row <key>=<v> at <n> frame <f>". The options menu opened
 * during a run is logged at the next call if the run still runs (a menu that switches it off is its end), and the recording
 * writes "# menu at <n> frame <f>". RENDER SCALE IN GAME's DYNAMIC (every 15 frames, from the render thread's swap waits)
 * changes only the drawn size, which the game never sees (its visibility tests read 0 pixels): a run's start notes it, as
 * two runs' frame rates then differ. No 5 s block applies another switch (dpl_menu_switch_check_5s only checks).
 * BOOT START: the rows' third value AT NEXT BOOT writes pad_boot.txt ("play" and / or "rec <hz>"); vita/dpl_main.c calls
 * dpl_pad_boot before the guest's first instruction, which renames it pad_boot.done, sets FIXED DT's rate (a replay: its
 * recording's) and arms the runs from boot (call 0 = the first pad call since boot).
 * The card is never touched on the game thread while recording: the lines go to a 32 KB RAM buffer that the 5 s block hands
 * to the helper thread dpl_padio (core 3, the logger's priority), which writes it (a card write can take many ms; per-line
 * writes stalled another Vita port 1.2-1.4 s). pad_play.txt is read once, on the game thread, when PAD REPLAY switches on (the
 * game is still held at the frame boundary after the menu, so the replay starts at the next frame in every run).
 * Off: one load and a branch a pad call (g_pt.active), one add a frame (dpl_pad_frame_start). */
#define PADREC_FILE "ux0:data/DPLVita/pad_rec.txt"
#define PADPLAY_FILE "ux0:data/DPLVita/pad_play.txt"
#define PADREC_BUF (32u * 1024u)                 /* each of the two record buffers (~6 KB a 5 s block with the sticks moving) */
#define PADREC_LINE_ROOM 192u                    /* a reading line (at most ~100 bytes) and the end line (64) */
#define PADREC_NOTE_ROOM 256u                    /* a note (< 64 bytes) and PADREC_LINE_ROOM after it */
#define PADPLAY_MAX (2u * 1024u * 1024u)         /* the largest pad_play.txt read (~40 bytes a line: ~30 minutes) */
/* R443 (port, 11-15): with FIXED DT on the menu refuses VEHICLES OWN CORE (dpl_menu.c k_fixdt_refused), so a replay's frame
 * rates are not normal play's: the record header's third line ("# note " and this) and the boot start's line say so */
#define PAD_VEHJOB_NOTE "vehjob refused: core-0 numbers include the vehicle work"
int dpl_pad_rec = 0;          /* PAD RECORD: 1 = the game's pad readings to pad_rec.txt from the next frame on, 0 = off (the rest written, the file closed) */
int dpl_pad_play = 0;         /* PAD REPLAY: 1 = pad_play.txt replaces the pad's game input from the next frame on, 0 = the pad */
uint32_t dpl_pad_frame;       /* the frames started (dpl_pad_frame_start, game thread): the files' frame index */
void dpl_pad_frame_start(void)
{
    __atomic_store_n(&dpl_pad_frame, __atomic_load_n(&dpl_pad_frame, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
}
/* R444 (port, 11-16; the coordinator's positive control for the replay A/Bs, site approved 11-16): TEST SPIN.
 * dpl_test_spin 1 = a 1.00 ms busy wait (the host clock, read until 1000 us have passed) once a frame on the game thread, at
 * the first tick after the frame start: decomp's port hook dpl_bd780_hook_pre (dpl/decomp/dpl_bd780_hle.c dpl_vc_bd780_tick:
 * inside the world update 0xBD780, right before its call of the tick 0x134E50, site 22 at 0xBD8D5). 0xBD780 runs once a
 * tick, so the frame start (dpl_test_spin_frame, from dpl_menu_frame_start, after DplRenderFire's join of region N-1) arms
 * it and the first hook call after it disarms it: the spin sits where a row's saving inside the tick would, with the same
 * overlap exposure. A frame with no tick (pause, menu, load) does not spin; a call on another thread (a TICK THREAD mode)
 * is counted, not spun. It reads only the host clock and writes no guest memory: exact by construction (a replay's [fixdt]
 * hashes must match the OFF legs'). The row is SAVED (the replay legs carry it across boots), so while it is on the log says
 * so at the first arm and every 5 s, and "[testspin] OFF" when it goes off. */
int dpl_test_spin = 0;        /* TEST SPIN: 0 off, 1 = TEST_SPIN_US a frame (the menu's default 0) */
#define TEST_SPIN_US 1000u
extern void (*dpl_bd780_hook_pre)(void) __attribute__((weak));   /* decomp dpl_bd780_hle.c (in the port build); NULL: none */
static int g_ts_armed;                           /* set at the frame start, cleared by the spin (game thread) */
static SceUID g_ts_tid = -1;                     /* the frame start's host thread (the game's fiber) */
static uint32_t g_ts_spins, g_ts_frames, g_ts_off, g_ts_short;   /* g_ts_off: atomic (another thread's calls) */
static uint64_t g_ts_us, g_ts_max_us;
static void test_spin_pre(void)
{
    if (!g_ts_armed) return;
    if (sceKernelGetThreadId() != g_ts_tid) { __atomic_fetch_add(&g_ts_off, 1u, __ATOMIC_RELAXED); return; }
    g_ts_armed = 0;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    uint64_t t;
    do t = sceKernelGetProcessTimeWide(); while (t - t0 < TEST_SPIN_US);
    const uint64_t d = t - t0;
    ++g_ts_spins; g_ts_us += d;
    if (d > g_ts_max_us) g_ts_max_us = d;
}
static void test_spin_line(const char *what)
{
    const uint32_t off = __atomic_exchange_n(&g_ts_off, 0u, __ATOMIC_RELAXED);
    xk_os_log("[testspin] %s %u us: %u spins in %u frames, %llu us spun (%.1f us a spin, longest %llu), %u calls off the game thread%s\n",
              what, TEST_SPIN_US, g_ts_spins, g_ts_frames, (unsigned long long)g_ts_us,
              g_ts_spins ? (double)g_ts_us / (double)g_ts_spins : 0.0, (unsigned long long)g_ts_max_us, off,
              g_ts_short ? " (hook taken by another: no spin)" : "");
    g_ts_spins = g_ts_frames = 0; g_ts_us = g_ts_max_us = 0;
}
void dpl_test_spin_frame(void)                   /* dpl_menu_frame_start: the game thread, once a frame */
{
    static int was, told_missing;
    static uint64_t next_us;
    const int on = dpl_test_spin != 0;
    if (!&dpl_bd780_hook_pre) {
        if (on && !told_missing) {
            told_missing = 1;
            xk_os_log("[testspin] [fail] TEST SPIN is on, but this build has no dpl_bd780_hook_pre (decomp dpl_bd780_hle.c): no spin\n");
        }
        return;
    }
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (on != was) {
        was = on;
        if (on) {
            g_ts_spins = g_ts_frames = g_ts_short = 0; g_ts_us = g_ts_max_us = 0;
            __atomic_store_n(&g_ts_off, 0u, __ATOMIC_RELAXED);
            if (dpl_bd780_hook_pre && dpl_bd780_hook_pre != test_spin_pre) {
                g_ts_short = 1;                  /* someone else's hook: leave it, spin nowhere, say so */
                xk_os_log("[testspin] [fail] dpl_bd780_hook_pre is already set (%p): TEST SPIN leaves it and does not spin\n",
                          (void *)dpl_bd780_hook_pre);
            } else {
                dpl_bd780_hook_pre = test_spin_pre;
                xk_os_log("[testspin] ON: %u us busy wait at the first tick of each frame, on the game thread (TEST SPIN row, SAVED: "
                          "set it back OFF after the A/B)\n", TEST_SPIN_US);
            }
            next_us = now + 5000000u;
        } else {
            g_ts_armed = 0;
            if (dpl_bd780_hook_pre == test_spin_pre) dpl_bd780_hook_pre = NULL;
            test_spin_line("OFF, the last block:");
            xk_os_log("[testspin] OFF\n");
            return;
        }
    }
    if (!on) return;
    g_ts_tid = sceKernelGetThreadId();
    g_ts_armed = !g_ts_short;
    ++g_ts_frames;
    if (now >= next_us) { test_spin_line("ON"); next_us = now + 5000000u; }
}
typedef struct { uint32_t n, frame, call; uint16_t buttons; uint8_t analog[8]; uint8_t chk; int16_t lx, ly, rx, ry; } pad_line;   /* n: v3's key (0 in v1 / v2); chk 1: a "# at" check, no reading */

/* the helper thread dpl_padio (made at the first recording): one write at a time, posted by the game thread while busy is 0
 * (release), done when the thread sets it back (release). The results are atomics the 5 s line reads at any time. */
static SceUID g_pio_thid = -1, g_pio_wake = -1;
static struct {
    int busy;                                    /* atomic: 1 from the post until the write is done */
    const char *data; uint32_t len; int first, last;   /* the write: first = open the file (truncated) before it, last = close it after */
    uint64_t last_us, all_us;                    /* atomics: the last write's time (open and close included), all writes' */
    uint32_t last_bytes, all_bytes, writes, failed;   /* atomics */
} g_pio;
static void pio_write(void)
{
    static SceUID fd = -1;
    static uint64_t file_us; static uint32_t file_bytes;   /* this file's (the thread's own) */
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    int ok = 1;
    if (g_pio.first) {
        if (fd >= 0) sceIoClose(fd);
        file_us = 0; file_bytes = 0;
        fd = sceIoOpen(PADREC_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd < 0) { xk_os_log("[pad] [fail] record: can't open %s (0x%08X): nothing is written\n", PADREC_FILE, (unsigned)fd); ok = 0; }
    } else if (fd < 0) ok = 0;                   /* the open failed at the start (told then) */
    if (ok && g_pio.len) {
        const int n = sceIoWrite(fd, g_pio.data, g_pio.len);
        if (n != (int)g_pio.len) {
            xk_os_log("[pad] [fail] record: writing %u bytes to %s returned 0x%08X: the file ends here\n", (unsigned)g_pio.len, PADREC_FILE, (unsigned)n);
            ok = 0;
        }
    }
    if ((g_pio.last || !ok) && fd >= 0) {
        const int r = sceIoClose(fd);
        fd = -1;
        if (r < 0) { xk_os_log("[pad] [fail] record: closing %s returned 0x%08X\n", PADREC_FILE, (unsigned)r); ok = 0; }
    }
    const uint64_t us = sceKernelGetProcessTimeWide() - t0;
    file_us += us; if (ok) file_bytes += g_pio.len;
    __atomic_store_n(&g_pio.last_us, us, __ATOMIC_RELAXED);
    __atomic_store_n(&g_pio.last_bytes, ok ? g_pio.len : 0u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pio.all_us, us, __ATOMIC_RELAXED);
    if (ok) __atomic_add_fetch(&g_pio.all_bytes, g_pio.len, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_pio.writes, 1u, __ATOMIC_RELAXED);
    if (!ok) __atomic_store_n(&g_pio.failed, 1u, __ATOMIC_RELAXED);
    else if (g_pio.last) xk_os_log("[pad] record: %s closed, %u bytes written in %.1f ms (helper thread)\n", PADREC_FILE, file_bytes, (double)file_us / 1000.0);
}
static int pio_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        const int r = sceKernelWaitSema(g_pio_wake, 1, NULL);
        if (r < 0) { xk_os_log("[pad] [fail] record: the helper thread's wait returned 0x%08X: no more writes\n", (unsigned)r); return 0; }
        if (!__atomic_load_n(&g_pio.busy, __ATOMIC_ACQUIRE)) continue;
        pio_write();
        __atomic_store_n(&g_pio.busy, 0, __ATOMIC_RELEASE);
    }
    return 0;
}
static int pio_start(void)                       /* game thread; 0 = the thread runs */
{
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c: a helper's core */
    if (g_pio_thid >= 0) return 0;
    if (g_pio_wake < 0) g_pio_wake = sceKernelCreateSema("dpl_padio", 0, 0, 8, NULL);
    if (g_pio_wake < 0) { xk_os_log("[pad] [fail] record: no semaphore for the helper thread (0x%08X): nothing is recorded\n", (unsigned)g_pio_wake); return -1; }
    const SceUID t = dpl_cores_create ? dpl_cores_create("dpl_padio", pio_thread, 191, 0x4000, 2 /* DPL_ROLE_HELPER */)
                                      : sceKernelCreateThread("dpl_padio", pio_thread, 191, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    const int s = t >= 0 ? sceKernelStartThread(t, 0, NULL) : (int)t;
    if (s < 0) {
        xk_os_log("[pad] [fail] record: the helper thread dpl_padio not made (0x%08X): nothing is recorded\n", (unsigned)s);
        if (t >= 0) sceKernelDeleteThread(t);
        return -1;
    }
    g_pio_thid = t;
    return 0;
}
static int pio_post(const char *data, uint32_t len, int first, int last)   /* game thread: 1 posted, 0 the thread is busy, -1 failed */
{
    if (__atomic_load_n(&g_pio.busy, __ATOMIC_ACQUIRE)) return 0;
    g_pio.data = data; g_pio.len = len; g_pio.first = first; g_pio.last = last;
    __atomic_store_n(&g_pio.busy, 1, __ATOMIC_RELEASE);
    const int r = sceKernelSignalSema(g_pio_wake, 1);
    if (r < 0) {
        __atomic_store_n(&g_pio.busy, 0, __ATOMIC_RELEASE);   /* nothing posted: free again, so a new recording can write */
        xk_os_log("[pad] [fail] record: waking the helper thread returned 0x%08X: the recording stops\n", (unsigned)r);
        return -1;
    }
    return 1;
}

/* the header's rates: FIXED DT's and the timing rows' switches as they are now (weak; absent: 0 for the rate, PR_ABSENT for
 * a row, written "-"). The rows' switches are the ones dpl_menu.c's ap_m7lag / ap_physlag / ap_tickmode / ap_tickoverlap /
 * ap_tickmid set, and VEHICLE JOB LATE JOIN's dpl_vehjob_late as the menu sets it each frame (the row's value, 0 while it is
 * held off); tickmode is the mode (0 off, 1 sync test, 3 order test, 2 on), not the row's index. R443 (port, 11-15): v3 adds
 * VEHICLE JOB's dpl_veh_job (LATE JOIN's A/B, value 3, sets it off and on from the renderer's 5 s table reset). */
enum { PR_FIXDT, PR_M7LAG, PR_PHYSLAG, PR_VJLATE, PR_TICKMODE, PR_TICKOVERLAP, PR_TICKMID, PR_VEHJOB, PR_N };
#define PR_ABSENT (-2147483647 - 1)
static const char *const k_pr_key[PR_N] = { "fixdt", "m7lag", "physlag", "vjlate", "tickmode", "tickoverlap", "tickmid", "vehjob" };
static void pad_rows_now(int *v)
{
    extern int dpl_fixdt_hz __attribute__((weak));   /* FIXED DT (decomp dpl_fixeddt_hle.c, staged_fixdt): 0 = off */
    extern int dpl_m7_ai_lag __attribute__((weak)), dpl_phys_lag __attribute__((weak)), dpl_vehjob_late __attribute__((weak));
    extern int dpl_tick_mode __attribute__((weak)), dpl_tick_allow_overlap __attribute__((weak)), dpl_tick_on_mid __attribute__((weak));
    extern int dpl_veh_job __attribute__((weak));    /* R443 (port, 11-15): VEHICLE JOB (v3) */
    v[PR_FIXDT] = &dpl_fixdt_hz ? dpl_fixdt_hz : 0;
    v[PR_M7LAG] = &dpl_m7_ai_lag ? dpl_m7_ai_lag : PR_ABSENT;
    v[PR_PHYSLAG] = &dpl_phys_lag ? dpl_phys_lag : PR_ABSENT;
    v[PR_VJLATE] = &dpl_vehjob_late ? dpl_vehjob_late : PR_ABSENT;
    v[PR_TICKMODE] = &dpl_tick_mode ? dpl_tick_mode : PR_ABSENT;
    v[PR_TICKOVERLAP] = &dpl_tick_allow_overlap ? dpl_tick_allow_overlap : PR_ABSENT;
    v[PR_TICKMID] = &dpl_tick_on_mid ? dpl_tick_on_mid : PR_ABSENT;
    v[PR_VEHJOB] = &dpl_veh_job ? dpl_veh_job : PR_ABSENT;
}
static const char *pr_str(int v, char *b) { if (v == PR_ABSENT) return "-"; snprintf(b, 12, "%d", v); return b; }

/* the game thread's side: the pad calls (pad_tool), the rows (dpl_pad_tools_apply), the boot start (dpl_pad_boot), the options
 * menu's open (dpl_pad_menu_opened) */
enum { PT_OFF, PT_ARMED, PT_RUN, PT_END };       /* PT_END (record): off, the last buffer waits for the helper thread */
static struct {
    int active;                                  /* atomic: pad_tool runs at each call (armed, running, or the last write pending) */
    uint32_t seen, call; int seen_ok;            /* the frame of the last call, and the call's number in it */
    int rec_on, play_on;                         /* the rows as last taken */
    int rec, play;                               /* PT_* */
    int rec_boot, play_boot;                     /* R443 (port, 11-15): armed by the boot start (v3: call 0 = the first pad call since boot) */
    uint32_t rec_n0, play_n0;                    /* the run's call 0 as a global ordinal (dpl_pad_calls - 1 at it; a boot start's 0) */
    uint32_t rec_arm, rec_start, rec_lines, rec_lines5, rec_lost5, rec_bytes0, rec_writes0;
    uint32_t rec_notes_lost5;                    /* "# at" / "# row" / "# menu" lines not written in 5 s (the buffer full) */
    uint64_t rec_us0;
    char *rbuf[2]; uint32_t rlen, rcur; int rfirst;   /* the buffer being filled; rfirst: the next post opens the file */
    xk_os_pad rlast; int rhave;
    pad_line *pl, pcur; uint32_t pn, pi, play_arm, play_start, end_frame, end_calls, end_n; int have_end, phave;
    unsigned pver, pfrom, pfrom_frame;           /* pad_play.txt: its version (1 to 3), its start (1 boot, 2 menu) and start frame */
    uint32_t div_n, div5; int div_told;          /* the replay's first call in another frame or call than the recording's; more in 5 s */
    int wv[PR_N];                                /* the switches at the last call (pad_watch) */
    unsigned rec_wtold, play_wtold; uint32_t rec_wmore5, play_wmore5;   /* the keys whose change was told; more changes in 5 s */
    int menu_pend; uint32_t menu_n_rec, menu_n_play, menu_f;   /* the options menu opened during a run: told at the next call */
    uint64_t next_us;
    uint32_t rec_pre, play_pre;                  /* the calls while armed (a menu start's arm frame: before frame 0) */
    uint64_t rec_arm_us, play_arm_us;            /* when armed (the 5 s "waiting" line) */
    int rec_rows[PR_N];                          /* the record's header rates */
    int hdr[PR_N]; unsigned hdr_have;            /* pad_play.txt's header rates (hdr_have: the keys it holds) */
} g_pt;
static void pt_active(void)
{
    __atomic_store_n(&g_pt.active, g_pt.rec != PT_OFF || g_pt.play == PT_ARMED || g_pt.play == PT_RUN, __ATOMIC_RELAXED);
}
static int pad_same(const xk_os_pad *a, const xk_os_pad *b)
{
    return a->buttons == b->buttons && !memcmp(a->analog, b->analog, sizeof a->analog) &&
           a->lx == b->lx && a->ly == b->ly && a->rx == b->rx && a->ry == b->ry;
}
static void rec_arm(uint32_t f, int boot)        /* boot: the boot start (call 0 = the first pad call since boot) */
{
    if (!g_pt.rbuf[0]) {
        g_pt.rbuf[0] = (char *)malloc(PADREC_BUF); g_pt.rbuf[1] = (char *)malloc(PADREC_BUF);
        if (!g_pt.rbuf[0] || !g_pt.rbuf[1]) {
            xk_os_log("[pad] [fail] record: no memory for the 2 x %u KB buffers: nothing is recorded\n", PADREC_BUF / 1024u);
            free(g_pt.rbuf[0]); free(g_pt.rbuf[1]); g_pt.rbuf[0] = g_pt.rbuf[1] = NULL;
            return;
        }
    }
    if (pio_start() < 0) return;
    g_pt.rec = PT_ARMED; g_pt.rec_boot = boot; g_pt.rec_arm = f; g_pt.rec_pre = 0; g_pt.rec_arm_us = sceKernelGetProcessTimeWide();
    if (boot) xk_os_log("[pad] record: on from boot, starts at the first pad call since boot (%s)\n", PADREC_FILE);
    else xk_os_log("[pad] record: on at frame abs %u, starts at the next frame (%s)\n", f, PADREC_FILE);
}
static void play_arm_at(uint32_t f, int boot)    /* pad_play.txt loaded: frame 0 = f + 1 (a v3 file and the boot start: call 0 = the first pad call) */
{
    g_pt.play = PT_ARMED; g_pt.play_boot = boot; g_pt.play_arm = f; g_pt.play_pre = 0; g_pt.play_arm_us = sceKernelGetProcessTimeWide();
}
/* the replay's start: the rates now against the recording's header, for the keys it holds - a [fail] line for each that differs */
static void pad_rows_diff(void)
{
    int now[PR_N];
    pad_rows_now(now);
    for (unsigned k = 0; k < PR_N; ++k) {
        if (!(g_pt.hdr_have & (1u << k)) || now[k] == g_pt.hdr[k]) continue;
        char a[12], b[12];
        xk_os_log("[pad] [fail] replay: %s is %s, the recording had %s\n", k_pr_key[k], pr_str(now[k], a), pr_str(g_pt.hdr[k], b));
    }
}
/* R443 (port, 11-15): RENDER SCALE IN GAME's DYNAMIC at a run's start: the drawn size follows the render thread's swap waits
 * (dpl_render_vgl.c, every 15 frames), which the game never sees (visibility tests read 0 pixels) but the frame rate does */
static void pad_scale_note(const char *what)
{
    extern int dpl_render_get(int which) __attribute__((weak));
    if (dpl_render_get && dpl_render_get(DPL_RS_SCALE_GAME) == 5)
        xk_os_log("[pad] %s: RENDER SCALE IN GAME is DYNAMIC: the drawn size follows the GPU's load (the game does not see it), "
                  "so two runs' frame rates differ\n", what);
}
/* R443 (port, 11-15): a "# ..." line (< 64 bytes) into the record buffer, room kept for a reading line and the end line */
static void rec_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rec_note(const char *fmt, ...)
{
    if (PADREC_BUF - g_pt.rlen < PADREC_NOTE_ROOM) { ++g_pt.rec_notes_lost5; return; }
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(g_pt.rbuf[g_pt.rcur] + g_pt.rlen, 64u, fmt, ap);
    va_end(ap);
    if (k > 0 && k < 64) g_pt.rlen += (uint32_t)k;
    else ++g_pt.rec_notes_lost5;                 /* (never: the notes are short) */
}
/* R443 (port, 11-15): the counts of the 5 s line (and a run's end): the replay's calls in another frame or call than the
 * recording's, the switches' later changes */
static void pad_counts_flush(void)
{
    if (g_pt.div5) {
        xk_os_log("[pad] [fail] replay: %u more calls in 5 s came in another frame or call than the recording's (it diverged at call %u, above)\n",
                  g_pt.div5, g_pt.div_n);
        g_pt.div5 = 0;
    }
    if (g_pt.play_wmore5) { xk_os_log("[pad] replay: %u more switch changes in 5 s (the first of each key above) - the run may diverge\n", g_pt.play_wmore5); g_pt.play_wmore5 = 0; }
    if (g_pt.rec_wmore5) {
        xk_os_log("[pad] record: %u more switch changes in 5 s (the first of each key above; each one a \"# row\" line in the file)\n", g_pt.rec_wmore5);
        g_pt.rec_wmore5 = 0;
    }
}
/* R443 (port, 11-15): a v3 line's call came in another frame, or as another call of its frame: told once, then counted */
static void pad_diverged(uint32_t n, uint32_t rel, uint32_t c, const pad_line *l)
{
    if (g_pt.div_told) { ++g_pt.div5; return; }
    g_pt.div_told = 1; g_pt.div_n = n;
    if (l->frame != rel) xk_os_log("[pad] [fail] replay: call %u came in frame %u, the recording had frame %u - the run diverged here\n", n, rel, l->frame);
    else xk_os_log("[pad] [fail] replay: call %u came as call %u of frame %u, the recording had call %u of it - the run diverged here\n", n, c, rel, l->call);
}
/* R443 (port, 11-15): each call while one is on, before the runs' own work: the options menu's open (told now if a run still
 * runs) and the header's switches changed since the last call (a change while no run runs is only taken in) */
static void pad_watch(uint32_t f, uint32_t gn)
{
    if (g_pt.menu_pend) {
        g_pt.menu_pend = 0;
        if (g_pt.play == PT_RUN) xk_os_log("[pad] replay: options menu opened at call %u - the run may diverge\n", g_pt.menu_n_play);
        if (g_pt.rec == PT_RUN) {
            xk_os_log("[pad] record: options menu opened at call %u - a replay does not open it there, the run may diverge\n", g_pt.menu_n_rec);
            rec_note("# menu at %u frame %u\n", g_pt.menu_n_rec, g_pt.menu_f - g_pt.rec_start);
        }
    }
    int v[PR_N];
    pad_rows_now(v);
    for (unsigned k = 0; k < PR_N; ++k) {
        if (v[k] == g_pt.wv[k]) continue;
        const unsigned bit = 1u << k;
        char a[12], b[12], h[12];
        if (g_pt.play == PT_RUN) {
            if (g_pt.play_wtold & bit) ++g_pt.play_wmore5;
            else {
                g_pt.play_wtold |= bit;
                const int hk = (g_pt.hdr_have & bit) != 0;
                xk_os_log("[pad] replay: %s changed %s -> %s at call %u - the run may diverge (%s%s)\n", k_pr_key[k], pr_str(g_pt.wv[k], a),
                          pr_str(v[k], b), gn - g_pt.play_n0, hk ? "the recording's header had " : "not in the recording's header",
                          hk ? pr_str(g_pt.hdr[k], h) : "");
            }
        }
        if (g_pt.rec == PT_RUN) {
            const uint32_t n = gn - g_pt.rec_n0, rel = f - g_pt.rec_start;
            rec_note("# row %s=%s at %u frame %u\n", k_pr_key[k], pr_str(v[k], b), n, rel);
            if (g_pt.rec_wtold & bit) ++g_pt.rec_wmore5;
            else {
                g_pt.rec_wtold |= bit;
                xk_os_log("[pad] record: %s changed %s -> %s at call %u (frame %u): a replay needs the same change at the same call (a \"# row\" line)\n",
                          k_pr_key[k], pr_str(g_pt.wv[k], a), pr_str(v[k], b), n, rel);
            }
        }
    }
    memcpy(g_pt.wv, v, sizeof v);
}
/* R443 (port, 11-15): dpl_menu.c's menu_run as the options menu opens (game thread, at the frame boundary): noted while a run
 * runs, told at the next pad call if it still runs then (a menu that switches the run off is its end, not a divergence) */
void dpl_pad_menu_opened(void)
{
    if (g_pt.menu_pend || (g_pt.rec != PT_RUN && g_pt.play != PT_RUN)) return;   /* (the first open before the next call) */
    g_pt.menu_pend = 1;
    g_pt.menu_n_rec = dpl_pad_calls - g_pt.rec_n0; g_pt.menu_n_play = dpl_pad_calls - g_pt.play_n0;   /* the next call's n */
    g_pt.menu_f = __atomic_load_n(&dpl_pad_frame, __ATOMIC_RELAXED);
}
static int rec_post(int last)                    /* the buffer being filled to the helper thread: 1 posted, 0 busy, -1 failed */
{
    const int r = pio_post(g_pt.rbuf[g_pt.rcur], g_pt.rlen, g_pt.rfirst, last);
    if (r > 0) { g_pt.rfirst = 0; g_pt.rcur ^= 1u; g_pt.rlen = 0; }
    return r;
}
static void rec_end(uint32_t f, const char *why)
{
    const uint32_t rel = f - g_pt.rec_start, calls = g_pt.seen_ok && g_pt.seen == f ? g_pt.call + 1u : 0u;
    const uint32_t nn = dpl_pad_calls - g_pt.rec_n0;   /* R443 (port, 11-15): the run's calls (v3: a replay ends at the call with this n) */
    if (PADREC_BUF - g_pt.rlen >= 64u)
        g_pt.rlen += (uint32_t)snprintf(g_pt.rbuf[g_pt.rcur] + g_pt.rlen, PADREC_BUF - g_pt.rlen, "# end at %u frame %u calls %u\n", nn, rel, calls);
    else xk_os_log("[pad] [fail] record: no room for the end line: a replay of it ends after its last line\n");
    xk_os_log("[pad] record: %s at frame %u (abs %u), %u lines\n", why, rel, f, g_pt.rec_lines);
    pad_counts_flush();
    g_pt.rec = PT_END;
    if (rec_post(1) != 0) g_pt.rec = PT_OFF;     /* else the next pad call tries again */
}
static void play_free(void) { free(g_pt.pl); g_pt.pl = NULL; g_pt.pn = 0; }
static int pp_num(char **s, long *v, int base)
{
    char *e;
    while (**s == ' ' || **s == '\t') ++*s;
    *v = strtol(*s, &e, base);
    if (e == *s) return 0;
    *s = e;
    return 1;
}
static int pp_whole(const char *s, long long *v)  /* the whole word a decimal number: 1 */
{
    char *e;
    *v = strtoll(s, &e, 10);
    return e != s && !*e;
}
/* "# padrec v1 build <tag> start frame <abs>", v2's "# padrec v2 build <tag> fixdt <hz> rows <key>=<value or -> ... start frame
 * <abs>", or v3's (R443 (port, 11-15): added) "... rows <key>=<v> ... from <boot|menu> start frame <abs>": the tag and the start into
 * build / rec_from, the version into ver, v3's start into from (1 boot, 2 menu; v3 must say it), the rates into g_pt.hdr /
 * hdr_have; 0 = read. A key a later version adds is left out. */
static int pp_header(const char *line, char *build, size_t cap, unsigned *rec_from, unsigned *ver_out, unsigned *from)
{
    char t[256], *sv = NULL; unsigned ver = 0; long long v;
    snprintf(t, sizeof t, "%s", line);
    if (sscanf(t, "# padrec v%u", &ver) != 1 || ver < 1u || ver > 3u) return -1;
    *from = 0u;
    strtok_r(t, " \t", &sv); strtok_r(NULL, " \t", &sv); strtok_r(NULL, " \t", &sv);   /* "#", "padrec", "v<n>" */
    for (char *s = strtok_r(NULL, " \t", &sv); s; s = strtok_r(NULL, " \t", &sv)) {
        char *eq = strchr(s, '=');
        if (!strcmp(s, "build") || !strcmp(s, "fixdt") || !strcmp(s, "frame") || (ver >= 3u && !strcmp(s, "from"))) {
            const char *x = strtok_r(NULL, " \t", &sv);
            if (!x) return -1;
            if (!strcmp(s, "build")) snprintf(build, cap, "%s", x);
            else if (!strcmp(s, "from")) {
                if (!strcmp(x, "boot")) *from = 1u;
                else if (!strcmp(x, "menu")) *from = 2u;
                else return -1;
            }
            else if (!pp_whole(x, &v) || v < 0 || v > 0xFFFFFFFFll || (s[1] == 'i' && v > 0x7FFFFFFFll)) return -1;
            else if (s[1] == 'i') { g_pt.hdr[PR_FIXDT] = (int)v; g_pt.hdr_have |= 1u << PR_FIXDT; }
            else *rec_from = (unsigned)v;
        } else if (eq && ver >= 2u) {
            *eq = 0;
            for (unsigned k = PR_FIXDT + 1u; k < PR_N; ++k) {
                if (strcmp(s, k_pr_key[k])) continue;
                if (!strcmp(eq + 1, "-")) g_pt.hdr[k] = PR_ABSENT;
                else if (!pp_whole(eq + 1, &v) || v < -0x7FFFFFFFll || v > 0x7FFFFFFFll) return -1;
                else g_pt.hdr[k] = (int)v;
                g_pt.hdr_have |= 1u << k;
            }
        }                                        /* the words "rows" and "start" */
    }
    if (ver >= 3u && !*from) return -1;
    *ver_out = ver;
    return 0;
}
/* pad_play.txt into g_pt.pl, once, when PAD REPLAY switches on (game thread, at the frame boundary) or at the boot start; 0 = ok.
 * A line that does not read, or out of order, refuses the whole file: a replay that skips lines would drift without a word.
 * R443 (port, 11-15): a v3 file's lines carry n first (16 numbers), and its "# at" checks join them (chk 1). */
static int play_load(void)
{
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    play_free(); g_pt.have_end = 0; g_pt.hdr_have = 0; g_pt.pver = 1u; g_pt.pfrom = 0u; g_pt.pfrom_frame = 0u;
    const SceUID fd = sceIoOpen(PADPLAY_FILE, SCE_O_RDONLY, 0);
    if (fd < 0) { xk_os_log("[pad] [fail] replay: can't open %s (0x%08X): no replay\n", PADPLAY_FILE, (unsigned)fd); return -1; }
    const SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (sz <= 0 || sz > (SceOff)PADPLAY_MAX || sceIoLseek(fd, 0, SCE_SEEK_SET) != 0) {
        xk_os_log("[pad] [fail] replay: %s is %lld bytes (1 to %u read): no replay\n", PADPLAY_FILE, (long long)sz, PADPLAY_MAX);
        sceIoClose(fd); return -1;
    }
    char *txt = (char *)malloc((size_t)sz + 1u);
    if (!txt) { xk_os_log("[pad] [fail] replay: no memory for %lld bytes: no replay\n", (long long)sz); sceIoClose(fd); return -1; }
    SceOff got = 0;
    while (got < sz) { const int n = sceIoRead(fd, txt + got, (SceSize)(sz - got)); if (n <= 0) break; got += n; }
    const int rc = sceIoClose(fd);
    if (got != sz) { xk_os_log("[pad] [fail] replay: read %lld of %lld bytes of %s: no replay\n", (long long)got, (long long)sz, PADPLAY_FILE); free(txt); return -1; }
    if (rc < 0) xk_os_log("[pad] [fail] replay: closing %s returned 0x%08X (the file was read)\n", PADPLAY_FILE, (unsigned)rc);
    txt[sz] = 0;
    uint32_t cap = 1;
    for (const char *c = txt; *c; ++c) cap += *c == '\n';
    pad_line *pl = (pad_line *)malloc((size_t)cap * sizeof *pl);
    if (!pl) { xk_os_log("[pad] [fail] replay: no memory for %u lines: no replay\n", cap); free(txt); return -1; }
    char build[16] = "?"; unsigned rec_from = 0, ver = 1u, from = 0u; uint32_t n = 0, ln = 0, nchk = 0;
    for (char *s = txt; *s; ) {
        char *l = s, *e = strchr(s, '\n');
        if (e) { *e = 0; s = e + 1; } else s += strlen(s);
        ++ln;
        size_t k = strlen(l);
        while (k && (l[k - 1] == '\r' || l[k - 1] == ' ' || l[k - 1] == '\t')) l[--k] = 0;
        while (*l == ' ' || *l == '\t') ++l;
        if (!*l) continue;
        if (*l == '#') {
            unsigned a = 0, b = 0, c3 = 0;
            if (!strncmp(l, "# padrec v", 10)) {
                if (pp_header(l, build, sizeof build, &rec_from, &ver, &from) != 0) {
                    xk_os_log("[pad] [fail] replay: %s line %u is not a v1, v2 or v3 recording's header (%.60s): no replay\n", PADPLAY_FILE, ln, l);
                    goto bad;
                }
            } else if (ver >= 3u && sscanf(l, "# at %u frame %u call %u", &a, &b, &c3) == 3) {   /* v3: a check, no reading */
                if (n && (a < pl[n - 1].n || b < pl[n - 1].frame)) {
                    xk_os_log("[pad] [fail] replay: %s line %u goes back in time (check at call %u frame %u after call %u frame %u): no replay\n",
                              PADPLAY_FILE, ln, a, b, pl[n - 1].n, pl[n - 1].frame);
                    goto bad;
                }
                pad_line *d = &pl[n++];
                memset(d, 0, sizeof *d); d->n = a; d->frame = b; d->call = c3; d->chk = 1; ++nchk;
            } else if (ver >= 3u && sscanf(l, "# end at %u frame %u calls %u", &a, &b, &c3) == 3) {
                g_pt.have_end = 1; g_pt.end_n = a; g_pt.end_frame = b; g_pt.end_calls = c3;
            } else if (ver < 3u && sscanf(l, "# end frame %u calls %u", &a, &b) == 2) { g_pt.have_end = 1; g_pt.end_frame = a; g_pt.end_calls = b; }
            continue;                            /* (v3's "# row" / "# menu" / "# note" lines and the column line: for the reader) */
        }
        const int v3 = ver >= 3u, want = v3 ? 16 : 15, o = v3 ? 1 : 0;   /* o: the frame's column */
        long v[16]; char *q = l; int m = 0;
        while (m < want && pp_num(&q, &v[m], m == o + 2 ? 16 : 10)) ++m;
        while (*q == ' ' || *q == '\t') ++q;
        int okv = m == want && !*q && v[0] >= 0 && v[o] >= 0 && v[o + 1] >= 0 && v[o + 2] >= 0 && v[o + 2] <= 0xFFFF;
        for (int i = o + 3; okv && i < o + 11; ++i) okv = v[i] >= 0 && v[i] <= 255;
        for (int i = o + 11; okv && i < o + 15; ++i) okv = v[i] >= -32768 && v[i] <= 32767;
        if (!okv) {
            xk_os_log("[pad] [fail] replay: %s line %u not read (%d numbers: %sframe call buttons, 8 analog, 4 sticks): %.60s: no replay\n",
                      PADPLAY_FILE, ln, want, v3 ? "n " : "", l);
            goto bad;
        }
        const uint32_t vn = v3 ? (uint32_t)v[0] : 0u, vf = (uint32_t)v[o], vc = (uint32_t)v[o + 1];
        if (n && v3 && (vn <= pl[n - 1].n || vf < pl[n - 1].frame)) {
            xk_os_log("[pad] [fail] replay: %s line %u goes back in time (call %u frame %u after call %u frame %u): no replay\n",
                      PADPLAY_FILE, ln, vn, vf, pl[n - 1].n, pl[n - 1].frame);
            goto bad;
        }
        if (n && !v3 && (vf < pl[n - 1].frame || (vf == pl[n - 1].frame && vc < pl[n - 1].call))) {
            xk_os_log("[pad] [fail] replay: %s line %u goes back in time (frame %u call %u after frame %u call %u): no replay\n",
                      PADPLAY_FILE, ln, vf, vc, pl[n - 1].frame, pl[n - 1].call);
            goto bad;
        }
        pad_line *d = &pl[n++];
        d->n = vn; d->frame = vf; d->call = vc; d->buttons = (uint16_t)v[o + 2]; d->chk = 0;
        for (int i = 0; i < 8; ++i) d->analog[i] = (uint8_t)v[o + 3 + i];
        d->lx = (int16_t)v[o + 11]; d->ly = (int16_t)v[o + 12]; d->rx = (int16_t)v[o + 13]; d->ry = (int16_t)v[o + 14];
    }
    free(txt);
    if (!n) { xk_os_log("[pad] [fail] replay: %s holds no lines: no replay\n", PADPLAY_FILE); free(pl); g_pt.have_end = 0; g_pt.hdr_have = 0; return -1; }
    g_pt.pl = pl; g_pt.pn = n;
    g_pt.pver = ver; g_pt.pfrom_frame = rec_from;
    g_pt.pfrom = ver >= 3u ? from : ver == 2u && rec_from == 1u ? 1u : 2u;   /* v1 / v2: a boot start's header says start frame 1 (v1 had none) */
    char fx[80] = "v1: no rates";
    if (ver >= 3u) {
        char hz[12] = "-";
        if (g_pt.hdr_have & (1u << PR_FIXDT)) snprintf(hz, sizeof hz, "%d", g_pt.hdr[PR_FIXDT]);
        snprintf(fx, sizeof fx, "v3 from %s, by call, %u checks, fixdt %s", g_pt.pfrom == 1u ? "boot" : "menu", nchk, hz);
    } else if (g_pt.hdr_have & (1u << PR_FIXDT)) snprintf(fx, sizeof fx, "fixdt %d", g_pt.hdr[PR_FIXDT]);
    xk_os_log("[pad] replay: %s read, %u lines (recorded on %s from frame abs %u, %s%s), %lld bytes in %.1f ms\n", PADPLAY_FILE, n, build, rec_from,
              fx, g_pt.have_end ? "" : "; no end line, it ends after the last", (long long)sz, (double)(sceKernelGetProcessTimeWide() - t0) / 1000.0);
    return 0;
bad:
    free(txt); free(pl); g_pt.have_end = 0; g_pt.hdr_have = 0;
    return -1;
}
/* menu (dpl_menu.c ap_padrec / ap_padplay, a change): the frame boundary, game thread - the menu just closed.
 * R443 (port, 11-15): PAD RECORD on again while the last recording's end is still with the helper thread: its hand-off is
 * retried here, once, while the game is held (1 ms apart, up to 2 s), so the new recording still starts at the next frame;
 * still busy after that, no new recording ([fail]: PAD RECORD off and on again tries again). Never a frame's work. */
void dpl_pad_tools_apply(void)
{
    const uint32_t f = __atomic_load_n(&dpl_pad_frame, __ATOMIC_RELAXED);
    if (dpl_pad_rec && !g_pt.rec_on) {
        g_pt.rec_on = 1;
        if (g_pt.rec == PT_END) {
            const uint64_t t0 = sceKernelGetProcessTimeWide();
            int r = 0;
            for (unsigned i = 0; i < 2000u && (r = rec_post(1)) == 0; ++i) sceKernelDelayThread(1000);
            const double ms = (double)(sceKernelGetProcessTimeWide() - t0) / 1000.0;
            if (r == 0)
                xk_os_log("[pad] [fail] record: the last recording's end still not handed to the helper thread after %.0f ms (it is still writing): "
                          "no new recording, PAD RECORD off and on again tries again\n", ms);
            else {
                g_pt.rec = PT_OFF;                   /* (r < 0: pio_post's [fail] line) */
                if (r > 0) xk_os_log("[pad] record: the last recording's end handed to the helper thread after %.1f ms (at the row change)\n", ms);
            }
        }
        if (g_pt.rec == PT_OFF) rec_arm(f, 0);
    } else if (!dpl_pad_rec && g_pt.rec_on) {
        g_pt.rec_on = 0;
        if (g_pt.rec == PT_ARMED) { g_pt.rec = PT_OFF; xk_os_log("[pad] record: off before its first frame (nothing recorded)\n"); }
        else if (g_pt.rec == PT_RUN) rec_end(f, "off");
    }
    if (dpl_pad_play && !g_pt.play_on) {
        g_pt.play_on = 1;
        if (play_load() == 0) {
            if (g_pt.pfrom == 1u)                /* R443 (port, 11-15): a boot recording from a menu start moves every line */
                xk_os_log("[pad] [fail] replay: %s was recorded from boot (start frame abs %u): a replay from the menu does not match it "
                          "(PAD REPLAY AT NEXT BOOT does)\n", PADPLAY_FILE, g_pt.pfrom_frame);
            play_arm_at(f, 0);
        }
    } else if (!dpl_pad_play && g_pt.play_on) {
        g_pt.play_on = 0;
        if (g_pt.play == PT_RUN) { xk_os_log("[pad] replay: off at frame %u (abs %u), line %u of %u\n", f - g_pt.play_start, f, g_pt.pi, g_pt.pn); pad_counts_flush(); }
        else if (g_pt.play == PT_ARMED) xk_os_log("[pad] replay: off before its first frame\n");
        play_free(); g_pt.play = PT_OFF;         /* (PT_OFF already when it was done) */
    }
    pt_active();
}
/* ideas_1129 RESTART NOW (Port, rev 2; skeptic F2, the coordinator's Q18): what dpl_menu.c's restart_poll waits for before
 * sceAppMgrLoadExec, at the frame boundary on the game thread (as dpl_pad_tools_apply).
 * dpl_pad_io_idle: 1 when no pad file is open or being written; else 0 and *why = 1 PAD RECORD armed or running (its file
 * open), 2 PAD REPLAY armed or running, 3 PAD RECORD's end not written yet (its last buffer not handed to dpl_padio yet -
 * tried again here, as the next pad call would - or dpl_padio still writing it and closing the file).
 * dpl_guest_writes_open: the guest's file handles open for writing now (a save between its open and its close) and the last
 * such open's path; the count is kept under the I/O mutex: +1 at os_open_now, -1 at the guest's NtClose (written_close: DPL
 * never frees a guest file object, so xk_os_close is not reached for it) or at xk_os_close (a handle no NtClose ended). A
 * duplicated handle (NtDuplicateObject) ends at its first NtClose. */
int dpl_pad_io_idle(int *why)
{
    int w = 0;
    if (g_pt.rec == PT_ARMED || g_pt.rec == PT_RUN) w = 1;
    else if (g_pt.play == PT_ARMED || g_pt.play == PT_RUN) w = 2;
    else {
        if (g_pt.rec == PT_END && rec_post(1) != 0) { g_pt.rec = PT_OFF; pt_active(); }   /* as pad_tool (r < 0: pio_post's [fail] line) */
        if (g_pt.rec == PT_END || __atomic_load_n(&g_pio.busy, __ATOMIC_ACQUIRE)) w = 3;
    }
    if (why) *why = w;
    return !w;
}
int dpl_guest_writes_open(char *path, unsigned cap)
{
    io_lock();
    const int n = g_wr_open;
    if (path && cap) snprintf(path, cap, "%s", n ? g_wr_path : "");
    io_unlock();
    return n;
}
/* BOOT START. The rows' value AT NEXT BOOT (dpl_menu.c ap_padrec / ap_padplay / ap_timers, at a change: the frame boundary, game
 * thread; once, never a frame) keeps this session's requests in pad_boot.txt, a line each: "play", "rec <hz>" (hz: FIXED DT's rate
 * now, 30 while it is off), "timers" (R446: DECOMP TIMERS from the next boot's frame 0, that boot only). Leaving AT NEXT BOOT takes
 * its line out; the last one out removes the file (this session's own).
 * R443 (port, 11-15): a failed write removes the file (a part written, or the last request, must not run at the next boot);
 * the requests are kept and marked unsure (a failed remove too), so the next change of either row writes them all, or removes
 * the file, again; 0x80010002 = no file (already gone). */
#define PADBOOT_FILE "ux0:data/DPLVita/pad_boot.txt"
#define PADBOOT_DONE "ux0:data/DPLVita/pad_boot.done"
static int g_pb_rec_hz, g_pb_play, g_pb_timers;  /* this session's requests (what pad_boot.txt holds unless g_pb_unsure) */
int dpl_boot_timers;                             /* R446: 1 = this boot's pad_boot.txt asked for DECOMP TIMERS (dpl_pad_boot; the menu shows it) */
static int g_pb_unsure;                          /* a write or a remove failed: the file may not hold the requests */
void dpl_pad_boot_set(int play, int on)          /* play: 1 PAD REPLAY's row, 0 PAD RECORD's, 2 DECOMP TIMERS' (R446); on: the row is at AT NEXT BOOT */
{
    extern int dpl_fixdt_hz __attribute__((weak));
    const int hz = !on || play != 0 ? 0 : &dpl_fixdt_hz && dpl_fixdt_hz > 0 ? dpl_fixdt_hz : 30;
    const int rec_hz = play == 0 ? hz : g_pb_rec_hz, pl = play == 1 ? on != 0 : g_pb_play, tm = play == 2 ? on != 0 : g_pb_timers;
    if (rec_hz == g_pb_rec_hz && pl == g_pb_play && tm == g_pb_timers && !g_pb_unsure) return;   /* (between OFF and ON) */
    g_pb_rec_hz = rec_hz; g_pb_play = pl; g_pb_timers = tm;
    if (!rec_hz && !pl && !tm) {
        const int r = sceIoRemove(PADBOOT_FILE);
        if (r >= 0) { g_pb_unsure = 0; xk_os_log("[pad] boot start: off, %s removed\n", PADBOOT_FILE); }
        else if ((unsigned)r == 0x80010002u) { g_pb_unsure = 0; xk_os_log("[pad] boot start: off, %s was already gone\n", PADBOOT_FILE); }
        else { g_pb_unsure = 1; xk_os_log("[pad] [fail] boot start: removing %s returned 0x%08X: it still runs at the next boot\n", PADBOOT_FILE, (unsigned)r); }
        return;
    }
    char t[48], d[48]; int n = 0, m = 0;
    if (pl) { n += snprintf(t + n, sizeof t - (size_t)n, "play\n"); m += snprintf(d + m, sizeof d - (size_t)m, "play"); }
    if (rec_hz) {
        n += snprintf(t + n, sizeof t - (size_t)n, "rec %d\n", rec_hz);
        m += snprintf(d + m, sizeof d - (size_t)m, "%srec %d", m ? ", " : "", rec_hz);
    }
    if (tm) {                                    /* R446: DECOMP TIMERS AT NEXT BOOT */
        n += snprintf(t + n, sizeof t - (size_t)n, "timers\n");
        m += snprintf(d + m, sizeof d - (size_t)m, "%stimers", m ? ", " : "");
    }
    const SceUID fd = sceIoOpen(PADBOOT_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    const int w = fd < 0 ? (int)fd : sceIoWrite(fd, t, (SceSize)n), c = fd < 0 ? 0 : sceIoClose(fd);
    if (w != n || c < 0) {
        const int r = sceIoRemove(PADBOOT_FILE);   /* a part written, or the last request: neither may run at the next boot */
        g_pb_unsure = 1;                         /* the file does not hold the requests: the next change of either row writes them all */
        if (r >= 0 || (unsigned)r == 0x80010002u)
            xk_os_log("[pad] [fail] boot start: writing %s (%s) returned 0x%08X (close 0x%08X): %s, no boot start (the next change of "
                      "either row writes it again)\n", PADBOOT_FILE, d, (unsigned)w, (unsigned)c, r >= 0 ? "the file removed" : "no file left");
        else
            xk_os_log("[pad] [fail] boot start: writing %s (%s) returned 0x%08X (close 0x%08X), and removing it returned 0x%08X: it may still "
                      "hold an older request, which then runs at the next boot\n", PADBOOT_FILE, d, (unsigned)w, (unsigned)c, (unsigned)r);
        return;
    }
    g_pb_unsure = 0;
    xk_os_log("[pad] boot start: %s written (%s): from frame 0 of the next boot\n", PADBOOT_FILE, d);
    if (play == 1 && on) {
        SceIoStat st;
        const int r = sceIoGetstat(PADPLAY_FILE, &st);
        if (r < 0) xk_os_log("[pad] [fail] boot start: no %s now (0x%08X): the boot replay needs it there\n", PADPLAY_FILE, (unsigned)r);
    }
}
/* vita/dpl_main.c, once, before the guest's first instruction (its CRT cookie reads QPC before main, and FIXED DT's clock
 * starts there): pad_boot.txt read and renamed pad_boot.done (kept: what this boot did), FIXED DT's rate set (a replay: its
 * recording's header) and the runs armed from boot: call 0 = the first pad call since boot, frame = dpl_pad_frame (v3; a v1 /
 * v2 file replays as before, frame 0 = the first frame started after boot). No file: the usual boot, no line. */
void dpl_pad_boot(void)
{
    extern int dpl_fixdt_hz __attribute__((weak));
    const SceUID fd = sceIoOpen(PADBOOT_FILE, SCE_O_RDONLY, 0);
    if (fd < 0) {
        if ((unsigned)fd != 0x80010002u) xk_os_log("[pad] [fail] boot: can't open %s (0x%08X): no boot start\n", PADBOOT_FILE, (unsigned)fd);   /* 0x80010002: none */
        return;
    }
    char t[128];
    const int n = sceIoRead(fd, t, sizeof t - 1);
    const int rc = sceIoClose(fd);
    if (rc < 0) xk_os_log("[pad] [fail] boot: closing %s returned 0x%08X (the file was read)\n", PADBOOT_FILE, (unsigned)rc);   /* R443 (port, 11-15): the boot file's close */
    const int rm = sceIoRemove(PADBOOT_DONE);    /* the last boot start's: a rename does not replace a file (0x80010002: none) */
    const int rn = sceIoRename(PADBOOT_FILE, PADBOOT_DONE);
    int consumed = rn >= 0;                      /* R446 (review wf_9c666bfc-c02): the one-shot needs the file gone before any apply */
    if (rn < 0) {
        const int rf = sceIoRemove(PADBOOT_FILE);   /* the requests are read: removing it keeps the one-shot, only the .done record is lost */
        consumed = rf >= 0;
        if (consumed)
            xk_os_log("[pad] [fail] boot: renaming %s to pad_boot.done returned 0x%08X (the old one's remove 0x%08X): removed it instead (no .done kept)\n",
                      PADBOOT_FILE, (unsigned)rn, (unsigned)rm);
        else {
            g_pb_unsure = 1;                     /* the next change of any AT NEXT BOOT row rewrites or removes it */
            xk_os_log("[pad] [fail] boot: renaming %s to pad_boot.done returned 0x%08X and removing it 0x%08X (the old one's remove 0x%08X): it "
                      "runs again at the next boot unless an AT NEXT BOOT row changes; NOTHING from it is applied this boot (no replay, record or timers)\n",
                      PADBOOT_FILE, (unsigned)rn, (unsigned)rf, (unsigned)rm);
        }
    }
    else xk_os_log("[pad] boot: %s read (%d bytes, close 0x%08X), renamed pad_boot.done\n", PADBOOT_FILE, n, (unsigned)rc);
    if (!consumed) return;                       /* R446 (coordinator): a file that cannot be consumed starts nothing (it would repeat every boot) */
    if (n <= 0) { xk_os_log("[pad] [fail] boot: reading %s returned 0x%08X: no boot start\n", PADBOOT_FILE, (unsigned)n); return; }
    t[n] = 0;
    int rec_hz = 0, play = 0, timers = 0;
    char *sv = NULL;
    for (char *l = strtok_r(t, "\r\n", &sv); l; l = strtok_r(NULL, "\r\n", &sv)) {
        while (*l == ' ' || *l == '\t') ++l;
        size_t k = strlen(l);
        while (k && (l[k - 1] == ' ' || l[k - 1] == '\t')) l[--k] = 0;
        int hz = 0; char x;
        if (!*l) continue;
        if (!strcmp(l, "play")) play = 1;
        else if (!strcmp(l, "timers")) timers = 1;    /* R446: DECOMP TIMERS from frame 0 of this boot only */
        else if (!strcmp(l, "rec")) rec_hz = 30;
        else if (sscanf(l, "rec %d%c", &hz, &x) == 1 && hz >= 1 && hz <= 1000) rec_hz = hz;
        else xk_os_log("[pad] [fail] boot: %s line \"%.40s\" not read (play, timers, or rec and a rate 1 to 1000): left out\n", PADBOOT_FILE, l);
    }
    if (timers) {                    /* R446: before the guest's first instruction, so the timers see the whole boot */
        extern int dpl_menu_timers_now(int on) __attribute__((weak));   /* dpl_menu.c: DECOMP TIMERS' switches (its row's apply); 0: no row */
        if (!dpl_menu_timers_now)
            xk_os_log("[pad] [fail] boot: %s asks for DECOMP TIMERS, but this build's menu has no dpl_menu_timers_now: timers off\n", PADBOOT_FILE);
        else if (!dpl_menu_timers_now(1))
            xk_os_log("[pad] [fail] boot: %s asks for DECOMP TIMERS, but this build has no timer switches (the row is hidden): timers off\n", PADBOOT_FILE);
        else { dpl_boot_timers = 1; xk_os_log("[pad] boot: DECOMP TIMERS on from %s, from frame 0 of this boot only\n", PADBOOT_FILE); }
    }
    if (!rec_hz && !play) {
        if (!timers) xk_os_log("[pad] [fail] boot: %s holds no request (play, rec <hz>, timers): no boot start\n", PADBOOT_FILE);
        return;
    }
    const uint32_t f = __atomic_load_n(&dpl_pad_frame, __ATOMIC_RELAXED);   /* 0: no frame started yet */
    int hz = rec_hz;
    if (play) {
        if (play_load() != 0) { xk_os_log("[pad] [fail] boot play: %s not read (the [fail] line above): no replay\n", PADPLAY_FILE); play = 0; }
        else {
            if (g_pt.pfrom != 1u)                /* R443 (port, 11-15): a menu start's recording from boot moves every line */
                xk_os_log("[pad] [fail] boot play: %s was recorded from a menu start (start frame abs %u), not from boot: this replay does not "
                          "match it\n", PADPLAY_FILE, g_pt.pfrom_frame);
            hz = (g_pt.hdr_have & (1u << PR_FIXDT)) ? g_pt.hdr[PR_FIXDT] : 0;   /* the recording's rate (v1: none): the replay's wins */
            g_pt.play_on = 1; dpl_pad_play = 1; play_arm_at(f, 1);
        }
        if (!play && !rec_hz) { pt_active(); return; }
    }
    const int linked = &dpl_fixdt_hz != NULL;
    if (linked && hz > 0) dpl_fixdt_hz = hz;
    const int rate = linked ? dpl_fixdt_hz : 0;
    if (play) {
        if (!linked && hz > 0)
            xk_os_log("[pad] [fail] boot play: the FIXED DT replay mode is not linked (no dpl_fixdt_hz; the recording had %d): "
                      "frame 0 on the real clock, not exact\n", hz);
        else xk_os_log("[pad] boot play: fixdt %d, frame 0\n", rate);
        if (rate <= 0 && !(!linked && hz > 0))  /* R443 (port, 11-15): no rate for the replay clock (not linked, fixdt 0 or v1) */
            xk_os_log("[pad] [fail] boot play: %s has no FIXED DT rate (%s): this replay runs on the real clock and is not exact\n",
                      PADPLAY_FILE, !linked ? "the FIXED DT replay mode is not linked"
                                            : (g_pt.hdr_have & (1u << PR_FIXDT)) ? "recorded with fixdt 0" : "v1, no rate");
    }
    if (rec_hz) {
        g_pt.rec_on = 1; dpl_pad_rec = 1;
        rec_arm(f, 1);
        if (g_pt.rec != PT_ARMED) { g_pt.rec_on = 0; dpl_pad_rec = 0; xk_os_log("[pad] [fail] boot rec: not armed (the [fail] line above): no recording\n"); }
        else if (!linked)
            xk_os_log("[pad] [fail] boot rec: the FIXED DT replay mode is not linked (no dpl_fixdt_hz): frame 0 on the real clock, "
                      "it will not replay exactly\n");
        else xk_os_log("[pad] boot rec: fixdt %d, frame 0\n", rate);
    }
    {   extern int dpl_veh_job __attribute__((weak));   /* R443 (port, 11-15): once, after the boot play / boot rec lines; the menu
                                                         * refuses VEHICLES OWN CORE at its first apply (the job's switch is still 0 here) */
        if (rate > 0 && &dpl_veh_job) xk_os_log("[pad] boot: " PAD_VEHJOB_NOTE "\n"); }
    pt_active();
}
/* every 5 s while one runs (the sibling of pad_split_report): where the run is, and the record's one write */
static void pad_tool_report(uint64_t now, uint32_t f)
{
    if (now < g_pt.next_us) return;
    if (g_pt.next_us && g_pt.rec == PT_RUN) {
        const uint32_t wr = __atomic_load_n(&g_pio.writes, __ATOMIC_RELAXED) - g_pt.rec_writes0;
        const uint32_t kb = (__atomic_load_n(&g_pio.all_bytes, __ATOMIC_RELAXED) - g_pt.rec_bytes0) / 1024u;
        const double all_ms = (double)(__atomic_load_n(&g_pio.all_us, __ATOMIC_RELAXED) - g_pt.rec_us0) / 1000.0;
        xk_os_log("[pad] record: frame %u (abs %u), %u lines in 5 s, %u in all; last write %u bytes in %.1f ms (%u writes, %u KB, %.1f ms in all)%s\n",
                  f - g_pt.rec_start, f, g_pt.rec_lines5, g_pt.rec_lines, __atomic_load_n(&g_pio.last_bytes, __ATOMIC_RELAXED),
                  (double)__atomic_load_n(&g_pio.last_us, __ATOMIC_RELAXED) / 1000.0, wr, kb, all_ms,
                  __atomic_load_n(&g_pio.busy, __ATOMIC_ACQUIRE) ? "; the helper thread is still writing" : "");
        if (g_pt.rec_lost5) xk_os_log("[pad] [fail] record: %u calls not recorded in 5 s (the buffer full: the helper thread's write is late)\n", g_pt.rec_lost5);
        if (g_pt.rec_notes_lost5)
            xk_os_log("[pad] [fail] record: %u check or note lines (# at, # row, # menu) not written in 5 s (the buffer full: the helper thread's write is late)\n",
                      g_pt.rec_notes_lost5);
        g_pt.rec_notes_lost5 = 0;
        rec_note("# at %u frame %u call %u\n", dpl_pad_calls - 1u - g_pt.rec_n0, f - g_pt.rec_start, g_pt.call);   /* R443 (port, 11-15): v3's 5 s check */
    }
    if (g_pt.next_us && g_pt.play == PT_RUN) {
        if (g_pt.pver >= 3u) {                   /* R443 (port, 11-15): by call */
            const uint32_t n = dpl_pad_calls - 1u - g_pt.play_n0;
            if (g_pt.pi < g_pt.pn)
                xk_os_log("[pad] replay: frame %u (abs %u), call %u, line %u of %u; the next at call %u (frame %u)\n", f - g_pt.play_start, f, n,
                          g_pt.pi, g_pt.pn, g_pt.pl[g_pt.pi].n, g_pt.pl[g_pt.pi].frame);
            else xk_os_log("[pad] replay: frame %u (abs %u), call %u, line %u of %u; it ends %s %u\n", f - g_pt.play_start, f, n, g_pt.pi, g_pt.pn,
                           g_pt.have_end ? "at call" : "after frame", g_pt.have_end ? g_pt.end_n : g_pt.pl[g_pt.pn - 1].frame);
        } else if (g_pt.pi < g_pt.pn)
            xk_os_log("[pad] replay: frame %u (abs %u), line %u of %u; the next at frame %u call %u\n", f - g_pt.play_start, f, g_pt.pi, g_pt.pn,
                      g_pt.pl[g_pt.pi].frame, g_pt.pl[g_pt.pi].call);
        else xk_os_log("[pad] replay: frame %u (abs %u), line %u of %u; ends at frame %u\n", f - g_pt.play_start, f, g_pt.pi, g_pt.pn,
                       g_pt.have_end ? g_pt.end_frame : g_pt.pl[g_pt.pn - 1].frame + 1u);
    }
    if (g_pt.next_us) pad_counts_flush();
    if (g_pt.rec == PT_ARMED && now - g_pt.rec_arm_us >= 5000000u)   /* no frame started yet (a boot start's load, or no frame index) */
        xk_os_log("[pad] record: armed at frame abs %u, waiting for its frame 0 (%u pad calls so far)\n", g_pt.rec_arm, g_pt.rec_pre);
    if (g_pt.play == PT_ARMED && now - g_pt.play_arm_us >= 5000000u)
        xk_os_log("[pad] replay: armed at frame abs %u, waiting for its frame 0 (%u pad calls so far)\n", g_pt.play_arm, g_pt.play_pre);
    g_pt.rec_lines5 = g_pt.rec_lost5 = 0;
    if (g_pt.rec == PT_RUN) {
        if (__atomic_load_n(&g_pio.failed, __ATOMIC_RELAXED)) {
            xk_os_log("[pad] record: stopped at frame %u (abs %u): %s cannot be written (the [fail] line above)\n", f - g_pt.rec_start, f, PADREC_FILE);
            g_pt.rec = PT_OFF;
        } else if (g_pt.rlen) {
            if (rec_post(0) < 0) g_pt.rec = PT_OFF;   /* this block's one write (0: the helper thread busy, the buffer keeps filling) */
        }
    }
    g_pt.next_us = now + 5000000u;
}
/* each pad call while one is on (game thread): the replay's reading in place of the pad's, then the record of what the game got.
 * R443 (port, 11-15): out of line, so xk_os_pad_poll keeps its earlier code with both rows off. */
static __attribute__((noinline, cold)) void pad_tool(xk_os_pad *p, uint64_t now)
{
    const uint32_t f = __atomic_load_n(&dpl_pad_frame, __ATOMIC_RELAXED);
    const uint32_t gn = dpl_pad_calls - 1u;      /* R443 (port, 11-15): this call's ordinal since boot (xk_os_pad_poll counted it) */
    if (!g_pt.seen_ok || f != g_pt.seen) { g_pt.seen = f; g_pt.call = 0; g_pt.seen_ok = 1; }
    else ++g_pt.call;
    pad_watch(f, gn);
    if (g_pt.play == PT_ARMED) {
        const int at_once = g_pt.play_boot && g_pt.pver >= 3u;   /* R443 (port, 11-15): a v3 file from the boot start: call 0 = the first pad call */
        if (!at_once && f == g_pt.play_arm) ++g_pt.play_pre;     /* the arm frame's calls, before frame 0: the pad's own */
        else {                                   /* frame 0 = the arm frame + 1, whatever frame this first call is in */
            g_pt.play = PT_RUN; g_pt.play_start = at_once ? 0u : g_pt.play_arm + 1u; g_pt.play_n0 = at_once ? 0u : gn;
            g_pt.pi = 0; g_pt.phave = 0; g_pt.div_told = 0; g_pt.div5 = 0; g_pt.play_wtold = 0; g_pt.play_wmore5 = 0;
            const uint32_t rel0 = f - g_pt.play_start;
            if (at_once)
                xk_os_log("[pad] replay: started from boot, %u lines from %s by call (v3); its first pad call is call %u since boot, in frame abs %u\n",
                          g_pt.pn, PADPLAY_FILE, gn, f);
            else if (g_pt.pver >= 3u)
                xk_os_log("[pad] replay: started at frame 0 (abs %u), %u lines from %s by call (v3); its first pad call (call 0) in frame %u, "
                          "%u calls before frame 0 read the pad\n", g_pt.play_start, g_pt.pn, PADPLAY_FILE, rel0, g_pt.play_pre);
            else {
                uint32_t due = 0;
                while (due < g_pt.pn && g_pt.pl[due].frame < rel0) ++due;   /* (once) the lines already past: due now, below */
                xk_os_log("[pad] replay: started at frame 0 (abs %u), %u lines from %s; its first pad call in frame %u (%u lines already due), "
                          "%u calls before frame 0 read the pad\n", g_pt.play_start, g_pt.pn, PADPLAY_FILE, rel0, due, g_pt.play_pre);
            }
            pad_rows_diff();                     /* the recording's rates against these */
            pad_scale_note("replay");
        }
    }
    if (g_pt.play == PT_RUN) {
        const uint32_t rel = f - g_pt.play_start, c = g_pt.call, n = gn - g_pt.play_n0;
        const int v3 = g_pt.pver >= 3u;
        const int done = g_pt.have_end ? (v3 ? n >= g_pt.end_n : rel > g_pt.end_frame || (rel == g_pt.end_frame && c >= g_pt.end_calls))
                                       : g_pt.pi >= g_pt.pn && rel > g_pt.pl[g_pt.pn - 1].frame;
        if (done) {
            xk_os_log("[pad] replay done at frame %u (abs %u), %u of %u lines applied\n", rel, f, g_pt.pi, g_pt.pn);
            pad_counts_flush();
            play_free(); g_pt.play = PT_OFF;     /* the pad from this call on; PAD REPLAY off and on replays again */
        } else {
            if (v3) {                            /* R443 (port, 11-15): by n; each line's frame and call checked at its call (once a call) */
                int checked = 0;
                while (g_pt.pi < g_pt.pn && g_pt.pl[g_pt.pi].n <= n) {
                    const pad_line *l = &g_pt.pl[g_pt.pi++];
                    if (l->n == n && !checked) { checked = 1; if (l->frame != rel || l->call != c) pad_diverged(n, rel, c, l); }
                    if (!l->chk) { g_pt.pcur = *l; g_pt.phave = 1; }
                }
            } else
                while (g_pt.pi < g_pt.pn && (g_pt.pl[g_pt.pi].frame < rel || (g_pt.pl[g_pt.pi].frame == rel && g_pt.pl[g_pt.pi].call <= c))) {
                    g_pt.pcur = g_pt.pl[g_pt.pi++]; g_pt.phave = 1;
                }
            const pad_line *l = &g_pt.pcur;
            p->buttons = g_pt.phave ? l->buttons : 0u;
            if (g_pt.phave) memcpy(p->analog, l->analog, sizeof p->analog); else memset(p->analog, 0, sizeof p->analog);
            p->lx = g_pt.phave ? l->lx : 0; p->ly = g_pt.phave ? l->ly : 0;
            p->rx = g_pt.phave ? l->rx : 0; p->ry = g_pt.phave ? l->ry : 0;
            p->connected = 1;
        }
    }
    if (g_pt.rec == PT_ARMED && !g_pt.rec_boot && f == g_pt.rec_arm) ++g_pt.rec_pre;   /* the arm frame's calls, before frame 0: not recorded */
    else if (g_pt.rec == PT_ARMED) {             /* frame 0 = the arm frame + 1, whatever frame this first call is in (the boot start: this call, frame abs 0) */
        g_pt.rec = PT_RUN; g_pt.rec_start = g_pt.rec_boot ? 0u : g_pt.rec_arm + 1u; g_pt.rec_n0 = g_pt.rec_boot ? 0u : gn;
        g_pt.rhave = 0; g_pt.rfirst = 1;
        g_pt.rec_lines = g_pt.rec_lines5 = g_pt.rec_lost5 = g_pt.rec_notes_lost5 = 0; g_pt.rec_wtold = 0; g_pt.rec_wmore5 = 0;
        g_pt.rec_writes0 = __atomic_load_n(&g_pio.writes, __ATOMIC_RELAXED); g_pt.rec_bytes0 = __atomic_load_n(&g_pio.all_bytes, __ATOMIC_RELAXED);
        g_pt.rec_us0 = __atomic_load_n(&g_pio.all_us, __ATOMIC_RELAXED);
        __atomic_store_n(&g_pio.failed, 0u, __ATOMIC_RELAXED);
        int *const rv = g_pt.rec_rows;           /* the v3 header: FIXED DT's rate and the timing rows, as now, and the start */
        pad_rows_now(rv);
        char b[PR_N][12];
        g_pt.rlen = (uint32_t)snprintf(g_pt.rbuf[g_pt.rcur], PADREC_BUF, "# padrec v3 build %s fixdt %d rows m7lag=%s physlag=%s vjlate=%s "
                                       "tickmode=%s tickoverlap=%s tickmid=%s vehjob=%s from %s start frame %u\n"
                                       "# n frame call buttons a b x y black white ltrig rtrig lx ly rx ry (n: the pad call from the start, the key; "
                                       "frame from the start and call in the frame: the check)\n",
                                       DPL_BUILD_TAG, rv[PR_FIXDT], pr_str(rv[PR_M7LAG], b[PR_M7LAG]), pr_str(rv[PR_PHYSLAG], b[PR_PHYSLAG]),
                                       pr_str(rv[PR_VJLATE], b[PR_VJLATE]), pr_str(rv[PR_TICKMODE], b[PR_TICKMODE]),
                                       pr_str(rv[PR_TICKOVERLAP], b[PR_TICKOVERLAP]), pr_str(rv[PR_TICKMID], b[PR_TICKMID]),
                                       pr_str(rv[PR_VEHJOB], b[PR_VEHJOB]), g_pt.rec_boot ? "boot" : "menu", g_pt.rec_start);
        const int vj_note = rv[PR_FIXDT] > 0 && rv[PR_VEHJOB] == 0;   /* R443 (port, 11-15): FIXED DT on: VEHICLES OWN CORE refused (dpl_menu.c k_fixdt_refused) */
        if (vj_note)                             /* a third line, after the key line (play_load skips a "#" line it does not know) */
            g_pt.rlen += (uint32_t)snprintf(g_pt.rbuf[g_pt.rcur] + g_pt.rlen, PADREC_BUF - g_pt.rlen, "# note " PAD_VEHJOB_NOTE "\n");
        g_pt.next_us = 0;                        /* the header out now: the file opens at once (a failure shows at once) */
        if (g_pt.rec_boot)
            xk_os_log("[pad] record: started from boot into %s; its first pad call is call %u since boot, in frame abs %u\n", PADREC_FILE, gn, f);
        else
            xk_os_log("[pad] record: started at frame 0 (abs %u) into %s; its first pad call in frame %u, %u calls before frame 0 not recorded\n",
                      g_pt.rec_start, PADREC_FILE, f - g_pt.rec_start, g_pt.rec_pre);
        if (!rv[PR_FIXDT]) xk_os_log("[pad] record: FIXED DT is off - this recording will not replay exactly\n");
        else if (rv[PR_FIXDT] > 0 && !vj_note && rv[PR_VEHJOB] != PR_ABSENT)   /* R443 (port, 11-15): the menu's refusal did not hold */
            xk_os_log("[pad] [fail] record: FIXED DT is on (%d Hz) and VEHICLES OWN CORE is on (vehjob=%d, not refused): no vehjob note in "
                      "the header, and this recording will not replay exactly\n", rv[PR_FIXDT], rv[PR_VEHJOB]);
        pad_scale_note("record");
    }
    if (g_pt.rec == PT_RUN) {
        if (!g_pt.rhave || !pad_same(p, &g_pt.rlast)) {
            if (PADREC_BUF - g_pt.rlen < PADREC_LINE_ROOM) ++g_pt.rec_lost5;   /* full: this change waits (the next call that finds room records the state then) */
            else {
                g_pt.rlast = *p; g_pt.rhave = 1;
                g_pt.rlen += (uint32_t)snprintf(g_pt.rbuf[g_pt.rcur] + g_pt.rlen, PADREC_BUF - g_pt.rlen, "%u %u %u %x %u %u %u %u %u %u %u %u %d %d %d %d\n",
                                                gn - g_pt.rec_n0, f - g_pt.rec_start, g_pt.call, (unsigned)p->buttons, p->analog[0], p->analog[1],
                                                p->analog[2], p->analog[3], p->analog[4], p->analog[5], p->analog[6], p->analog[7], p->lx, p->ly, p->rx, p->ry);
                ++g_pt.rec_lines; ++g_pt.rec_lines5;
            }
        }
    } else if (g_pt.rec == PT_END && rec_post(1) != 0) g_pt.rec = PT_OFF;   /* the last buffer (PAD RECORD off): out once the helper thread is free */
    pad_tool_report(now, f);
    pt_active();
}
void xk_os_pad_poll(xk_os_pad *p)
{
    static xk_os_pad last; static uint64_t at; static int have;
    uint64_t now = sceKernelGetProcessTimeWide();
    ++dpl_pad_calls;
    if (have && now - at < (dpl_pad_hold ? 16667u : 4000u)) {
        *p = last;
        if (__builtin_expect(__atomic_load_n(&g_pt.active, __ATOMIC_RELAXED) != 0, 0)) pad_tool(p, now);   /* R443 (port, 11-15): PAD RECORD / REPLAY */
        return;
    }
    const uint64_t end = pad_poll_now(p, now);   /* R428: the read's end clock (the split's last span ends there too) */
    ++dpl_pad_reads;
    dpl_pad_read_us += end - now;
    last = *p; at = now; have = 1;
    pad_split_report(end);
    if (__builtin_expect(__atomic_load_n(&g_pt.active, __ATOMIC_RELAXED) != 0, 0)) pad_tool(p, end);   /* R443 (port, 11-15): PAD RECORD / REPLAY */
}

/* ---- audio sink: sceAudioOut main port, one grain per write (the blocking write paces the mixer) --- */
static int g_audio_port = -1;
static SceUID g_audio_mutex = -1;
int xk_os_audio_open(int rate, int grain)
{
    g_audio_mutex = sceKernelCreateMutex("dpl_audio", 0, 0, NULL);
    g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
    if (g_audio_port < 0) { dpl_logf("[xk] audio port open failed 0x%08X\n", g_audio_port); return -1; }
    int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(g_audio_port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    dpl_logf("[xk] audio port %d: %d Hz stereo, grain %d\n", g_audio_port, rate, grain);
    return 0;
}
void xk_os_audio_write(const int16_t *stereo, int frames)
{
    (void)frames;
    if (g_audio_port >= 0) sceAudioOutOutput(g_audio_port, stereo);
    else sceKernelDelayThread(23000);
}
static int audio_thread_main(SceSize args, void *argp)
{
    (void)args;
    void (*fn)(void *) = *(void (**)(void *))argp;
    fn(NULL);
    return 0;
}
/* r413 (port, region check 11-09): MIXER CORE. The mixer is made on core 2 at priority 64 - above every port thread - and since
 * r288 core 2 is the draw passes' (dpl_region): on the device its mixing preempts the region 1-2 ms a frame on foot, 4-9 driving.
 * dpl_mix_core (menu MIXER CORE) is the core wanted for the mixer; R414: 1 is the default (= the menu's): off the draw core
 * (R413 t1: +0.7 fps) and off VEHICLE JOB WORKER's default core 3 (R413 t4 ABAB: core 1 freed, fps a tie); it is still made
 * on core 2 and moved at its first frame. dpl_mix_poll moves the
 * running thread there with a read-back (boot apply runs before the mixer exists, so the move waits for its thread) and
 * writes the 5 s [audio] mixer line: its core, grains, mixing time and late grains (a move that starves the sink shows there). */
SceUID xk_os_audio_thid = -1;                    /* the mixer's thread (xk_audio.c's entry; the sampling profiler uses this helper too) */
int dpl_mix_core = 1;
/* A9 (port, 11-17): AUDIO LOCK LW (menu "audiolw", DEBUG page; default 0 = this initializer, so OFF is today's lock). ON: the
 * mixer lets a game thread waiting for the audio lock in between two voices (xita/recomp/kernel/xk_audio.c, from the next
 * grain; xk_os_audio_mutex_yield below), not after the whole grain; the lock is an LwMutex (from the next frame start,
 * alk_flip below); the WMA pull's 5 s line is printed out of the lock (dpl/dpl_wma.c). Read by xk_audio.c and dpl_wma.c. */
uint32_t dpl_audio_lw = 0;
int xk_os_audio_thread_start(void (*fn)(void *), void *arg)
{
    (void)arg;
    static unsigned nth; char name[16]; snprintf(name, sizeof name, "dpl_mix%u", nth++);
    /* the mixer gets its own core, away from the guest (core 0) */
    SceUID t = sceKernelCreateThread(name, audio_thread_main, 64, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (t < 0) { dpl_logf("[xk] thread %s create failed 0x%08X\n", name, t); return -1; }
    { extern void (*const xk_audio_mixer_entry)(void *);
      if (fn == xk_audio_mixer_entry && xk_os_audio_thid < 0) {
          xk_os_audio_thid = t;
          /* R428 (port, telemetry): the mixer in the 5 s cores line (dpl_cores.c), timed only - its core stays MIXER CORE's */
          extern int dpl_cores_watch_timed(const char *, int) __attribute__((weak));
          if (dpl_cores_watch_timed) dpl_cores_watch_timed(name, t);
          else xk_os_log("[fail] [audio] %s: not in the cores line (no dpl_cores_watch_timed in this build)\n", name);
      } }
    void (*fnv)(void *) = fn;
    return sceKernelStartThread(t, sizeof fnv, &fnv) < 0 ? -1 : 0;
}
/* R428 (port, telemetry; plan A9 AUDIO LOCK, counters only): the dpl_audio mutex's waits by core 0's game thread.
 * xk_os_audio_mutex_lock tries first: taken, it costs what the lock did (one call); refused with
 * SCE_KERNEL_ERROR_MUTEX_FAILED_TO_OWN (another thread holds it: the mixer, a grain at a time; the WMA decoder's ring) the
 * same blocking lock follows, timed only when the caller is the game thread (io_game_thread: a guest fiber's host thread
 * with the baton). A refused try leaves no claim, so who gets the mutex, and when, is as before. Any other try error falls
 * through to the plain lock, untimed, counted for a [fail] line. g_alk_locks counts every lock taken (all threads), changed
 * only while the mutex is held; the wait counters only on the game thread, which also prints and resets them
 * (dpl_mix_poll, every 5 s: "[audio] lock: ..."). */
static uint32_t g_alk_locks, g_alk_waits, g_alk_wait_us, g_alk_worst_us, g_alk_try_errs, g_alk_try_err;
static uint32_t g_alk_lock_errs, g_alk_lock_err;   /* R428 review: failed sceKernelLockMutex calls (logged, never dropped) */
/* A9 (port, 11-17): AUDIO LOCK LW (dpl_audio_lw above). g_alk_mode names the primitive in force: 0 the kernel mutex (today's,
 * the only one in a session the switch is never on in), 1 the LwMutex, made at the first ON. alk_flip changes it at the
 * frame start (dpl_mix_poll: the game thread, holding no audio lock) with both held - always the kernel mutex first, then
 * the LwMutex - and every lock reads it again once it holds a primitive: moved meanwhile, it lets that one go and starts
 * again (ALK_LEFT), so one primitive is in force at a time and the unlock's read names the one held. g_alk_want counts the
 * game thread's blocking waits under way while the switch is on; the mixer hands the lock over (xk_os_audio_mutex_yield)
 * only while it is above 0. Only the game thread's: it runs on core 0, never the mixer's (MIXER CORE is 1-3), so the
 * mixer's spin at priority 64 cannot keep the waiter from running. The hand-overs' counters change only on the mixer,
 * holding the lock; dpl_mix_poll prints them every 5 s while ON or moving and resets the worst. */
static SceKernelLwMutexWork g_audio_lw;
static int g_alk_mode, g_alk_lw_made, g_alk_refused = -1;   /* made: 1, -1 refused (logged); refused: the mode a flip could not reach */
static int g_alk_want;
static uint32_t g_alk_hand, g_alk_hand_us, g_alk_hand_late, g_alk_hand_worst;
#define ALK_LEFT(m, rel) (__builtin_expect(__atomic_load_n(&g_alk_mode, __ATOMIC_RELAXED) != (m), 0) && ((void)(rel), 1))
#define ALK_WANT_IN() (__atomic_load_n(&dpl_audio_lw, __ATOMIC_RELAXED) != 0 && ((void)__atomic_fetch_add(&g_alk_want, 1, __ATOMIC_RELAXED), 1))
#define ALK_WANT_OUT(w) do { if (w) __atomic_fetch_sub(&g_alk_want, 1, __ATOMIC_RELAXED); } while (0)
static void alk_flip(int to)
{
    if (to && g_alk_lw_made <= 0) {
        if (!g_alk_lw_made) {
            const int c = sceKernelCreateLwMutex(&g_audio_lw, "dpl_audio_lw", 0, 0, NULL);
            g_alk_lw_made = c < 0 ? -1 : 1;
            if (c < 0) xk_os_log("[fail] AUDIO LOCK LW: sceKernelCreateLwMutex failed 0x%08X: the audio lock stays the kernel mutex (the mixer's hand-overs still run)\n", (unsigned)c);
        }
        if (g_alk_lw_made < 0) { g_alk_refused = to; return; }
    }
    const int a = sceKernelLockMutex(g_audio_mutex, 1, NULL);
    const int b = a < 0 ? 0 : sceKernelLockLwMutex(&g_audio_lw, 1, NULL);
    if (a >= 0 && b >= 0) {
        __atomic_store_n(&g_alk_mode, to, __ATOMIC_RELEASE);
        sceKernelUnlockLwMutex(&g_audio_lw, 1);
    }
    if (a >= 0) sceKernelUnlockMutex(g_audio_mutex, 1);
    if (a < 0 || b < 0) {
        xk_os_log("[fail] AUDIO LOCK LW: taking the %s for the switch failed 0x%08X: the audio lock stays the %s\n",
                  a < 0 ? "kernel mutex" : "LwMutex", (unsigned)(a < 0 ? a : b), g_alk_mode ? "LwMutex" : "kernel mutex");
        g_alk_refused = to;
        return;
    }
    xk_os_log(to ? "[audio] AUDIO LOCK LW: the audio lock is an LwMutex now; the mixer lets a waiting game thread in between voices\n"
                 : "[audio] AUDIO LOCK LW: the audio lock is the kernel mutex again\n");
}
/* R464 (port, 12-15; coordinator ADD96 BA13): MIXER CORE's move, out of dpl_mix_poll. R463 START 2's boot: the change call
 * returned >= 0 (0x00040000, the old mask) but the read-back still said core 2, and the one-try latch below kept the mixer on
 * the draw core all session (START 1, the same build, moved at once). A move not seen in the read-back is tried again
 * MIX_WAIT frames later, MIX_TRIES tries in all for one wanted core (a new MIXER CORE value starts a new count); each try
 * that does not take writes an [audio] line, the last one the [fail] line, and only then is the core latched as refused. */
#define MIX_TRIES 8
#define MIX_WAIT 30
static int mix_move(void)                        /* core 0, each frame (dpl_mix_poll); returns the core the mixer is on */
{
    static const int k_mask[4] = { SCE_KERNEL_CPU_MASK_USER_0, SCE_KERNEL_CPU_MASK_USER_1, SCE_KERNEL_CPU_MASK_USER_2, 0x80000 };
    static int applied = 2, refused = -1, trying = -1, tries, wait;
    const int want = dpl_mix_core;
    if (want == applied || want == refused || want < 1 || want > 3) return applied;
    if (want != trying) { trying = want; tries = 0; wait = 0; }
    if (wait > 0) { --wait; return applied; }
    const int before = sceKernelGetThreadCpuAffinityMask(xk_os_audio_thid);
    const int r = sceKernelChangeThreadCpuAffinityMask(xk_os_audio_thid, k_mask[want]);
    const int after = sceKernelGetThreadCpuAffinityMask(xk_os_audio_thid);
    ++tries;
    if (r >= 0 && after == k_mask[want]) {
        xk_os_log("[audio] MIXER CORE: the mixer -> core %d (try %d)\n", want, tries);
        applied = want; refused = -1; trying = -1;
        return applied;
    }
    if (after != before && before > 0) sceKernelChangeThreadCpuAffinityMask(xk_os_audio_thid, before);
    if (tries < MIX_TRIES) {
        xk_os_log("[audio] MIXER CORE: the move to core %d did not take (0x%08X, mask 0x%X), try %d of %d; again in %d frames\n",
                  want, (unsigned)r, (unsigned)after, tries, MIX_TRIES, MIX_WAIT);
        wait = MIX_WAIT;
        return applied;
    }
    xk_os_log("[fail] MIXER CORE: moving the mixer to core %d was refused %d times (last 0x%08X, mask 0x%X): it stays on core %d\n",
              want, tries, (unsigned)r, (unsigned)after, applied);
    refused = want; trying = -1;
    return applied;
}
void dpl_mix_poll(void)                          /* core 0, each frame (dpl_menu_frame_start) */
{
    if (xk_os_audio_thid < 0) return;
    const int want = dpl_mix_core, applied = mix_move();     /* the 5 s line prints both, as before R464 */
    {   /* A9 (port, 11-17): AUDIO LOCK LW - the lock's primitive follows the switch here (alk_flip); the WMA pull's 5 s line,
         * noted while ON (dpl/dpl_wma.c), is printed here, out of the lock. Neither runs in a session the switch is never on in. */
        static int seen;
        const int lw = __atomic_load_n(&dpl_audio_lw, __ATOMIC_RELAXED) != 0;
        if (__builtin_expect(lw != g_alk_mode, 0)) { if (lw != g_alk_refused) alk_flip(lw); }
        else if (__builtin_expect(g_alk_refused >= 0, 0)) g_alk_refused = -1;
        if (__builtin_expect(lw | seen, 0)) { extern void dpl_wma_pull_report(void); seen = 1; dpl_wma_pull_report(); }
    }
    extern volatile uint32_t xk_audio_grains, xk_audio_late;
    extern volatile uint64_t xk_audio_mix_us;
    static uint64_t next_us, mu0; static uint32_t g0, l0;
    static uint32_t lk0, aw0, au0, te0, le0;     /* R428: the audio lock's counters at the last line */
    static uint32_t ah0, ahu0, ahl0;             /* A9: the hand-overs' counters at the last line they were in */
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (now < next_us) return;
    const uint32_t g = xk_audio_grains, l = xk_audio_late; const uint64_t mu = xk_audio_mix_us;
    const uint32_t lk = __atomic_load_n(&g_alk_locks, __ATOMIC_RELAXED), te = __atomic_load_n(&g_alk_try_errs, __ATOMIC_RELAXED);
    const uint32_t le = __atomic_load_n(&g_alk_lock_errs, __ATOMIC_RELAXED);
    if (next_us) {
        const double s = (double)(now - next_us + 5000000u) / 1e6;
        xk_os_log("[audio] mixer on core %d (MIXER CORE %d): %u grains, mixing %.0f us a grain, %.2f ms a second, late grains %u in 5 s\n",
                  applied, want, g - g0, g - g0 ? (double)(mu - mu0) / (double)(g - g0) : 0.0, (double)(mu - mu0) / 1000.0 / (s > 0 ? s : 5.0), l - l0);
        xk_os_log("[audio] lock: %u waits, %u us, worst %u us in 5 s (game thread); %u locks taken in 5 s (all threads)\n",
                  g_alk_waits - aw0, g_alk_wait_us - au0, g_alk_worst_us, lk - lk0);
        {   /* A9 (port, 11-17): AUDIO LOCK LW's hand-overs (xk_os_audio_mutex_yield) - only while ON or moving */
            const uint32_t h = __atomic_load_n(&g_alk_hand, __ATOMIC_RELAXED);
            if (__atomic_load_n(&dpl_audio_lw, __ATOMIC_RELAXED) || g_alk_mode || h != ah0) {
                const uint32_t hu = __atomic_load_n(&g_alk_hand_us, __ATOMIC_RELAXED), hl = __atomic_load_n(&g_alk_hand_late, __ATOMIC_RELAXED);
                xk_os_log("[audio] lock hand-overs (AUDIO LOCK LW %s, %s): %u in 5 s, %.1f us each, worst %u us, %u over 2 ms\n",
                          dpl_audio_lw ? "ON" : "OFF", g_alk_mode ? "LwMutex" : "kernel mutex", h - ah0,
                          h != ah0 ? (double)(hu - ahu0) / (double)(h - ah0) : 0.0, __atomic_exchange_n(&g_alk_hand_worst, 0u, __ATOMIC_RELAXED), hl - ahl0);
                ah0 = h; ahu0 = hu; ahl0 = hl;
            }
        }
        if (te != te0)
            xk_os_log("[fail] audio lock: the try-lock failed %u times in 5 s (last 0x%08X, not FAILED_TO_OWN): those locks were taken untimed\n",
                      te - te0, (unsigned)__atomic_load_n(&g_alk_try_err, __ATOMIC_RELAXED));
        if (le != le0)
            xk_os_log("[fail] audio lock: sceKernelLockMutex failed %u times in 5 s (last 0x%08X): those callers ran without the lock\n",
                      le - le0, (unsigned)__atomic_load_n(&g_alk_lock_err, __ATOMIC_RELAXED));
    }
    g0 = g; l0 = l; mu0 = mu; next_us = now + 5000000u;
    lk0 = lk; te0 = te; le0 = le; aw0 = g_alk_waits; au0 = g_alk_wait_us; g_alk_worst_us = 0;
}
/* A9 (port, 11-17): a game-thread wait whose lock met a flip (let go, started again): counted as a wait, not as a lock */
static inline void alk_waited(uint32_t d) { ++g_alk_waits; g_alk_wait_us += d; if (d > g_alk_worst_us) g_alk_worst_us = d; }
/* A9 (port, 11-17): AUDIO LOCK LW's lock - xk_os_audio_mutex_lock's steps (below) on the LwMutex, with the same counters and
 * [fail] lines (their codes are the LwMutex calls' then). 1: held, or its lock failed (as there: the caller runs without
 * it); 0: the mode moved while it waited (let go: start again). */
static int alk_lock_lw(void)
{
    const int tr = sceKernelTryLockLwMutex(&g_audio_lw, 1);
    if (tr >= 0) { if (ALK_LEFT(1, sceKernelUnlockLwMutex(&g_audio_lw, 1))) return 0; ++g_alk_locks; return 1; }
    if (tr != (int)SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN || !io_game_thread()) {
        if (tr != (int)SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN) {
            __atomic_store_n(&g_alk_try_err, (uint32_t)tr, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_alk_try_errs, 1u, __ATOMIC_RELAXED);
        }
        const int lr = sceKernelLockLwMutex(&g_audio_lw, 1, NULL);
        if (lr >= 0) { if (ALK_LEFT(1, sceKernelUnlockLwMutex(&g_audio_lw, 1))) return 0; ++g_alk_locks; }
        else { __atomic_store_n(&g_alk_lock_err, (uint32_t)lr, __ATOMIC_RELAXED); __atomic_fetch_add(&g_alk_lock_errs, 1u, __ATOMIC_RELAXED); }
        return 1;
    }
    const int w = ALK_WANT_IN();
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    const int r = sceKernelLockLwMutex(&g_audio_lw, 1, NULL);
    ALK_WANT_OUT(w);
    const uint32_t d = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    if (r < 0) { __atomic_store_n(&g_alk_lock_err, (uint32_t)r, __ATOMIC_RELAXED); __atomic_fetch_add(&g_alk_lock_errs, 1u, __ATOMIC_RELAXED); return 1; }
    if (ALK_LEFT(1, sceKernelUnlockLwMutex(&g_audio_lw, 1))) { alk_waited(d); return 0; }
    ++g_alk_locks; alk_waited(d);
    return 1;
}
void xk_os_audio_mutex_lock(void)               /* R428: try first; the waits timed (the counters above dpl_mix_poll) */
{
    if (g_audio_mutex < 0) return;
again:                                           /* A9: AUDIO LOCK LW - the primitive g_alk_mode names (moved meanwhile: again) */
    if (__builtin_expect(__atomic_load_n(&g_alk_mode, __ATOMIC_RELAXED) != 0, 0)) { if (alk_lock_lw()) return; goto again; }
    const int tr = sceKernelTryLockMutex(g_audio_mutex, 1);
    if (tr >= 0) { if (ALK_LEFT(0, sceKernelUnlockMutex(g_audio_mutex, 1))) goto again; ++g_alk_locks; return; }
    if (tr != (int)SCE_KERNEL_ERROR_MUTEX_FAILED_TO_OWN || !io_game_thread()) {
        if (tr != (int)SCE_KERNEL_ERROR_MUTEX_FAILED_TO_OWN) {
            __atomic_store_n(&g_alk_try_err, (uint32_t)tr, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_alk_try_errs, 1u, __ATOMIC_RELAXED);
        }
        const int lr = sceKernelLockMutex(g_audio_mutex, 1, NULL);
        if (lr >= 0) { if (ALK_LEFT(0, sceKernelUnlockMutex(g_audio_mutex, 1))) goto again; ++g_alk_locks; }
        else { __atomic_store_n(&g_alk_lock_err, (uint32_t)lr, __ATOMIC_RELAXED); __atomic_fetch_add(&g_alk_lock_errs, 1u, __ATOMIC_RELAXED); }
        return;
    }
    const int w = ALK_WANT_IN();                 /* A9: AUDIO LOCK LW on: the mixer hands the lock over between voices */
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    const int r = sceKernelLockMutex(g_audio_mutex, 1, NULL);
    ALK_WANT_OUT(w);
    const uint32_t d = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    if (r < 0) { __atomic_store_n(&g_alk_lock_err, (uint32_t)r, __ATOMIC_RELAXED); __atomic_fetch_add(&g_alk_lock_errs, 1u, __ATOMIC_RELAXED); return; }
    if (ALK_LEFT(0, sceKernelUnlockMutex(g_audio_mutex, 1))) { alk_waited(d); goto again; }
    ++g_alk_locks; ++g_alk_waits; g_alk_wait_us += d;
    if (d > g_alk_worst_us) g_alk_worst_us = d;
}
void xk_os_audio_mutex_unlock(void)             /* A9: the primitive held (the mode cannot move while one is held: alk_flip takes both) */
{
    if (g_audio_mutex < 0) return;
    if (__builtin_expect(__atomic_load_n(&g_alk_mode, __ATOMIC_RELAXED) != 0, 0)) sceKernelUnlockLwMutex(&g_audio_lw, 1);
    else sceKernelUnlockMutex(g_audio_mutex, 1);
}
/* A9 (port, 11-17): AUDIO LOCK LW's hand-over - the mixer (xk_audio_mix: holding the lock, after each voice it mixed in a grain
 * that started with the switch on). Nothing unless the game thread waits (g_alk_want); then it lets the lock go, spins until
 * the waiter has it (it wakes on core 0; the clock every 64 turns, 2 ms at most: "over 2 ms") so it cannot take the lock
 * straight back, and locks again (the mixer's lock: untimed, one more in "locks taken"). */
void xk_os_audio_mutex_yield(void)
{
    if (__builtin_expect(!__atomic_load_n(&g_alk_want, __ATOMIC_RELAXED), 1)) return;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    xk_os_audio_mutex_unlock();
    uint32_t late = 0;
    for (unsigned turns = 0; __atomic_load_n(&g_alk_want, __ATOMIC_RELAXED); ) {
        if (!(++turns & 63u) && sceKernelGetProcessTimeWide() - t0 > 2000u) { late = 1; break; }
    }
    xk_os_audio_mutex_lock();
    const uint32_t d = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    ++g_alk_hand; g_alk_hand_us += d; g_alk_hand_late += late;
    uint32_t c = __atomic_load_n(&g_alk_hand_worst, __ATOMIC_RELAXED);
    while (d > c && !__atomic_compare_exchange_n(&g_alk_hand_worst, &c, d, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
/* R443 (port, 11-15): HITCH LOG (dpl/dpl_hitch.c): the game thread's lock waits so far, us (never reset; wraps at 2^32) */
uint32_t xk_os_audio_lock_wait_us(void) { return g_alk_wait_us; }
#endif /* __vita__ */
