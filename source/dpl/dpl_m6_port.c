/* dpl_m6_port.c - the port's piece of M6 "ground ahead" (r309; decomp src/dpl_m6_ground.h, experiments/m6_dswp):
 * stage 1 of the world step's ground-phase queries as ONE asynchronous typed job on dpl_par's worker dpl_m6_worker
 * (v3, 2026-10-27: 1 = W1 / core 1 by default, 0 = W0 / core 3, 2 = W2 / core 2 in the inline layout) -
 * dpl_m6_ground 1 - or at once on the game thread's own part context (2: a device check without a second core).
 * dpl_m6_start returns 1 when the job started (or ran), 0 when the worker was busy; dpl_m6_join waits for the job it
 * started, on the worker it used; dpl_m6_log is the port's log. The hooks are set before main. */
#include <stdint.h>
#include "xv_x86rt.h"
#include "dpl_par.h"

void xk_os_log(const char *fmt, ...);
extern int dpl_m6_ground;
extern unsigned dpl_m6_worker;
void dpl_m6_stage1(xctx *wc);
extern int (*dpl_m6_start)(const xctx *c);
extern void (*dpl_m6_join)(void);
extern void (*dpl_m6_log)(const char *line);

static unsigned m6_wi = 1u;                       /* the worker the last started job runs on */
static void m6_job(struct xctx *wc, void *ctx, unsigned part, unsigned parts)
{
    (void)ctx; (void)part; (void)parts;
    dpl_m6_stage1((xctx *)wc);
}
static int m6_start(const xctx *c)
{
    if (dpl_m6_ground == 2) { dpl_par_run_typed(m6_job, (const struct xctx *)c, 0, 1); return 1; }   /* inline, part 0 */
    const unsigned wi = dpl_m6_worker <= 2u ? dpl_m6_worker : 1u;
    if (!dpl_par_start_typed(wi, m6_job, (const struct xctx *)c, 0)) return 0;   /* busy: nothing run */
    m6_wi = wi;
    return 1;
}
static void m6_join(void) { if (dpl_m6_ground != 2) dpl_par_typed_wait_on(m6_wi); }   /* (its own worker's job only) */
static void m6_log(const char *line) { xk_os_log("%s\n", line); }   /* its lines come without the newline */

__attribute__((constructor)) static void m6_hooks(void)
{
    dpl_m6_start = m6_start;
    dpl_m6_join = m6_join;
    dpl_m6_log = m6_log;
}
