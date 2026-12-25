/* dpl_jobs.c - the jobs' runtime (r338; dpl_jobs.h): the handoffs' spin budgets and counts, the job threads'
 * priorities, the NEON page copy / compare, and a one-time device bench (JOB BENCH) of all three.
 *
 * Why (r334 on the device): every job fork and join was a kernel semaphore each way, the job threads all ran at
 * 0x10000100 - 15 whatever core they share, and the jobs' 4096-byte compares went to newlib's memcmp (a word loop,
 * ~9 instructions a word). The menu rows here let the user A/B each: JOB JOIN SPIN, JOB WORKER SPIN, the three
 * priority rows and FAST PAGE COPIES. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <arm_neon.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include "dpl_jobs.h"

void xk_os_log(const char *fmt, ...);
#define JLOG(...) xk_os_log("[jobs] " __VA_ARGS__)

int dpl_job_spin_join = 0;                       /* exported switches (dpl_menu.c rows), r337 behaviour by default */
int dpl_job_spin_go = 0;
int dpl_fast_pages = 0;
int dpl_job_prio[DPL_JOBP_GROUPS] = { -15, -15, 0 };   /* offsets from 0x10000100: workers, the AI thread, the region */
int dpl_job_bench_run = 0;                       /* 1 = the bench once at the next dpl_jobs_poll */

/* ---- the page copy / compare ---- */
/* r352: the NEON copy only in the bench (device 10-29: 4.46 us hot / 22.25 cold against sceClibMemcpy's 3.00 /
 * 15.00), so FAST PAGE COPIES routes compares only; copies stay the C library's. */
