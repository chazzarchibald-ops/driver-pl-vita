/* dpl_f4_hle.c - M4's F4 (STAGED in experiments/m4_pipeline/f4; see dpl_f4.h): F4a, the sky as a typed job beside the
 * occlusion manager. v2 (2026-10-27): the job's window timed (dpl_f4_sky_start_us / _run_us / _occ_us); no other change. */
#include <stdint.h>
#include <stdio.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_f4.h"

/* the port's asynchronous typed jobs (xita_retail/dpl/dpl_par.h, r309 / r311) */
typedef void (*dpl_par_typed_fn)(xctx *wc, void *ctx, unsigned part, unsigned parts);
int dpl_par_start_typed(unsigned wi, dpl_par_typed_fn fn, const xctx *c, void *ctx);
void dpl_par_typed_wait_on(unsigned wi);
void xv_hle_DplT001A3BB0Timed(xctx *restrict c);

int dpl_f4_sky = 0;
unsigned dpl_f4_sky_worker = 0;
uint32_t dpl_f4_sky_jobs, dpl_f4_sky_busy, dpl_f4_sky_fails, dpl_f4_sky_points;
uint64_t dpl_f4_sky_wait_us;
uint64_t dpl_f4_sky_start_us, dpl_f4_sky_run_us, dpl_f4_sky_occ_us;   /* v2: the job's window */
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
static inline uint64_t f4_now(void) { return sceKernelGetProcessTimeWide(); }
#elif defined(XH_HARNESS)
static inline uint64_t f4_now(void) { return __builtin_readcyclecounter(); }
#else
static inline uint64_t f4_now(void) { return 0; }
#endif

static int g_pending;                    /* a job started at the occlusion call, not joined yet */
static unsigned g_wi;
static uint32_t g_ecx, g_view;           /* the call the job made: ecx = [0x339AE4], the argument = the view */
static uint64_t g_t_fork, g_t_start, g_t_end;   /* v2: core 0 sets g_t_fork; the worker the other two (read after the join) */
void (*dpl_f4_log)(const char *line);   /* the port's logger (as dpl_m6_log); each kind of [fail] line once a run */
static void fail(const char *what)
{
    ++dpl_f4_sky_fails;
    static const char *told[4]; static unsigned ntold;
    for (unsigned i = 0; i < ntold; ++i) if (told[i] == what) return;
    if (ntold < 4u) told[ntold++] = what;
    char line[160];
    snprintf(line, sizeof line, "[fail] [f4] the sky job: %s", what);
    if (dpl_f4_log) dpl_f4_log(line);
}
/* on the worker: the call 0xB7A10 makes at 0xB7C7A, on the job's own context and stack */
static void sky_job(xctx *wc, void *ctx, unsigned part, unsigned parts)
{
    (void)ctx; (void)part; (void)parts;
    g_t_start = f4_now();
    xctx *const c = wc;
    DPL_LOCAL_BASES(c);
    c->r[1] = g_ecx;
    X_PUSH32(g_view);
    X_PUSH32(0x000B7C7Fu);
    xv_hle_DplT001A3BB0Timed(c);         /* (the gate runs the body here: par != 0) */
    g_t_end = f4_now();
}
/* the occlusion manager's call in 0x1C9C80's copy (0x1C9CDE: timed_copy.py --vcall 1C9CDE=dpl_vc_f4_occ): the job first,
 * then the call. esp is at its return address 0x1C9CE1, the view (esi) is its argument. */
void dpl_vc_f4_occ(xctx *c, uint32_t target)
{
    ++dpl_f4_sky_points;
    int forked = 0;
    if (dpl_f4_sky && !g_pending && !c->par) {
        DPL_LOCAL_BASES(c);
        g_ecx = X_M32(0x00339AE4u);
        g_view = c->r[6];                /* esi: the view (0x1C9D50's ecx, 0xB7A10's argument) */
        g_wi = dpl_f4_sky_worker;
        g_t_start = g_t_end = 0;
        g_t_fork = f4_now();
        if (dpl_par_start_typed(g_wi, sky_job, c, NULL)) g_pending = forked = 1;
        else ++dpl_f4_sky_busy;
    }
    const uint64_t t0 = forked ? f4_now() : 0;
    xv_call(c, target);
    if (forked) dpl_f4_sky_occ_us += f4_now() - t0;
}
static void join(void)
{
    const uint64_t t0 = f4_now();
    dpl_par_typed_wait_on(g_wi);
    dpl_f4_sky_wait_us += f4_now() - t0;
    if (g_t_start && g_t_end >= g_t_start) {   /* the worker's stamps, visible after the wait */
        dpl_f4_sky_start_us += g_t_start - g_t_fork;
        dpl_f4_sky_run_us += g_t_end - g_t_start;
    }
    g_pending = 0;
}
/* the sky row's entry gate (DPL_F4_SKYRUN): called with esp at the return address */
int dpl_f4_sky_gate(xctx *c)
{
    if (!g_pending || c->par) return 1;  /* no job, or the job's own call */
    DPL_LOCAL_BASES(c);
    const int same = DPL_SM32(c->r[4]) == 0x000B7C7Fu && c->r[1] == g_ecx && DPL_SM32(c->r[4] + 4u) == g_view;
    join();
    if (!same) { fail("called from elsewhere or with another view / ecx: made again here"); return 1; }
    ++dpl_f4_sky_jobs;
    return 0;
}
/* post point 222: after 0x1C9D50's call of 0xB7A10 - a job still pending means the sky's call never came */
void dpl_f4_sky_drain(xctx *c)
{
    (void)c;
    if (!g_pending) return;
    join();
    fail("0xB7A10 returned without calling the sky");
}
