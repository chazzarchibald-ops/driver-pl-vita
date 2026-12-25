/* dpl_log.c - see dpl_log.h.
 *
 * Writers only copy their text into a 256 KB ring; a logger thread (priority 191, the lowest user priority; a
 * dpl_cores helper, so core 3 when CPU 3 is ours, as the cores lines show; core 2 only without dpl_cores) mirrors it
 * to sceClibPrintf - which the PrincessLog plugin sends over the network, one connection per print - and
 * appends it to ux0:data/DPLVita/dpl.log in 64 KB writes, about once a second. Both used to happen on the
 * writer's thread: in a mission, the three 5-second statistics lines and the card flush cost the guest
 * thread ~16 ms a frame on average (r60's present timer). A full ring drops text (counted, reported) rather
 * than stall the game. Before the thread exists (dpl_log_open) and in dpl_log_flush/dpl_log_sync (fatal
 * paths, exit) the ring is drained on the caller's thread.
 *
 * QC0 (quiet-core3-boot rev 2, 11-30; log only, EXACT): core 3 loses 24-25 % to load no port thread explains, 16-18 %
 * on some launches (R450 A16 vs A19; A17 stepped 25 -> 17 inside one launch). Two reads, context for the QC tests:
 * - once at boot (dpl_log_syscensus): the taiHEN config the launch ran with (ux0:tai wins over ur0:tai), its size,
 *   FNV-1a and date, the plugins in *KERNEL / *main / *ALL / this title's section, and the Vita's uptime (a fresh
 *   reboot reads low): it ties a launch's core-3 state to a boot config. The boot part runs on the main thread;
 * - every 5 s: the console mirror's cost ("[log] console mirror ..."): prints, KB, the wall time inside sceClibPrintf
 *   and the CPU (runClocks) of the threads that drain the ring - dpl_log, and dpl_power's 2 s flush, both on core 3.
 *   CONTEXT ONLY, it cannot name the mirror: the wall time includes every preemption by the very load it would explain,
 *   and runClocks never sees kernel-side sends (PrincessLog / NetLoggingMgr). The QC1 A/B (DPL_LOG_CONSOLE=0) decides.
 * No new thread, no priority change, no game state; refused calls give one [fail] line each.
 *
 * PO-21 (port, 12-14; research/log_stops_1214, the coordinator's ADD68): the ~10 s stops. In 9 blocks of 190 device logs
 * the write below burned 2..24 s of this thread's CPU inside sceIoWrite, and the game's own card reads waited behind it.
 * Nearly all of them were writes that make the file grow into new space; WHY the growing burns CPU is not known. Two parts:
 * - LOG WRITE TIMER (always on, log only): every write to the card is timed. One line for each that takes 0.5 s or more
 *   (wall, CPU, bytes, offset, whether the file grew), one [fail] line for a refused or short write (silent before), and
 *   one line a minute with the normal cost;
 * - LOG SPACE AHEAD (menu row, read at boot, dpl_log_space_ahead): before the game starts the file is made 8 MB longer
 *   with zeros, so the lines of play land on space the file already owns. A clean end cuts the rest off again; a game
 *   closed from the LiveArea leaves the zeros at the file's end (the PC tools cut them). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/appmgr.h>
#include <psp2/io/devctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include "dpl_log.h"

#define RING (256 * 1024)
#define FILEBUF (64 * 1024)
static SceUID g_fd = -1;
static SceUID g_lock = -1;                  /* the ring */
static SceUID g_out_lock = -1;              /* the outputs (logger thread vs a synchronous drain) */
static SceUID g_wake = -1;
static char g_ring[RING];
static unsigned g_head, g_tail;             /* head: next byte written; tail: next byte to output (both mod RING) */
static unsigned g_dropped;
static char g_file[FILEBUF];
static unsigned g_file_used;
static uint64_t g_last_flush;
static int g_thread_on;

/* DPL_LOG_CONSOLE=0 (env.txt) stops the sceClibPrintf mirror: PrincessLog can freeze under a heavy log
 * (its README), e.g. with XV_DSOUND_LOG on. Read once, after env.txt has been applied. */
