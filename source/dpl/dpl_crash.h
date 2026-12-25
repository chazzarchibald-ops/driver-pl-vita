/* dpl_crash.h - the port's kubridge data-abort handler and its chain (K5d, 2026-10-30).
 *
 * One handler is registered for the process at boot (kubridge.skprx; linked against the weak stub, so the game
 * boots without the plugin or the export). On a data abort:
 *   1. every hook added with dpl_abort_add runs, in the order added; the first that returns 1 has handled the fault
 *      (a protected page it owns: K3 / K4 forks, K5a write watch, K6 dirty tracking) and the thread resumes at ctx pc;
 *   2. if none claims it: a crash record (host pc / lr / sp, FAR, FSR, thread, the guest function xv_cur_fn) is
 *      written to ux0:data/DPLVita/crash.txt, and the next boot copies it into the log ("[crash] last run: ...");
 *   3. then kubridge's previous (default) handler, so a crash still behaves as before (never swallowed).
 * A hook runs on the faulting thread's stack (kubridge leaves 0x560 bytes): no malloc, no lock the faulting thread
 * may hold, under 0x400 bytes of stack. ku_ctx is a KuKernelExceptionContext * (kubridge.h); a hook may change its
 * pc / registers before returning 1.
 */
#ifndef DPL_CRASH_H
#define DPL_CRASH_H
#include <stdint.h>

typedef int (*dpl_abort_hook)(void *ku_ctx, uint32_t far, uint32_t fsr);   /* 1 = handled (resume), 0 = not mine */
int dpl_abort_add(dpl_abort_hook h, const char *name);                     /* up to 8; 0 = added, < 0 = full */

extern int dpl_crash_handler;   /* menu CRASH HANDLER (KUBRIDGE), default 1: registered at boot */
int dpl_crash_init(void);       /* registers (again); returns kubridge's result */
void dpl_crash_release(void);
void dpl_crash_report_last(void);   /* boot: a crash.txt left by the last run goes into the log */

#endif
