/* dpl_jobs.h - the jobs' runtime (r338, dpl_jobs.c): how a job is handed to another core and joined, the job threads'
 * priorities, and the page copies / compares the jobs' snapshots and merges make.
 *
 * Handoff: a one-way wake from one thread to another. The poster bumps a counter; the waiter spins on it for up to a
 * budget in microseconds before it sleeps on a semaphore, and the poster signals the semaphore only when the waiter
 * went to sleep. A join whose job ends within the spin is taken without the kernel's wake (the other core asleep in
 * sceKernelWaitSema costs tens of microseconds to wake), and a worker still spinning when the next part comes starts at
 * once. Budget 0 = sleep at once (the r337 behaviour: a semaphore each way). */
#ifndef DPL_JOBS_H
#define DPL_JOBS_H
#include <stdint.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

extern int dpl_job_spin_join;      /* us the game thread spins at a join before it sleeps (0 = sleeps at once) */
extern int dpl_job_spin_go;        /* us a worker spins for its next job before it sleeps */

typedef struct {
    volatile uint32_t posted;      /* the poster's count */
    uint32_t taken;                /* the waiter's (only the waiter touches it) */
    volatile uint32_t sleeping;    /* the waiter is (about to be) in sceKernelWaitSema */
    SceUID sema;                   /* counting: a stale count only makes one sleep loop once more */
    uint32_t at_once, spun, slept; /* how the waits ended: ready already, in the spin, after sleeping */
} dpl_ho_t;

static inline int dpl_ho_init(dpl_ho_t *h, const char *name)
{
    h->posted = 0; h->taken = 0; h->sleeping = 0; h->at_once = h->spun = h->slept = 0;
    h->sema = sceKernelCreateSema(name, 0, 0, 0x7FFFFFFF, NULL);
    return h->sema;
}
static inline int dpl_ho_ready(const dpl_ho_t *h)
{
    return (int32_t)(__atomic_load_n(&h->posted, __ATOMIC_SEQ_CST) - h->taken) > 0;
}
static inline void dpl_ho_post(dpl_ho_t *h)
{
    __atomic_add_fetch(&h->posted, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&h->sleeping, __ATOMIC_SEQ_CST)) sceKernelSignalSema(h->sema, 1);
}
/* r416 (port, 11-10): a wait error that does NOT mean the semaphore is gone is retried. The VM profiler's r353 freeze: a post
 * landing while the waiter was VM-suspended made sceKernelWaitSema return an error; a worker's go wait returned < 0 and
 * worker_main ended (DORMANT), and core 0's next join slept forever. A done wait that returned an error ended its join before
 * the job did, and every later join on that hand-off came one job early (no caller checks the result). Fatal = UNKNOWN_SEMA_ID
 * or WAIT_DELETE (the semaphore is really gone): returned as before. Others are counted by dpl_ho_wait_err (dpl_jobs.c), which
 * logs and sleeps 1 ms after every 1000 in a row, so a wait that keeps failing is a [fail] storm, not a spin. No error: the
 * code path is today's. */
#define DPL_HO_WAIT_FATAL(r) ((r) == (int)0x80028101 || (r) == (int)0x80028006)
void dpl_ho_wait_err(int r, unsigned streak);
/* < 0: the semaphore is gone (the thread ends) */
static inline int dpl_ho_wait(dpl_ho_t *h, int spin_us)
{
    if (dpl_ho_ready(h)) { ++h->at_once; ++h->taken; return 0; }
    if (spin_us > 0) {
        const uint64_t end = sceKernelGetProcessTimeWide() + (uint64_t)spin_us;
        for (;;) {
            for (int i = 0; i < 64; ++i) {               /* a clock read costs ~1 us: one every 64 looks */
                if (dpl_ho_ready(h)) { ++h->spun; ++h->taken; return 0; }
                __asm__ volatile("yield" ::: "memory");
            }
            if (sceKernelGetProcessTimeWide() >= end) break;
        }
    }
    unsigned streak = 0;                                  /* r416: wait errors in a row (retried) */
    for (;;) {
        __atomic_store_n(&h->sleeping, 1u, __ATOMIC_SEQ_CST);
        if (dpl_ho_ready(h)) break;                       /* posted after the spin, before the flag: no sleep */
        const int r = sceKernelWaitSema(h->sema, 1, NULL);
        if (r < 0) {
            if (DPL_HO_WAIT_FATAL(r)) { __atomic_store_n(&h->sleeping, 0u, __ATOMIC_SEQ_CST); return r; }
            dpl_ho_wait_err(r, ++streak);                 /* r416: count, back off every 1000; then look and wait again */
            continue;
        }
        if (dpl_ho_ready(h)) break;                       /* (a stale count: sleep again) */
    }
    __atomic_store_n(&h->sleeping, 0u, __ATOMIC_SEQ_CST);
    ++h->slept; ++h->taken;
    return 0;
}

/* the job threads' priorities: each thread registers once; the menu's rows apply an offset from the default priority */
enum { DPL_JOBP_WORKERS, DPL_JOBP_AI, DPL_JOBP_REGION, DPL_JOBP_GROUPS };
void dpl_jobs_thread(int group, SceUID thid, int base_offset);   /* base_offset: the priority it was made with, from 0x10000100 */
void dpl_jobs_report(double frames);                             /* the 5 s line: the handoffs' counts, the priorities */
void dpl_jobs_poll(void);                                        /* the game thread at a frame boundary: the bench, priority changes */
void dpl_jobs_count(const dpl_ho_t *h, int join);                /* fold a handoff's counts into the report (join = core 0 waited) */

/* 4096-byte page copy / compare (NEON when dpl_fast_pages and both 16-byte aligned; else the C library's) */
extern int dpl_fast_pages;
void *dpl_page_copy(void *dst, const void *src);
int dpl_page_cmp(const void *a, const void *b);                  /* memcmp's sign */

#endif