static int console_on(void)
{
    static int on = -1;
    extern int g_dpl_env_loaded;
    if (on < 0 && g_dpl_env_loaded) { const char *e = getenv("DPL_LOG_CONSOLE"); on = !e || atoi(e) != 0; }
    return on != 0;
}

/* PO-21: every write to the card. All of this is touched only under g_out_lock, or before the logger exists. */
#define SLOW_US 500000u                      /* a write this long gets its own line */
#define AHEAD_PIECE (1024u * 1024u)          /* ADD68: the stops go with the number of growing writes, so few big ones */
#define AHEAD_PIECES 8u
#define AHEAD_KEEP_MB 256u                   /* ux0 room that must stay free after it (as a snapshot's, dpl_render_vgl.c) */
int dpl_log_ahead = 0;                       /* menu row LOG SPACE AHEAD; dpl_main.c reads the saved row before the menu exists */
static uint64_t g_off;                       /* the file position: where the next line lands */
static uint64_t g_ahead;                     /* the file's end made ahead (0 = none): a write that ends below it does not grow the file */
typedef struct { uint64_t off; uint32_t bytes, ms, cpu_ms, at_ds, grew, piece; int r; } card_rec;
static card_rec g_rec[8];                    /* slow or failed writes since the last report */
static unsigned g_rec_n, g_rec_lost, g_fail_said;
static unsigned g_wr_n, g_wr_worst_us;
static uint64_t g_wr_us, g_wr_bytes, g_wr_t0;
static uint64_t own_run_us(void);

/* piece 0: a log write at the file position. piece 1..: that piece of zeros, at `at`; the position must not move. */
static int card_write(const void *p, unsigned n, unsigned piece, uint64_t at)
{
    const uint64_t off = piece ? at : g_off, c0 = own_run_us(), t0 = sceKernelGetProcessTimeWide();
    const int r = piece ? sceIoPwrite(g_fd, p, n, (SceOff)at) : sceIoWrite(g_fd, p, n);
    const uint64_t t1 = sceKernelGetProcessTimeWide(), us = t1 - t0, c1 = own_run_us();
    if (!piece) {
        if (r > 0) g_off += (unsigned)r;
        ++g_wr_n; g_wr_us += us; g_wr_bytes += r > 0 ? (unsigned)r : 0;
        if (us > g_wr_worst_us) g_wr_worst_us = us > 0xFFFFFFFFu ? 0xFFFFFFFFu : (unsigned)us;
    }
    if (us >= SLOW_US || r != (int)n) {      /* never log here: the caller holds g_out_lock; card_report prints it */
        if (g_rec_n == sizeof g_rec / sizeof g_rec[0]) ++g_rec_lost;
        else g_rec[g_rec_n++] = (card_rec){ off, n, (uint32_t)(us / 1000), c0 && c1 >= c0 ? (uint32_t)((c1 - c0) / 1000) : 0,
                                            (uint32_t)(t0 / 100000), off + n > g_ahead, piece, r };
    }
    return r;
}

static void file_flush(void)
{
    if (g_fd >= 0 && g_file_used) card_write(g_file, g_file_used, 0, 0);
    g_file_used = 0;
    g_last_flush = sceKernelGetProcessTimeWide();
}

/* r332 (the user 10-27): the in-game menu's LOG FILE row. 0: lines go only to the console / the network listener, not
 * to dpl.log on the card (but the RARE LINES below). Read when a line is output, so the boot's lines before options.txt is applied are still in
 * the file (a crash there stays readable). */
int dpl_log_file = 1;

/* RARE LINES (port, 12-24, ADD96 BA461 3; research/port_rarelog_1224): with LOG FILE = OFF these still go to dpl.log, so a
 * freeze or an error is not lost: a line with [fail], [chaselog] or FATAL, and a FREEZE line with up to 80 [cores] lines after
 * it. On the logs of R480 to R484 that is 1 to 55 KB a launch instead of 8 to 14 MB. Written when 10 s old, a FREEZE at once;
 * 512 KB a launch at most, said in the file. Before the first of them in 10 s, one line with the time. Under g_out_lock. */
