/* dpl_crash.c - the port's kubridge data-abort handler and its hook chain (K5d; see dpl_crash.h). */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <kubridge.h>
#include <stdio.h>
#include <string.h>
#include "dpl_crash.h"

void dpl_logf(const char *fmt, ...);
extern volatile uint32_t xv_cur_fn;   /* xv_funchist.c: the guest function the thread was last in */
/* R449: xv_cur_fn is core 0's mark (the lifted HLE calls, xk_yield; also the tick thread's lifted calls when it runs; the
 * rows' marks are compiled out in release, xv_mark.h); the region's and the tick's AUX_CALL and the typed parts mark their
 * own lines (xv_mark_slot.h). This file never includes xv_mark.h: it reads the real global. */
#include "xv_mark_slot.h"

#define CRASH_FILE "ux0:data/DPLVita/crash.txt"
#define CRASH_KEEP "ux0:data/DPLVita/crash_%u.txt"

int dpl_crash_handler = 1;

enum { HOOKS_MAX = 8 };
static dpl_abort_hook g_hooks[HOOKS_MAX];
static const char *g_hook_names[HOOKS_MAX];
static volatile int g_nhooks;
static KuKernelExceptionHandler g_old;
static int g_registered;
static volatile int g_in_crash;
static char g_rec[512];                /* the crash record (static: the faulting thread's stack is short) */

int dpl_abort_add(dpl_abort_hook h, const char *name)
{
    if (!h || g_nhooks >= HOOKS_MAX) return -1;
    g_hooks[g_nhooks] = h; g_hook_names[g_nhooks] = name;
    __atomic_store_n(&g_nhooks, g_nhooks + 1, __ATOMIC_RELEASE);
    dpl_logf("[crash] abort hook %d: %s\n", g_nhooks - 1, name ? name : "?");
    return 0;
}

static void on_abort(KuKernelExceptionContext *c)
{
    const int n = __atomic_load_n(&g_nhooks, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; ++i)
        if (g_hooks[i]((void *)c, c->FAR, c->FSR)) return;          /* handled: resume at c->pc */
    if (__atomic_fetch_add(&g_in_crash, 1, __ATOMIC_ACQ_REL) == 0) {   /* the first crash only: no recursion */
        SceKernelThreadInfo ti; memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
        const SceUID tid = sceKernelGetThreadId();
        const int got = sceKernelGetThreadInfo(tid, &ti) >= 0;
        const int len = snprintf(g_rec, sizeof g_rec,
            "data abort: pc %08X lr %08X sp %08X | FAR %08X FSR %08X | thread %08X %s | guest fn %08X (core 0) | "
            "marks region %08X tick %08X part1 %08X part2 %08X part3 %08X part4 %08X part5+ %08X | "
            "r0 %08X r1 %08X r2 %08X r3 %08X r4 %08X r5 %08X r6 %08X r7 %08X r8 %08X r9 %08X r10 %08X r11 %08X r12 %08X\n",
            (unsigned)c->pc, (unsigned)c->lr, (unsigned)c->sp, (unsigned)c->FAR, (unsigned)c->FSR, (unsigned)tid,
            got ? ti.name : "?", (unsigned)xv_cur_fn,
            (unsigned)xv_mark_slot[1].fn, (unsigned)xv_mark_slot[2].fn, (unsigned)xv_mark_slot[3].fn, (unsigned)xv_mark_slot[4].fn,
            (unsigned)xv_mark_slot[5].fn, (unsigned)xv_mark_slot[6].fn, (unsigned)xv_mark_slot[7].fn,
            (unsigned)c->r0, (unsigned)c->r1, (unsigned)c->r2, (unsigned)c->r3,
            (unsigned)c->r4, (unsigned)c->r5, (unsigned)c->r6, (unsigned)c->r7, (unsigned)c->r8, (unsigned)c->r9,
            (unsigned)c->r10, (unsigned)c->r11, (unsigned)c->r12);
        /* straight to its own file: the log's lock may be held by the faulting thread */
        const SceUID fd = sceIoOpen(CRASH_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
        if (fd >= 0) { sceIoWrite(fd, g_rec, len > 0 ? (SceSize)len : 0); sceIoClose(fd); }
    }
    if (g_old) { g_old(c); return; }   /* the default path: the crash behaves as before */
    /* no previous handler: the record is written; release, and the instruction faults again into the system's crash dialog
     * (r383, unverified until one supervised crash. Membench v2.1b: ExitProcess in a handler was followed by a process
     * that never died, and a forced power-off) */
    kuKernelReleaseExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_DATA_ABORT);
}

int dpl_crash_init(void)
{
    if (g_registered) return 0;
    const int r = kuKernelRegisterExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_DATA_ABORT, on_abort, &g_old, NULL);
    g_registered = r >= 0;
    if (g_registered) dpl_logf("[crash] data-abort handler registered (kubridge; previous handler %p)\n", (void *)g_old);
    else dpl_logf("[fail] [crash] data-abort handler not registered: kuKernelRegisterExceptionHandler 0x%08X "
                  "(kubridge.skprx missing or too old?)\n", (unsigned)r);
    return r;
}

void dpl_crash_release(void)
{
    if (!g_registered) return;
    kuKernelReleaseExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_DATA_ABORT);
    g_registered = 0;
    dpl_logf("[crash] data-abort handler released\n");
}

void dpl_crash_report_last(void)
{
    const SceUID fd = sceIoOpen(CRASH_FILE, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    static char buf[1024];
    const int n = sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    if (n > 0) { buf[n] = 0; dpl_logf("[crash] last run: %s", buf); if (buf[n - 1] != '\n') dpl_logf("\n"); }
    char name[64]; SceIoStat st;       /* kept, not deleted: crash.txt -> crash_N.txt (the first free N) */
    for (unsigned k = 1; k < 1000; ++k) {
        snprintf(name, sizeof name, CRASH_KEEP, k);
        if (sceIoGetstat(name, &st) < 0) { sceIoRename(CRASH_FILE, name); break; }
    }
}

/* r380: the runtime's trap hook (xv_x86rt.c xv_trap; it still traps after this): the guest trap, usually a typed row's
 * pop check, in a small file the user can open in VitaShell when no PC listens to the log */
#include "xv_x86rt.h"
void xv_runtime_trap(xctx *c, uint32_t eip)
{
    char b[200];
    const int n = snprintf(b, sizeof b, "TRAP at %08X: eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
                           (unsigned)eip, (unsigned)c->r[0], (unsigned)c->r[1], (unsigned)c->r[2], (unsigned)c->r[3],
                           (unsigned)c->r[4], (unsigned)c->r[5], (unsigned)c->r[6], (unsigned)c->r[7]);
    const SceUID fd = sceIoOpen("ux0:data/DPLVita/last_trap.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, b, n > 0 ? (SceSize)n : 0); sceIoClose(fd); }
}