static int g_neon_copy;
void *dpl_page_copy(void *dst, const void *src)
{
    if (!g_neon_copy || (((uintptr_t)dst | (uintptr_t)src) & 15u)) return memcpy(dst, src, 4096u);
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (unsigned i = 0; i < 4096u; i += 64u) {
        __builtin_prefetch(s + i + 256);
        const uint8x16_t a = vld1q_u8(s + i), b = vld1q_u8(s + i + 16), c = vld1q_u8(s + i + 32), e = vld1q_u8(s + i + 48);
        vst1q_u8(d + i, a); vst1q_u8(d + i + 16, b); vst1q_u8(d + i + 32, c); vst1q_u8(d + i + 48, e);
    }
    return dst;
}
int dpl_page_cmp(const void *pa, const void *pb)
{
    if (!dpl_fast_pages || (((uintptr_t)pa | (uintptr_t)pb) & 15u)) return memcmp(pa, pb, 4096u);
    const uint8_t *a = (const uint8_t *)pa, *b = (const uint8_t *)pb;
    for (unsigned i = 0; i < 4096u; i += 128u) {       /* 128 bytes a look: one reduction per 8 vector pairs */
        __builtin_prefetch(a + i + 256); __builtin_prefetch(b + i + 256);
        uint32x4_t x = vreinterpretq_u32_u8(veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
        for (unsigned k = 16; k < 128u; k += 16u)
            x = vorrq_u32(x, vreinterpretq_u32_u8(veorq_u8(vld1q_u8(a + i + k), vld1q_u8(b + i + k))));
        const uint32x2_t y = vorr_u32(vget_low_u32(x), vget_high_u32(x));
        if (vget_lane_u32(y, 0) | vget_lane_u32(y, 1)) return memcmp(a + i, b + i, 128u);   /* memcmp's sign there */
    }
    return 0;
}

/* ---- the job threads' priorities ---- */
#define MAX_JT 8
static struct { SceUID thid; int group, applied; } g_jt[MAX_JT];
static int g_njt;
void dpl_jobs_thread(int group, SceUID thid, int base_offset)
{
    if (thid < 0 || group < 0 || group >= DPL_JOBP_GROUPS) return;
    for (int i = 0; i < g_njt; ++i) if (g_jt[i].thid == thid) return;
    if (g_njt >= MAX_JT) return;
    g_jt[g_njt].thid = thid; g_jt[g_njt].group = group; g_jt[g_njt].applied = base_offset;
    ++g_njt;
}
static const char *const k_group[DPL_JOBP_GROUPS] = { "workers", "the AI thread", "the region" };
static void apply_prios(void)
{
    for (int i = 0; i < g_njt; ++i) {
        const int want = dpl_job_prio[g_jt[i].group];
        if (want == g_jt[i].applied) continue;
        const int r = sceKernelChangeThreadPriority(g_jt[i].thid, 0x10000100 + want);
        SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        const int got = sceKernelGetThreadInfo(g_jt[i].thid, &info) >= 0 ? info.currentPriority : -1;
        if (r < 0) JLOG("[fail] %s thread %08X: priority 0x10000100%+d refused (0x%08X); it stays at %d\n", k_group[g_jt[i].group],
                        (unsigned)g_jt[i].thid, want, (unsigned)r, got);
        else JLOG("%s thread %08X: priority 0x10000100%+d (now %d)\n", k_group[g_jt[i].group], (unsigned)g_jt[i].thid, want, got);
        g_jt[i].applied = want;                         /* (a refusal is not retried every frame) */
    }
}

/* ---- r416 (port, 11-10): hand-off wait errors retried (dpl_jobs.h dpl_ho_wait, vita/xk_os_vita_dpl.c fiber_park) ---- */
volatile uint32_t dpl_ho_wait_errors;            /* all retried wait errors (the 5 s jobs line prints the new ones) */
volatile int dpl_ho_wait_lasterr;
void dpl_ho_wait_err(int r, unsigned streak)
{
    __atomic_add_fetch(&dpl_ho_wait_errors, 1u, __ATOMIC_RELAXED);
    dpl_ho_wait_lasterr = r;
    if (streak % 1000u == 0) {                   /* the same wait keeps failing: a [fail] storm at 1 ms, never a hot spin */
        xk_os_log("[fail] [jobs] a hand-off wait failed %u times in a row (0x%08X, thread 0x%08X): retrying after 1 ms\n",
                  streak, (unsigned)r, (unsigned)sceKernelGetThreadId());
        sceKernelDelayThread(1000);
    }
}

/* ---- the handoffs' counts ---- */
#define MAX_HO 16
static struct { const dpl_ho_t *h; int join; uint32_t a, s, z; } g_ho[MAX_HO];
static int g_nho;
void dpl_jobs_count(const dpl_ho_t *h, int join)
{
    for (int i = 0; i < g_nho; ++i) if (g_ho[i].h == h) return;
    if (g_nho < MAX_HO) { g_ho[g_nho].h = h; g_ho[g_nho].join = join; ++g_nho; }
}
void dpl_jobs_report(double frames)
{
    if (frames <= 0) return;
    uint32_t n[2][3] = { { 0 } };
    for (int i = 0; i < g_nho; ++i) {
        const dpl_ho_t *h = g_ho[i].h;
        const uint32_t a = h->at_once, s = h->spun, z = h->slept;
        n[g_ho[i].join][0] += a - g_ho[i].a; n[g_ho[i].join][1] += s - g_ho[i].s; n[g_ho[i].join][2] += z - g_ho[i].z;
        g_ho[i].a = a; g_ho[i].s = s; g_ho[i].z = z;
    }
    xk_os_log("[render]   jobs: joins a frame %.1f (ready %.1f, in the spin %.1f, slept %.1f; spin %d us), worker starts %.1f "
              "(spinning %.1f, woken %.1f; spin %d us); priorities workers %+d AI %+d region %+d; fast pages %s\n",
              (n[1][0] + n[1][1] + n[1][2]) / frames, n[1][0] / frames, n[1][1] / frames, n[1][2] / frames, dpl_job_spin_join,
              (n[0][0] + n[0][1] + n[0][2]) / frames, (n[0][0] + n[0][1]) / frames, n[0][2] / frames, dpl_job_spin_go,
              dpl_job_prio[0], dpl_job_prio[1], dpl_job_prio[2], dpl_fast_pages ? "on" : "off");
    {   static uint32_t e0;                      /* r416: only when a hand-off wait errored and was retried */
        const uint32_t e = dpl_ho_wait_errors;
        if (e != e0) xk_os_log("[fail] [jobs] hand-off waits: %u errors retried in 5 s (last 0x%08X)\n", e - e0, (unsigned)dpl_ho_wait_lasterr);
        e0 = e; }
}

/* ---- the bench (JOB BENCH, once) ---- */
extern uint8_t *g_xram;                          /* the guest's memory (xk_mem.c): cold pages to read */
double dpl_par_bench(unsigned wi, unsigned n) __attribute__((weak));   /* dpl_par.c: us a start + join round trip */
unsigned dpl_par_bench_workers(void) __attribute__((weak));
static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }
static void bench(void)
{
    uint8_t *buf = (uint8_t *)memalign(64, 3 * 4096u);
    uint8_t *ring = (uint8_t *)memalign(64, 64 * 4096u);
    if (!buf || !ring) { JLOG("[fail] bench: no memory\n"); free(buf); free(ring); return; }
    const int was = dpl_fast_pages;
    /* 1. correctness: the NEON forms against the C library's on random pages and differences */
    unsigned bad = 0, seed = 12345u;
    dpl_fast_pages = 1; g_neon_copy = 1;
    for (unsigned t = 0; t < 4000u; ++t) {
        for (unsigned i = 0; i < 4096u; ++i) { seed = seed * 1103515245u + 12345u; buf[i] = (uint8_t)(seed >> 16); }
        dpl_page_copy(buf + 4096, buf);
        if (memcmp(buf, buf + 4096, 4096u)) ++bad;
        if (t & 1u) { seed = seed * 1103515245u + 12345u; buf[4096 + ((seed >> 8) & 4095u)] ^= (uint8_t)(1u + (seed >> 24) % 255u); }
        const int x = dpl_page_cmp(buf, buf + 4096), y = memcmp(buf, buf + 4096, 4096u);
        if ((x < 0) != (y < 0) || (x > 0) != (y > 0)) ++bad;
    }
    if (bad) JLOG("[fail] bench: the NEON page copy / compare disagreed with the C library %u times in 4000: FAST PAGE COPIES forced off\n", bad);
    else JLOG("bench: the NEON page copy / compare agree with the C library (4000 random pages)\n");
    /* 2. speed: hot (one page, in the L1) and cold (64 guest pages 256 KB apart: past the L1, mostly past the L2) */
    for (int mode = 0; mode < 2; ++mode) {
        dpl_fast_pages = mode; g_neon_copy = mode;
        uint64_t t0 = now_us();
        for (unsigned i = 0; i < 2000u; ++i) dpl_page_copy(buf + 4096, buf);
        const double copy_hot = (double)(now_us() - t0) / 2000.0;
        dpl_page_copy(buf + 8192, buf);
        t0 = now_us();
        for (unsigned i = 0; i < 2000u; ++i) if (dpl_page_cmp(buf + 8192, buf)) break;
        const double cmp_hot = (double)(now_us() - t0) / 2000.0;
        double copy_cold = 0, cmp_cold = 0;
        if (g_xram) {
            t0 = now_us();
            for (unsigned r = 0; r < 4u; ++r)
                for (unsigned i = 0; i < 64u; ++i) dpl_page_copy(ring + i * 4096u, g_xram + 0x01000000u + r * 0x1000u + i * 0x40000u);
            copy_cold = (double)(now_us() - t0) / 256.0;
            t0 = now_us();                               /* each ring page against a guest page it equals, read cold again */
            unsigned eq = 0;
            for (unsigned i = 0; i < 64u; ++i) eq += !dpl_page_cmp(ring + i * 4096u, g_xram + 0x01000000u + 3u * 0x1000u + i * 0x40000u);
            cmp_cold = (double)(now_us() - t0) / 64.0;
            if (eq != 64u) JLOG("bench: %u of 64 cold pages changed under the compare (the game wrote them)\n", 64u - eq);
        }
        JLOG("bench %s: page copy %.2f us hot / %.2f cold, page compare (equal) %.2f hot / %.2f cold\n",
             mode ? "NEON" : "C library (sceClibMemcpy / newlib memcmp)", copy_hot, copy_cold, cmp_hot, cmp_cold);
    }
    dpl_fast_pages = bad ? 0 : was; g_neon_copy = 0;
    free(buf); free(ring);
    /* 3. the workers' start + join round trip at each spin setting */
    if (dpl_par_bench && dpl_par_bench_workers) {
        const int sj = dpl_job_spin_join, sg = dpl_job_spin_go;
        static const int k_set[4][2] = { { 0, 0 }, { 200, 0 }, { 0, 100 }, { 200, 100 } };
        for (unsigned w = 0; w < dpl_par_bench_workers(); ++w) {
            char line[200]; int k = 0;
            for (int s = 0; s < 4; ++s) {
                dpl_job_spin_join = k_set[s][0]; dpl_job_spin_go = k_set[s][1];
                dpl_par_bench(w, 4u);                     /* (settle: the worker leaves its old wait) */
                const double us = dpl_par_bench(w, 200u);
                k += snprintf(line + k, sizeof line - k, " join %d / worker %d: %.1f us;", k_set[s][0], k_set[s][1], us);
            }
            JLOG("bench worker %u round trip (start + join, empty job):%s\n", w, line);
        }
        dpl_job_spin_join = sj; dpl_job_spin_go = sg;
    }
}

void dpl_jobs_poll(void)
{
    apply_prios();
    if (dpl_job_bench_run) { dpl_job_bench_run = 0; bench(); }
}