#define RARE_MAX (512u * 1024u)
#define RARE_HOLD_US 10000000u
static char g_rl[1100];                     /* the line being put together: the ring is read in pieces that cut lines */
static unsigned g_rl_n, g_rare_bytes, g_rare_block;
static uint64_t g_rare_t0, g_rare_stamp;    /* the oldest line not yet on the card; the last line with the time */
static int g_rare_on, g_rare_now;           /* LOG FILE is OFF (seen by output); 1 = to the card at this drain */

static void rare_put(const char *p, unsigned n)
{
    if (g_file_used + n > FILEBUF) file_flush();
    if (!g_file_used) g_rare_t0 = sceKernelGetProcessTimeWide();
    memcpy(g_file + g_file_used, p, n);
    g_file_used += n; g_rare_bytes += n;
}

static void rare_line(void)                  /* g_rl holds one whole line and its end */
{
    g_rl[g_rl_n] = 0;
    const int fz = strstr(g_rl, "FREEZE REPORT") != NULL || strstr(g_rl, "FREEZE TEST") != NULL;
    int keep = fz || strstr(g_rl, "[fail]") || strstr(g_rl, "[chaselog]") || strstr(g_rl, "FATAL");
    if (fz) { g_rare_block = 80; g_rare_now = 1; }
    else if (g_rare_block) { --g_rare_block; if (strstr(g_rl, "[cores]")) keep = g_rare_now = 1; }
    if (!keep || g_rare_bytes >= RARE_MAX) return;
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (!g_rare_stamp || now - g_rare_stamp >= RARE_HOLD_US) {
        char m[64];
        const int k = snprintf(m, sizeof m, "[log] at %u.%u s:\n", (unsigned)(now / 1000000), (unsigned)(now / 100000 % 10));
        rare_put(m, (unsigned)k);
        g_rare_stamp = now;
    }
    rare_put(g_rl, g_rl_n);
    if (g_rare_bytes >= RARE_MAX) {
        static const char m[] = "[log] LOG FILE is OFF: 512 KB of rare lines this launch, no more of them\n";
        rare_put(m, sizeof m - 1);
    }
}

static void rare_output(const char *p, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        if (g_rl_n < sizeof g_rl - 2) g_rl[g_rl_n++] = p[i];
        else if (p[i] == '\n') g_rl[g_rl_n++] = '\n';           /* a longer line loses its rest, never its end */
        if (p[i] == '\n') { rare_line(); g_rl_n = 0; }
    }
}

/* QC0: the console mirror's cost since the last report (touched only under g_out_lock, or before the logger exists) */
static unsigned g_con_prints, g_con_bytes, g_con_worst_us, g_con_off_said;
static uint64_t g_con_wall_us, g_con_cpu_us, g_con_t0;
static int g_con_ti_err, g_con_ti_said;     /* the first refused sceKernelGetThreadInfo (reported once by con_report) */

static uint64_t own_run_us(void)            /* this thread's run time so far (runClocks, us); 0 if refused */
{
    SceKernelThreadInfo ti;
    memset(&ti, 0, sizeof ti);
    ti.size = sizeof ti;
    const int r = sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti);
    if (r < 0) { if (!g_con_ti_err) g_con_ti_err = r; return 0; }   /* never log here: output() holds g_out_lock */
    return (uint64_t)ti.runClocks;
}

static void output(const char *p, unsigned n)
{
    if (console_on()) {                      /* in pieces: sceClibPrintf formats into a bounded buffer */
        const uint64_t c0 = own_run_us();
        for (unsigned o = 0; o < n; o += 512) {
            const uint64_t w0 = sceKernelGetProcessTimeWide();
            sceClibPrintf("%.*s", (int)(n - o < 512 ? n - o : 512), p + o);
            const uint64_t dw = sceKernelGetProcessTimeWide() - w0;
            g_con_wall_us += dw;
            if (dw > g_con_worst_us) g_con_worst_us = dw > 0xFFFFFFFFu ? 0xFFFFFFFFu : (unsigned)dw;
            ++g_con_prints;
        }
        const uint64_t c1 = own_run_us();
        if (c0 && c1 >= c0) g_con_cpu_us += c1 - c0;
        g_con_bytes += n;
    }
    if (!dpl_log_file) {
        if (!g_rare_on) {
            static const char m[] = "[log] LOG FILE is OFF: from here only [fail], FREEZE and [chaselog] lines\n";
            if (g_file_used) file_flush();
            g_rare_on = 1; g_rl_n = 0; rare_put(m, sizeof m - 1);
        }
        rare_output(p, n);
        return;
    }
    g_rare_on = 0;
    if (g_file_used + n > FILEBUF) file_flush();
    if (n > FILEBUF) { if (g_fd >= 0) card_write(p, n, 0, 0); }
    else { memcpy(g_file + g_file_used, p, n); g_file_used += n; }
}

/* QC0: every >= 5 s, one line on the mirror's cost (integer maths only). The line itself goes through output(), so it
 * is mirrored too and counts in the next window. With the mirror off it says so once. Wall and CPU are the draining
 * threads' (dpl_log + dpl_power, core 3): context only, see the head comment. */
static void con_report(void)
{
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (!g_con_t0) { g_con_t0 = now; return; }
    const uint64_t win = now - g_con_t0;
    if (win < 5000000) return;
    char m[384];
    int k = 0;
    if (g_con_ti_err && !g_con_ti_said) {
        k = snprintf(m, sizeof m, "[fail] [log] console mirror: sceKernelGetThreadInfo 0x%08X: its CPU column leaves out the drains"
                     " it refused (said once)\n", (unsigned)g_con_ti_err);
        g_con_ti_said = 1;
        if (k > 0) output(m, (unsigned)(k < (int)sizeof m ? k : (int)sizeof m - 1));
        k = 0;
    }
    if (g_con_prints)
        k = snprintf(m, sizeof m, "[log] console mirror (sceClibPrintf; PrincessLog sends it on): %u prints, %u KB in %u.%u s;"
                     " inside them %u.%02u ms wall (worst %u us; on dpl_log + dpl_power, core 3, preemption included),"
                     " %u.%02u ms of dpl_log + dpl_power CPU (runClocks; kernel-side sends not seen): context, QC1 decides\n",
                     g_con_prints, (g_con_bytes + 512) / 1024, (unsigned)(win / 1000000), (unsigned)(win / 100000 % 10),
                     (unsigned)(g_con_wall_us / 1000), (unsigned)(g_con_wall_us / 10 % 100), g_con_worst_us,
                     (unsigned)(g_con_cpu_us / 1000), (unsigned)(g_con_cpu_us / 10 % 100));
    else if (!console_on() && !g_con_off_said) {
        k = snprintf(m, sizeof m, "[log] console mirror off (env DPL_LOG_CONSOLE=0): nothing goes to sceClibPrintf\n");
        g_con_off_said = 1;
    }
    g_con_prints = g_con_bytes = g_con_worst_us = 0;
    g_con_wall_us = g_con_cpu_us = 0;
    g_con_t0 = now;
    if (k > 0) output(m, (unsigned)(k < (int)sizeof m ? k : (int)sizeof m - 1));
}

/* PO-21: the slow and failed writes since the last call, and one line a minute. Its own lines go through output() and can
 * write to the card again: the records are taken out first. */
static void card_report(void)
{
    char m[320];
    if (g_rec_n) {
        card_rec rec[sizeof g_rec / sizeof g_rec[0]];
        const unsigned n = g_rec_n, lost = g_rec_lost;
        memcpy(rec, g_rec, n * sizeof rec[0]);
        g_rec_n = g_rec_lost = 0;
        for (unsigned i = 0; i < n; ++i) {
            const card_rec *c = &rec[i];
            char what[40];
            if (c->piece) snprintf(what, sizeof what, "SPACE AHEAD piece %u of %u", (unsigned)c->piece, AHEAD_PIECES);
            else snprintf(what, sizeof what, "a log write");
            int k = 0;
            if (c->ms >= SLOW_US / 1000)
                k = snprintf(m, sizeof m, "[log] SLOW CARD WRITE: %s, %u ms (CPU %u ms), %u bytes at %u of dpl.log, %s, %u.%u s after the start\n",
                             what, (unsigned)c->ms, (unsigned)c->cpu_ms, (unsigned)c->bytes, (unsigned)c->off,
                             c->grew ? "THE FILE GROWS" : "inside the space made ahead", (unsigned)(c->at_ds / 10), (unsigned)(c->at_ds % 10));
            if (k > 0) output(m, (unsigned)(k < (int)sizeof m ? k : (int)sizeof m - 1));
            if (c->r != (int)c->bytes && g_fail_said < 3) {
                ++g_fail_said;
                k = snprintf(m, sizeof m, "[fail] [log] %s of %u bytes at %u of dpl.log: 0x%08X%s%s\n", what, (unsigned)c->bytes, (unsigned)c->off,
                             (unsigned)c->r, c->piece ? "" : ": that text is lost", g_fail_said == 3 ? " (said three times, not again)" : "");
                if (k > 0) output(m, (unsigned)(k < (int)sizeof m ? k : (int)sizeof m - 1));
            }
        }
        if (lost) { const int k = snprintf(m, sizeof m, "[log] %u more slow or failed card writes not listed\n", lost); output(m, (unsigned)k); }
    }
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (!g_wr_t0) { g_wr_t0 = now; return; }
    if (now - g_wr_t0 < 60000000 || !g_wr_n) return;
    const int k = snprintf(m, sizeof m, "[log] card: %u writes, %u KB in %u s, %u.%u ms in all, longest %u.%u ms; dpl.log at %u KB, made ahead to %u KB\n",
                           g_wr_n, (unsigned)(g_wr_bytes >> 10), (unsigned)((now - g_wr_t0) / 1000000), (unsigned)(g_wr_us / 1000),
                           (unsigned)(g_wr_us / 100 % 10), g_wr_worst_us / 1000, g_wr_worst_us / 100 % 10, (unsigned)(g_off >> 10), (unsigned)(g_ahead >> 10));
    g_wr_n = g_wr_worst_us = 0;
    g_wr_us = g_wr_bytes = 0;
    g_wr_t0 = now;
    if (k > 0) output(m, (unsigned)(k < (int)sizeof m ? k : (int)sizeof m - 1));
}

/* Move what the ring holds to the outputs. Copies out under the ring lock, prints without it. */
static void drain(int flush_file)
{
    static char chunk[16 * 1024];
    if (g_out_lock >= 0) sceKernelLockMutex(g_out_lock, 1, NULL);
    for (;;) {
        unsigned n = 0, dropped = 0;
        if (g_lock >= 0) sceKernelLockMutex(g_lock, 1, NULL);
        unsigned avail = g_head - g_tail;
        n = avail < sizeof chunk ? avail : sizeof chunk;
        for (unsigned i = 0; i < n; ) {     /* at most two pieces: up to the ring's end, then from its start */
            unsigned at = (g_tail + i) % RING, run = RING - at;
            if (run > n - i) run = n - i;
            memcpy(chunk + i, g_ring + at, run);
            i += run;
        }
        g_tail += n;
        dropped = g_dropped; g_dropped = 0;
        if (g_lock >= 0) sceKernelUnlockMutex(g_lock, 1);
        if (dropped) { char m[96]; int k = snprintf(m, sizeof m, "[log] %u bytes of log text dropped (ring full)\n", dropped); output(m, (unsigned)k); }
        if (!n) break;
        output(chunk, n);
    }
    con_report();
    card_report();
    if (g_rare_on) {                         /* LOG FILE = OFF: few small writes; dpl_power's flush every 2 s does not count */
        if (g_file_used && (g_rare_now || sceKernelGetProcessTimeWide() - g_rare_t0 > RARE_HOLD_US)) file_flush();
        g_rare_now = 0;
    } else if (flush_file || sceKernelGetProcessTimeWide() - g_last_flush > 1000000) file_flush();
    if (g_out_lock >= 0) sceKernelUnlockMutex(g_out_lock, 1);
}

static int logger_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        SceUInt timeout = 200000;           /* a writer's signal, or every 0.2 s */
        sceKernelWaitSema(g_wake, 1, &timeout);
        drain(0);
        {   extern void dpl_freeze_tick(void) __attribute__((weak));   /* FREEZE REPORT (port, 12-24; dpl/dpl_freeze.inc): one look a second */
            if (dpl_freeze_tick) dpl_freeze_tick(); }
    }
    return 0;
}

void dpl_log_open(const char *path)
{
    g_lock = sceKernelCreateMutex("dpl_log", 0, 0, NULL);
    g_out_lock = sceKernelCreateMutex("dpl_log_out", 0, 0, NULL);
    g_fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    g_wake = sceKernelCreateSema("dpl_log_wake", 0, 0, 1, NULL);
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c: a helper */
    SceUID t = g_wake < 0 ? -1 : dpl_cores_create ? dpl_cores_create("dpl_log", logger_thread, 191, 0x4000, 2 /* DPL_ROLE_HELPER */)
                                                  : sceKernelCreateThread("dpl_log", logger_thread, 191, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (t >= 0 && sceKernelStartThread(t, 0, NULL) >= 0) g_thread_on = 1;
}

void dpl_log_write(const char *text, unsigned length)
{
    if (!length) return;
    if (g_lock >= 0) sceKernelLockMutex(g_lock, 1, NULL);
    unsigned room = RING - (g_head - g_tail);
    if (length > room) { g_dropped += length; length = 0; }
    for (unsigned i = 0; i < length; ) {
        unsigned at = (g_head + i) % RING, run = RING - at;
        if (run > length - i) run = length - i;
        memcpy(g_ring + at, text + i, run);
        i += run;
    }
    g_head += length;
    int signal = g_head - g_tail >= RING / 4;   /* a burst: wake the logger before its next round */
    if (g_lock >= 0) sceKernelUnlockMutex(g_lock, 1);
    if (!g_thread_on) drain(0);
    else if (signal) sceKernelSignalSema(g_wake, 1);
}

void dpl_logf(const char *fmt, ...)
{
    char line[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof line) memcpy(line + sizeof line - 10, " [TRUNC]\n", 10);   /* r354: never cut silently */
    dpl_log_write(line, n < (int)sizeof line ? (unsigned)n : sizeof line - 1);
}

/* Everything written so far, out now, on the caller's thread (fatal paths and exit rely on it). The periodic
 * flush only writes: forcing the card to commit (sceIoSyncByFd) every couple of seconds was a visible hitch in
 * the movies and the menus. The commit happens at exit (dpl_log_sync). */
void dpl_log_flush(void) { drain(1); }

void dpl_log_sync(void)
{
    dpl_log_flush();
    if (g_out_lock >= 0) sceKernelLockMutex(g_out_lock, 1, NULL);
    if (g_rare_on) file_flush();             /* the end: the rare lines too, however young */
    if (g_fd >= 0 && g_ahead) {              /* PO-21: the zeros made ahead that no line reached go away; asked once */
        if (g_ahead > g_off) {
            SceIoStat st;
            memset(&st, 0, sizeof st);
            st.st_size = (SceOff)g_off;
            const int r = sceIoChstatByFd(g_fd, &st, SCE_CST_SIZE);
            if (r < 0) {
                char m[160];
                const int k = snprintf(m, sizeof m, "[fail] [log] SPACE AHEAD: cutting dpl.log to %u bytes 0x%08X: zeros stay at its end\n",
                                       (unsigned)g_off, (unsigned)r);
                if (k > 0) output(m, (unsigned)(k < (int)sizeof m ? k : (int)sizeof m - 1));
                file_flush();
            }
        }
        g_ahead = 0;
    }
    if (g_fd >= 0) sceIoSyncByFd(g_fd, 0);
    if (g_out_lock >= 0) sceKernelUnlockMutex(g_out_lock, 1);
}

/* PO-21: the card's room, then (on) LOG SPACE AHEAD. On main's thread at boot, before the arena and the GPU take their
 * memory: the 1 MB of zeros is given back here. The logger runs beside it. Each piece goes under g_out_lock after a flush
 * and starts at the end of the pieces before it or at the file position, whichever is further: no line is ever overwritten. */
void dpl_log_space_ahead(int on)
{
    SceIoDevInfo di;
    memset(&di, 0, sizeof di);
    const int dr = sceIoDevctl("ux0:", 0x3001, NULL, 0, &di, (int)sizeof di);
    if (dr < 0) dpl_logf("[fail] [log] card: ux0's free space is unknown (sceIoDevctl 0x%08X)\n", (unsigned)dr);
    else dpl_logf("[log] card: ux0 has %u MB free of %u MB, clusters of %u KB\n", (unsigned)((uint64_t)di.free_size >> 20),
                  (unsigned)((uint64_t)di.max_size >> 20), (unsigned)di.cluster_size >> 10);
    if (g_fd < 0) return;
    if (!on) { dpl_logf("[log] SPACE AHEAD off: dpl.log grows as it is written\n"); return; }
    if (dr >= 0 && (uint64_t)di.free_size < ((uint64_t)AHEAD_KEEP_MB << 20) + (uint64_t)AHEAD_PIECES * AHEAD_PIECE) {
        dpl_logf("[fail] [log] SPACE AHEAD: not made, %u MB of ux0 must stay free: dpl.log grows as it is written\n", AHEAD_KEEP_MB);
        return;
    }
    void *zero = NULL;
    const SceUID b = sceKernelAllocMemBlock("dpl_log_ahead", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, AHEAD_PIECE, NULL);
    if (b < 0 || sceKernelGetMemBlockBase(b, &zero) < 0 || !zero) {
        dpl_logf("[fail] [log] SPACE AHEAD: no 1 MB for the zeros (0x%08X): dpl.log grows as it is written\n", (unsigned)b);
        if (b >= 0) sceKernelFreeMemBlock(b);
        return;
    }
    memset(zero, 0, AHEAD_PIECE);
    uint64_t end = 0, from = 0, worst = 0;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    unsigned k = 0, moved = 0;
    int r = 0;
    for (; k < AHEAD_PIECES; ++k) {
        if (g_out_lock >= 0) sceKernelLockMutex(g_out_lock, 1, NULL);
        file_flush();
        if (end < g_off) end = g_off;
        if (!k) from = end;
        const uint64_t w0 = sceKernelGetProcessTimeWide();
        r = card_write(zero, AHEAD_PIECE, k + 1, end);
        const uint64_t w = sceKernelGetProcessTimeWide() - w0;
        if (w > worst) worst = w;
        if (r > 0) { end += (unsigned)r; g_ahead = end; }
        if (sceIoLseek(g_fd, 0, SCE_SEEK_CUR) != (SceOff)g_off) { ++moved; sceIoLseek(g_fd, (SceOff)g_off, SCE_SEEK_SET); }
        if (g_out_lock >= 0) sceKernelUnlockMutex(g_out_lock, 1);
        if (r != (int)AHEAD_PIECE) break;
    }
    const uint64_t us = sceKernelGetProcessTimeWide() - t0;
    const int fr = sceKernelFreeMemBlock(b);
    dpl_logf("[log] SPACE AHEAD: %u of %u pieces of 1 MB, dpl.log made ahead from byte %u to %u in %u ms, longest piece %u ms%s\n", k, AHEAD_PIECES,
             (unsigned)from, (unsigned)end, (unsigned)(us / 1000), (unsigned)(worst / 1000), k == AHEAD_PIECES ? "" : " - the rest grows as it is written");
    if (moved) dpl_logf("[fail] [log] SPACE AHEAD: sceIoPwrite moved the file position %u times: put back\n", moved);
    if (fr < 0) dpl_logf("[fail] [log] SPACE AHEAD: its 1 MB was not given back: 0x%08X\n", (unsigned)fr);
}

/* QC0: one section's active plugin lines of a taiHEN config as basenames ("ur0:tai/kubridge.skprx" -> kubridge),
 * in "[sys] tai *NAME count: ..." lines of <= ~180 characters. buf is not changed. */
static void census_section(const char *buf, const char *want)
{
    static char names[200];
    unsigned used = 0, count = 0, part = 0;
    int in = 0;
    names[0] = 0;
    for (const char *p = buf; *p; ) {
        const char *e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        const char *a = p, *b = e;
        while (a < b && (*a == ' ' || *a == '\t')) ++a;
        while (b > a && (b[-1] == '\r' || b[-1] == ' ' || b[-1] == '\t')) --b;
        p = *e ? e + 1 : e;
        if (a == b || *a == '#') continue;
        if (*a == '*') {                     /* a section: "*KERNEL", "*main", "*ALL", "*TITLEID", "*!TITLEID" */
            const size_t len = (size_t)(b - a - 1);
            in = strlen(want) == len && !memcmp(a + 1, want, len);
            continue;
        }
        if (!in) continue;
        const char *s = b;                   /* the basename, without the extension */
        while (s > a && s[-1] != '/' && s[-1] != ':') --s;
        const char *x = b;
        for (const char *q = s; q < b; ++q) if (*q == '.') x = q;
        unsigned len = (unsigned)(x - s);
        if (len > 40) len = 40;
        if (used + len + 2 > 180) {          /* the line is full: out with it, carry on in a "(more)" line */
            dpl_logf("[sys] tai *%s %s:%s\n", want, part++ ? "(more)" : "(first part)", names);
            used = 0; names[0] = 0;
        }
        names[used++] = ' ';
        memcpy(names + used, s, len);
        used += len;
        names[used] = 0;
        ++count;
    }
    dpl_logf("[sys] tai *%s %u plugin%s%s:%s\n", want, count, count == 1 ? "" : "s", part ? " (last part)" : "",
             count ? names : " none");
}

/* QC0: once at boot, after env.txt. The taiHEN config the Vita booted with (taiHEN reads ux0:tai/config.txt when it
 * exists, else ur0:tai/config.txt; a kernel plugin change needs a reboot, so the file can be newer than what runs -
 * the uptime line tells a fresh reboot), plus the Vita's uptime and the title. A refused call is logged, never fatal. */
void dpl_log_syscensus(void)
{
    char title[16];
    memset(title, 0, sizeof title);
    const int tr = sceAppMgrAppParamGetString(0, 12, title, sizeof title);
    if (tr < 0) {
        title[0] = 0;
        dpl_logf("[fail] [sys] census: sceAppMgrAppParamGetString (title id) 0x%08X: this title's tai section is not listed\n",
                 (unsigned)tr);
    }
    const SceInt64 up = sceKernelGetSystemTimeWide();
    dpl_logf("[sys] the Vita's system clock: %u.%u s since it started (a launch right after a reboot reads low); title %s\n",
             up > 0 ? (unsigned)(up / 1000000) : 0u, up > 0 ? (unsigned)(up / 100000 % 10) : 0u, title[0] ? title : "?");
    static const char *const cfg[2] = { "ux0:tai/config.txt", "ur0:tai/config.txt" };
    static char buf[16384];
    int used = -1;
    for (int i = 0; i < 2; ++i) {
        SceIoStat st;
        memset(&st, 0, sizeof st);
        const int r = sceIoGetstat(cfg[i], &st);
        if (r < 0) { dpl_logf("[sys] tai config %s: absent (%08X)\n", cfg[i], (unsigned)r); continue; }
        const int first = used < 0;          /* the first one that exists is the one taiHEN reads, even if we cannot */
        if (first) used = i;
        const SceUID fd = sceIoOpen(cfg[i], SCE_O_RDONLY, 0);
        const int n = fd >= 0 ? sceIoRead(fd, buf, sizeof buf - 1) : (int)fd;
        if (fd >= 0) sceIoClose(fd);
        if (n < 0) {
            dpl_logf("[fail] [sys] census: reading %s (%s) 0x%08X\n", cfg[i], first ? "THE ONE TAIHEN USES" : "not used", (unsigned)n);
            continue;
        }
        buf[n] = 0;
        uint32_t h = 2166136261u;
        for (int k = 0; k < n; ++k) { h ^= (uint8_t)buf[k]; h *= 16777619u; }
        dpl_logf("[sys] tai config %s: %d B (stat %u B), fnv1a %08X, modified %04u-%02u-%02u %02u:%02u:%02u - %s%s\n",
                 cfg[i], n, (unsigned)st.st_size, (unsigned)h, st.st_mtime.year, st.st_mtime.month, st.st_mtime.day,
                 st.st_mtime.hour, st.st_mtime.minute, st.st_mtime.second, first ? "THE ONE TAIHEN USES" : "not used (ux0:tai wins)",
                 n == (int)sizeof buf - 1 ? " [TRUNC: the first 16 KB only]" : "");
        if (first) {
            census_section(buf, "KERNEL");
            census_section(buf, "main");
            census_section(buf, "ALL");
            if (title[0]) census_section(buf, title);
        }
    }
    if (used < 0) dpl_logf("[sys] tai config: none found\n");
}
