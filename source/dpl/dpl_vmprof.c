/* dpl_vmprof.c - a sampling profiler of the real ARM program counter of every port thread (r289), on CapUnlocker's
 * "VM" thread functions: a sampler thread on core 3 suspends each target thread (sceKernelSuspendThreadForVM), reads
 * its registers (_sceKernelGetThreadContextForVM: pc = reg[15], lr = reg[14]) and resumes it, DPL_VMPROF_HZ times a
 * second (default 1000; r415: 250). It needs no instrumented build: the samples land on the exact native C, the lifted
 * f_*, the HLE / GXM layer or the kernel stub where each thread is.
 *
 * Only threads made with the VM attribute (0x04000000, dpl_vmprof_attr(); CapUnlocker lets a game use it) can be
 * sampled: dpl_cores_create, the guest thread (vita/dpl_main.c), the guest fibers (vita/xk_os_vita_dpl.c) and dpl_par's
 * workers ask for it; a creation refused with it is retried plainly, with one [fail] line.
 *
 * What the device did so far:
 *  - r290: every thread suspended, every context read refused with 0x80022005 (INVALID_MEMORY_ACCESS);
 *  - r291: the probe suspended dpl_log (in a kernel wait: status 8, wait type 0x20) and never came back. On r292
 *    every read shape returned on a waiting thread of the probe's own, so the hang came from dpl_log itself or from
 *    the probe's write into a sceKernelAllocMemBlockForVM block (r292 never touches one; neither is sampled);
 *  - r292: works - SceLibKernel's sceKernelGetThreadContextForVM with cpu.size exactly 88 (0-84: 0x8002000B,
 *    92 up: 0x8002710B); the syscall itself returns 0x8002710B.
 * r292: the probe tries its calls on two threads of its own, one spinning in user mode (core 1, lowest priority)
 * and one waiting on a semaphore, and logs every call's result as it returns (nothing it suspends holds a lock the
 * log needs); it runs on a thread of its own, which the sampler abandons 3 s after a call stops returning, and a
 * watchdog thread resumes any thread left suspended by a call that has not returned in 1 s (250 ms while
 * sampling), so a blocking call cannot freeze the game. The probe picks the first way of reading (the syscall or
 * SceLibKernel's wrapper; stack or static buffers, a sceKernelAllocMemBlockForVM block only when nothing else works;
 * cpu + vfp or cpu only) that gives the spinning thread's registers with its pc inside its loop; when reading the
 * waiting thread blocked or failed, sampling reads only threads the kernel reports running or ready (the others
 * are samples with pc 0 and lr 1: "(waiting)"). A failed read is a sample with pc 0 and the error in lr
 * (tools/vmprof.py: "(no context ...)"). dpl_log is not sampled.
 *
 * Control: the menu row VM PROFILER (ON starts, OFF stops and writes), or the file ux0:data/DPLVita/vmprof_ctl.txt
 * ("1" / "0", read once a second while the sampler thread runs). The samples (slot, pc, lr) go to
 * ux0:data/DPLVita/vmprof.bin when stopped or when the buffer is full (~4 MB, ~70 s at 1 kHz x 5 threads);
 * tools/vmprof.py maps them to functions with the build's ELF.
 *
 * r415 (port): r353 froze ~6 s into sampling. The sampler suspended every target whatever its state; it suspended
 * dpl_par2 while it slept in sceKernelWaitSema (dpl_ho_wait), and the likely cause (inferred from the logs; the
 * probe's wake test answers it on the device) is that the game's post came during the suspension and the wait
 * returned an error: worker_main took that for "the semaphore is gone" and returned (dpl_par2 DORMANT: 0x80028027),
 * and core 0's next join on it slept forever. The other drops (0x80028021: guest fiber, dpl_movie_audio, an old
 * dpl_wma) were deleted threads, harmless (r331 had them too). Since r415:
 *  - a thread in a kernel wait, or neither running nor ready, is never suspended: its state is read before the
 *    suspend and again while suspended, and one that went into a wait in between is resumed at once, unread;
 *  - a guest fiber is sampled only while it holds the baton (xk_os_fiber_current), the guest thread only while the
 *    main fiber does: the others are parked in fiber_park's sceKernelWaitSema, which ignores a failed wait;
 *  - the job workers (dpl_par, dpl_par2, dpl_par3, dpl_m7_ai) are not sampled until dpl_ho_wait survives a failed
 *    wait (R423: R416's retry, dpl_ho_wait_err - r415 named a dpl_ho_robust never added) AND the control file says
 *    "workers"; dpl_asyncrd (an I/O thread) is never sampled;
 *  - every id is checked (kernel name, entry, stack, process, the VM attribute) when it is registered, when sampling
 *    starts and once a second: deleted, ended or reused ids are dropped (one info line at the start), and a dead slot
 *    is taken by the next thread of its name (dpl_wma is made again for every track);
 *  - one suspension at a time, owned by a token: the sampler or the watchdog (core 1, priority 64) resumes it, never
 *    neither; the hold is the second state read, the register read and a copy of the stack (the scan of the copy and
 *    the guest frames run after the resume); a pc outside the eboot is let go before any copy;
 *  - the sampler logs nothing while it holds a thread (VLOG refuses and counts; a refused line stops the sampling);
 *  - sampling stops and writes vmprof.bin by itself: after DPL_VMPROF_SECS (default 20), and - with the session's
 *    sampling left off - when a sampled thread that was alive ends, on a watchdog resume, a leaked suspension, a failed
 *    resume, repeated holds over 2 ms, a refused log line, or when the game's guest threads have not run for 3 s;
 *  - the probe tests a wake that comes while a waiting thread is suspended (probe wake: semaphore, event flag,
 *    LwMutex) on threads of its own, and sampling starts only after that ran; its FPSCR thread now gets to run.
 * R423 (port, 11-11: the two reviews of r415's copy):
 *  - off (env.txt DPL_VMPROF unset or 0) one boot line says so and nothing else runs: every entry point returns at
 *    vm_enabled() - no thread, suspend, hook, allocation or VM thread attribute (dpl_vmprof_attr() answers 0);
 *  - the pre-suspend gap is shorter (the token and the clock are taken before the state read), and what a thread can
 *    meet in it decides what is sampled: the guest fibers, the guest thread and the job workers only with R416's
 *    retried hand-off waits (dpl_ho_wait_err linked) and only when the probe's semaphore woken while suspended did not
 *    return a code R416 takes for a deleted semaphore; a wake lost while suspended, a semaphore wait woken while
 *    suspended that fails with its count spent (the plain threads' raw semaphore loops - dpl_region, dpl_tick,
 *    dpl_shaders - and fiber_park wait again with no counter to look at, for a wake already given: only dpl_ho_wait
 *    looks at its posted / taken counter first), or one that breaks a mutex, LwMutex or event flag wait (the port's
 *    log / audio / vgl locks and the heap do not retry those), means no sampling this session (the probe also tests
 *    a kernel mutex now);
 *  - no sampling with DRAW PASSES on the game thread (r296), with MIXER CORE 3 (the mixer would preempt the holds), or
 *    after the probe saw a suspend / resume change FPSCR;
 *  - the stack copy, the guest esp / ebp and the guest frames are taken while the thread is held, whatever its pc;
 *  - the reads use the probe's buffers; the watchdog counts a later token's returned suspend as this one's; a probe
 *    suspension is undone even when the probe was abandoned; only a suspension of ours is resumed; every pass sleeps
 *    (half a period, 500 us at the least); the exit handler stops new suspends first; a stall stops the run, not the
 *    session; "workers" counts only as a word of its own in the control file.
 * The file format is unchanged (version 3, tools/vmprof.py reads it): kind 2 gains the values 3 (let go: the thread
 * was not plainly suspended after the suspend) and 4 (a registered spin word was held), which tools/vmprof.py shows as
 * "(no context 0x00000003)" / "(... 0x00000004)"; header words 11-15 (zero before) carry the stop reason, the
 * watchdog's resumes, the longest hold in us, the holds let go and the refused log lines.
 * R449 (port, 11-17: the R444 vm2 freeze, vita/runs/home_1117/analysis_vm F_freeze.txt + C_check.txt): dpl_render,
 * xgl_gputime and dpl_padinj are never suspended. Every "[fail] sceGxmDisplayQueueAddEntry 0x805B0017" (GXM DRIVER) freeze
 * - r296 twice, 10-23 18:25, R444 vm2 at 222 s of sampling; none in 35.9 h of play with the sampler off - came while the
 * sampler suspended dpl_render, which a suspend can catch inside SceGxm / the GPU driver (the pc is known only after it).
 * xgl_gputime waits inside GXM (sceGxmNotificationWait); dpl_padinj reads and deletes pad_inject.txt (card I/O, as
 * dpl_asyncrd). They stay registered - their state is read, as before, so dpl_render's end still stops a run - in the
 * classes CLS_GPU (dpl_render, xgl_gputime) and CLS_IO (dpl_asyncrd, dpl_padinj), by the registered or the kernel name:
 * guarded() answers 1 for both whatever the control file says, sample_one refuses them again before its token, and a
 * suspension found on one is never taken for ours (leak_found). The probe and the watchdog never pick a target (the probe
 * suspends only its own threads, the watchdog only resumes the token's thread). The lines say why: one at the registration,
 * "never sampled: NAME (GPU driver)" at a run's start, "(not sampled: GPU driver)" / "(not sampled: I/O)" in the write
 * summary. Cost: no VM samples of the render thread (the RENDER THREAD PROFILER and GPU TIME give its split).
 * R466 (port, 12-15: the coordinator's safety check before the first device run of this sampler, ADD96 BA27 / BA30): dpl_shaders
 * joins CLS_GPU - its compile job (xgl_prog.c xgl_shader_compile_cache) holds g_shark_lock and calls
 * sceGxmShaderPatcherRegisterProgram, so a suspend could catch it inside SceGxm as R444 caught dpl_render; dpl_padio joins
 * CLS_IO - it writes PAD RECORD's lines to the card (vita/xk_os_vita_dpl.c), as dpl_padinj reads pad_inject.txt.
 * Cost: no VM samples of the shader compiles or the pad recording's writes. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/fcntl.h>

void xk_os_log(const char *fmt, ...);
void dpl_log_flush(void);
/* r415 (port): VLOG refuses (and counts) a line from the sampler thread while it holds a thread suspended - that
 * thread may hold the log's lock. A refused line stops the sampling: it would mean a path here logs inside a hold. */
static int vlog_ok(void);
#define VLOG(...) do { if (vlog_ok()) xk_os_log("[vmprof] " __VA_ARGS__); } while (0)

/* the VM functions (SceThreadmgr; vita-headers' db has the NIDs, the structures as Vita3K's kernel types) */
typedef struct { SceSize size; SceUInt32 cpsr; SceUInt32 reg[16]; SceUInt32 tpidrurw, teehbr, sb, st; } vm_cpu_regs_t;
typedef struct { SceSize size; SceUInt32 fpscr; float reg[64]; } vm_vfp_regs_t;
int sceKernelSuspendThreadForVM(SceUID thid);
int sceKernelResumeThreadForVM(SceUID thid);
int _sceKernelGetThreadContextForVM(SceUID thid, vm_cpu_regs_t *cpu, vm_vfp_regs_t *vfp);   /* SceThreadmgr's syscall */
int sceKernelGetThreadContextForVM(SceUID thid, vm_cpu_regs_t *cpu, vm_vfp_regs_t *vfp);    /* SceLibKernel's wrapper */
typedef int (*ctx_fn_t)(SceUID, vm_cpu_regs_t *, vm_vfp_regs_t *);

#define VM_ATTR 0x04000000
#define MAX_TARGETS 48                       /* r415 (port): 24 -> 48 (the names table's size is in the header) */
#define BUF_BYTES (4u << 20)
#define DROP_AFTER 2000u                     /* failed reads in a row before a thread is dropped */
#define CORE1 0x20000                        /* SCE_KERNEL_CPU_MASK_USER_1 */
#define CORE3 0x80000                        /* SCE_KERNEL_CPU_MASK_USER_3 */
/* r415 (port): the SceThreadmgr codes (psp2/kernel/error.h) and thread states (psp2common/kernel/threadmgr.h) */
#define E_WAIT_TIMEOUT     ((int)0x80028005)
#define E_UNKNOWN_THREAD   ((int)0x80028021) /* the id names no thread (deleted) */
#define E_DORMANT          ((int)0x80028027) /* the thread's entry returned; not deleted */
#define E_THREAD_SUSPENDED ((int)0x8002802D)
#define E_NOT_SUSPENDED    ((int)0x8002802E) /* a resume with nothing to undo */
#define E_WATCHDOG         ((int)0x8002FFFF) /* ours: the watchdog resumed the thread */
#define TS_RUNNABLE  0x003u                  /* RUNNING, READY */
#define TS_WAITING   0x008u
#define TS_ENDED     0x070u                  /* DORMANT, DELETED, DEAD */
#define TS_STAGNANT  0x080u
#define TS_SUSPENDED 0x100u

/* r293: the samples are a stream of words (file version 3), one record a sample:
 *   w0 = slot | n << 8 | kind << 16
 *   kind 0 (a read): pc, lr, then n candidate return addresses - the odd words on the thread's stack from sp up
 *          (SCAN_BYTES, at most MAX_CANDS) that point into the eboot's code; tools/vmprof.py keeps the ones that
 *          follow a BL / BLX to the frame below them, which gives the call chain (inclusive time)
 *   kind 1: the same as the slot's previous record (a thread still waiting at the same pc and sp)
 *   kind 2: one word: 1 = in a wait (not read), else the read's error
 *          r415 (port): 1 also = a guest fiber without the baton, or a thread that went into a wait between the state
 *          read and the suspend (resumed unread); 3 = let go after the suspend (not plainly suspended: in the kernel,
 *          ended, or the watchdog's); 4 = a registered spin word was held (dpl_vmprof_spinword); 0x8002FFFF = the
 *          watchdog resumed it. No kind 1 follows a kind 2 record.
 *   kind 3 (r294, slot 0xFF, n = 3): a mark - ms since the start, the mark (0 = the time, once a second; 1 = the
 *          DRAW PASSES mode, dpl_offload_mode(), at the start and on every change), its value; tools/vmprof.py's
 *          --mode= / --from= / --to= keep the samples taken under one mode or in a time window */
#define SCAN_BYTES 4096u
#define MAX_CANDS 24u
/*   kind 4 (r295, after a kind 0 record of the same slot): n guest return addresses, innermost first - the
 *          saved-ebp chain on the thread's guest stack (DPL keeps frame pointers), from the guest context the thread
 *          runs (a guest fiber's xk_thread context, the region thread's dpl_rt_ctx). Guest memory is read through
 *          the page table, which maps every page (unmapped ones to the trash page): a stale ebp can give a wrong
 *          frame, never a fault. R423 (port): walked while the thread is held, as before r415 (r415 walked it after the
 *          resume, from a running stack). */
#define MAX_GFRAMES 32u
struct xctx;
typedef struct xk_fiber xk_fiber;
extern uint8_t *g_xram;
extern uint32_t *g_xpt;
unsigned xk_thread_ctxs(const struct xctx **ctx, xk_fiber **fiber, unsigned max) __attribute__((weak));
int xk_os_fiber_thid(const xk_fiber *f) __attribute__((weak));
xk_fiber *xk_os_fiber_current(void) __attribute__((weak));   /* r415 (port): the fiber holding the baton */
xk_fiber *xk_os_fiber_main(void) __attribute__((weak));
extern struct xctx *dpl_rt_ctx __attribute__((weak));
/* R423 (port): R416's retried hand-off waits. dpl_jobs.h's dpl_ho_wait and vita/xk_os_vita_dpl.c's fiber_park retry a
 * failed wait unless its code means the semaphore is gone (DPL_HO_WAIT_FATAL: 0x80028101 UNKNOWN_SEMA_ID, 0x80028006
 * WAIT_DELETE), counting it through dpl_jobs.c's dpl_ho_wait_err: linked = a build with the retry (r415's dpl_ho_robust
 * was never added). Without it the guest fibers, the guest thread and the job workers are never sampled. */
void dpl_ho_wait_err(int r, unsigned streak) __attribute__((weak));
extern volatile uint32_t dpl_ho_wait_errors __attribute__((weak));     /* the retried wait errors (the stop line) */
#define HO_FATAL(r) ((r) == (int)0x80028101 || (r) == (int)0x80028006)  /* = dpl_jobs.h's DPL_HO_WAIT_FATAL */

/* r415 (port): a slot's state (only the registering thread moves FREE / DEAD -> CLAIM -> LIVE; only the sampler moves
 * LIVE -> DEAD), its class, why it was dropped (R449 (port, 11-17): CLS_GPU, never sampled - see the header) */
enum { ST_FREE, ST_CLAIM, ST_LIVE, ST_DEAD };
enum { CLS_PLAIN, CLS_FIBER, CLS_MAIN, CLS_HANDOFF, CLS_IO, CLS_GPU };
enum { WHY_NONE, WHY_GONE, WHY_ENDED, WHY_FOREIGN, WHY_REUSED, WHY_SUSPEND, WHY_READS };
static const char *const k_why[] = { "", "deleted", "ended", "another process's", "its id reused", "not suspendable", "unreadable" };
static struct target {
    char name[24]; SceUID thid; volatile int st; uint32_t samples, fails, fails_row, last_err;
    uintptr_t stack_lo, stack_hi; uint32_t last_pc, last_sp;
    const uint32_t *gctx; int gctx_rt; int skip;     /* gctx: r[8] = eax ecx edx ebx esp ebp esi edi;
                                                      * skip: left out (the control file's skip=) */
    char kname[32]; SceKernelThreadEntry entry;      /* r415 (port): the kernel's name and entry, checked again */
    uint8_t cls, why, critical, transient;           /* critical: its end stops the sampling; transient: made again */
    int seen_alive;                                  /* alive while this run sampled */
    int started;                                     /* seen past DORMANT once (registered before its start) */
    uint32_t letgo, max_hold;                        /* holds let go; the longest hold (us) */
} g_t[MAX_TARGETS];
static volatile unsigned g_nt;               /* slots in use (a high-water mark) */
static uint32_t *g_buf;                      /* the record stream */
static unsigned g_cap, g_wn, g_n;            /* words held, words used, samples */
static unsigned g_buf_mb;
static uintptr_t g_text_lo, g_text_hi;       /* the eboot's code, for the candidates */
static uint64_t g_run_t0, g_run_us;          /* the sampling's start and length */
extern void _init(void), _fini(void);
static volatile int g_run, g_want;           /* sampling now; what the menu / control file asks for */
static SceUID g_thread = -1;
static int g_attr_ok = 1;                    /* the VM attribute accepted (CapUnlocker) */
int dpl_vmprof_on = 0;                       /* exported switch (the menu's VM PROFILER, unsaved): 1 sampling */
static int g_hz = 250, g_secs = 20;          /* r415 (port): DPL_VMPROF_HZ (default 250, was 1000), DPL_VMPROF_SECS */
static SceUID g_pid;                         /* r415 (port): our process, as sceKernelGetThreadInfo reports it */
static uint32_t g_letgo_total, g_max_hold, g_slow;   /* r415 (port): this run's holds let go, longest hold (us), holds over 2 ms */
static uint32_t g_fires0, g_refused0;        /* r415 (port): the watchdog's resumes and the refused lines at the run's start */

/* the way of reading a context the probe chose */
enum { BUF_STACK, BUF_STATIC, BUF_VMBLK, BUF_KINDS };
static const char *const k_buf_name[BUF_KINDS] = { "stack", "static", "vmblock" };
static ctx_fn_t g_fn;                        /* NULL: not probed / nothing works */
static int g_bufkind, g_with_vfp;
static int g_probed, g_disabled;             /* the probe ran; sampling off for this session (a call blocked) */
static char g_disabled_why[160] = "see the probe's lines";
static int g_st_tell;                        /* the status tells a waiting thread apart after a suspend */
static vm_cpu_regs_t g_cpu_static __attribute__((aligned(64)));
static vm_vfp_regs_t g_vfp_static __attribute__((aligned(64)));
static vm_cpu_regs_t *g_cpu_vm;              /* in the sceKernelAllocMemBlockForVM block, when one was used */
static vm_vfp_regs_t *g_vfp_vm;

/* r415 (port): one suspension at a time, owned by a token (0: nothing suspended). The suspender (the probe, or the
 * sampler) takes a token before its suspend and gives it back with a compare-and-swap before it resumes; the watchdog
 * resumes only a suspension whose token it won the same way, so exactly one of them resumes each suspension and a
 * stale watchdog can never touch a later one (r292's g_w_target / g_w_fired could skip a resume). g_tok_done: the
 * token whose suspend call has returned (the watchdog resumes once more after that: its earlier resumes may have come
 * before the suspend took hold). */
static volatile uint32_t g_tok, g_tok_done, g_tok_t0;
static uint32_t g_tok_seq;
static volatile SceUID g_tok_thid = -1;
static volatile int g_samp_holds;            /* the sampler thread holds a suspension (VLOG refuses) */
static volatile uint32_t g_log_refused;
static volatile int g_exiting;               /* R423 (port): the exit handler ran - no new suspend (see vmprof_atexit) */
/* the watchdog's view: a beat that moves with every probe call, and what it did (the sampler logs it) */
static volatile unsigned g_w_beat;
static const char *volatile g_w_desc = "";
static volatile uint32_t g_w_limit_us = 1000000;
static volatile int g_w_fired;               /* the watchdog resumed a thread (the call it waited on blocked) */
static volatile uint32_t g_wd_fires, g_wd_ms;
static volatile SceUID g_wd_thid;
static volatile int g_wd_r, g_wd_gaveup;
static const char *volatile g_wd_desc = "";
static inline uint32_t now32(void) { return (uint32_t)sceKernelGetProcessTimeWide(); }
#define W_CALL(desc) do { g_w_desc = (desc); ++g_w_beat; __atomic_store_n(&g_tok_t0, now32(), __ATOMIC_RELEASE); } while (0)

static int vlog_ok(void)
{
    if (!g_samp_holds || sceKernelGetThreadId() != g_thread) return 1;
    ++g_log_refused;
    return 0;
}
static uint32_t susp_begin(SceUID t, uint32_t *t0)
{
    const uint32_t now = now32();
    const uint32_t tok = (++g_tok_seq & 0x7FFFFFFFu) | 0x80000000u;
    g_tok_thid = t;
    __atomic_store_n(&g_tok_t0, now, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tok, tok, __ATOMIC_SEQ_CST);   /* R423: SEQ_CST - against vmprof_atexit's g_exiting / g_tok pair */
    if (t0) *t0 = now;
    return tok;
}
/* R423 (port, review 0): has tok's suspend call returned? A later token's mark counts too: after a failed suspend whose
 * token the watchdog had taken, the next target's token overwrote the mark and r415's watchdog resumed for 3 s */
static int tok_returned(uint32_t tok)
{
    const uint32_t d = __atomic_load_n(&g_tok_done, __ATOMIC_ACQUIRE);
    return d && (int32_t)((d - tok) << 1) >= 0;      /* tokens carry bit 31: the shift compares the 31-bit sequences */
}
/* gives the token back and resumes the thread when it was suspended; 1 when the token was still ours (else the watchdog
 * resumed it: one more resume covers a watchdog resume that came before the suspend took hold - 0x8002802E then) */
static int susp_end(uint32_t tok, SceUID t, int suspended, int *rr_out)
{
    uint32_t want = tok;
    const int mine = __atomic_compare_exchange_n(&g_tok, &want, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    int rr = 0;
    if (suspended) {
        if (mine) {
            for (int k = 0; k < 3; ++k) {
                rr = sceKernelResumeThreadForVM(t);
                if (rr >= 0 || rr == E_NOT_SUSPENDED) break;
            }
        } else rr = sceKernelResumeThreadForVM(t);
    }
    if (rr_out) *rr_out = rr;
    return mine;
}
static void release_stray(void)              /* a token left held (never expected outside a hold): resume its thread */
{
    uint32_t tok = __atomic_load_n(&g_tok, __ATOMIC_ACQUIRE);
    if (tok && __atomic_compare_exchange_n(&g_tok, &tok, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        sceKernelResumeThreadForVM(g_tok_thid);
}
static int status_of(SceUID t, SceKernelThreadInfo *ti)
{
    memset(ti, 0, sizeof *ti); ti->size = sizeof *ti;
    return sceKernelGetThreadInfo(t, ti);
}
/* r415 (port): has the thread ended? A thread is registered before it is started (dpl_cores_create): DORMANT with no
 * run clocks, never seen started, is "not started yet", not ended */
static int has_ended(const SceKernelThreadInfo *ti, int started)
{
    if (!(ti->status & TS_ENDED)) return 0;
    return (ti->status & TS_ENDED) != 0x10u || ti->runClocks != 0 || started;
}

/* the attribute a thread needs to be sampled; dpl_vmprof_attr_failed() when a creation with it was refused */
/* r304: OFF unless env.txt has DPL_VMPROF=1. On 2026-10-23 the Vita twice ended in a state where the game's app
 * folder could not be written, restarts hung and no app would start, both times after a session with profiler runs;
 * until that is understood no thread gets the VM attribute and the sampler is never made in normal play. Before
 * env.txt is read (the first threads) it answers 0 without deciding. */
static int g_vm_enabled = -1;
static int vm_enabled(void)
{
    extern int g_dpl_env_loaded;
    int v = __atomic_load_n(&g_vm_enabled, __ATOMIC_ACQUIRE);
    if (v < 0) {
        const char *e = getenv("DPL_VMPROF");
        if (!e && !g_dpl_env_loaded) return 0;
        int want = -1;
        v = e && atoi(e) != 0;
        /* R423 (port): decided once (two threads asking at once: one line), and the boot log says either way */
        if (__atomic_compare_exchange_n(&g_vm_enabled, &want, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (v) VLOG("enabled by DPL_VMPROF=1: threads made from now on get the VM attribute\n");
            else VLOG("off (env.txt DPL_VMPROF%s%s): no sampler thread, no suspends, no hooks, no VM thread attribute\n", e ? "=" : " unset", e ? e : "");
        } else v = want;
    }
    return v;
}
int dpl_vmprof_attr(void) { return g_attr_ok && vm_enabled() ? VM_ATTR : 0; }
void dpl_vmprof_attr_failed(const char *name, int err)
{
    if (g_attr_ok) VLOG("[fail] %s refused the VM thread attribute (0x%08X: is CapUnlocker loaded?): no VM profiling\n", name, (unsigned)err);
    g_attr_ok = 0;
}

/* r415 (port): the names that decide a thread's class. Never registered: dpl_log (r291) and the profiler's own threads.
 * Registered, not sampled: the job workers (a failed wait ends them: r353) until R416's retry (R423: ho_retry) and
 * "workers", and dpl_asyncrd (I/O). Critical: their end while sampled stops the sampling. Transient: made again (no
 * alarm when they end).
 * R449 (port, 11-17): registered, never sampled, whatever the control file says: k_gpu (CLS_GPU: in SceGxm / the GPU driver -
 * dpl_render, the GXM DRIVER freezes; xgl_gputime, its notification waits) and k_io (CLS_IO: card I/O - dpl_asyncrd, which was
 * a strcmp in dpl_vmprof_target, and dpl_padinj). never_sampled() stays the never-registered test. */
static const char *const k_handoff[] = { "dpl_par", "dpl_par2", "dpl_par3", "dpl_m7_ai", NULL };
static const char *const k_critical[] = { "guest", "dpl_region", "dpl_render", NULL };
static const char *const k_transient[] = { "dpl_wma", "dpl_movie_audio", "guest fiber", NULL };
static const char *const k_gpu[] = { "dpl_render", "xgl_gputime", "dpl_shaders", NULL };   /* R449 (port, 11-17); R466: dpl_shaders */
static const char *const k_io[] = { "dpl_asyncrd", "dpl_padinj", "dpl_padio", NULL };     /* R449 (port, 11-17); R466: dpl_padio */
static int name_in(const char *n, const char *const *list)
{
    for (; *list; ++list) if (!strcmp(n, *list)) return 1;
    return 0;
}
static int never_sampled(const char *n) { return !strcmp(n, "dpl_log") || !strncmp(n, "dpl_vmprof", 10); }
/* R449 (port, 11-17): why a registered thread is never suspended (its class), NULL when the other rules decide */
static const char *never_why(const struct target *T) { return T->cls == CLS_GPU ? "GPU driver" : T->cls == CLS_IO ? "I/O" : NULL; }
static volatile int g_workers_opt;           /* r415 (port): the control file's "workers" */
/* R423 (port, reviews 0 + 1: the pre-suspend gap). A thread can still start a wait between the state read and the
 * suspend, and a wake inside the hold that follows may break that wait (r353). The guest fibers and the guest thread
 * (the joins, the baton) and the job workers (their go waits) are sampled only when such a break is retried: R416's
 * dpl_ho_wait / fiber_park linked, and the probe's semaphore woken while suspended did not return a code they take for
 * a deleted semaphore (g_wake_fatal). The workers also need the control file's "workers"; dpl_asyncrd: never.
 * A failed wait whose count is spent (g_wake_spent) is not guarded per class: the plain threads' raw semaphore loops
 * (dpl_region rg_entry, dpl_tick tk_entry, dpl_shaders sjob_thread) and fiber_park wait again with no counter to look
 * at, for a wake already given (core 0's rg_wait / dpl_tick_wait then wait for good: r353 again), so run_probe ends the
 * session on it, as on a lost wake (dpl_ho_wait alone looks at its posted / taken counter before it waits again). */
static int g_wake_fatal;
static int g_wake_spent;                     /* the probe's failed semaphore round left no count: no sampling (run_probe) */
static int ho_retry(void) { return dpl_ho_wait_err != NULL && !g_wake_fatal; }
static int guarded(const struct target *T)
{
    if (T->cls == CLS_IO || T->cls == CLS_GPU) return 1;   /* R449 (port, 11-17): CLS_GPU too - never */
    if (T->cls == CLS_HANDOFF) return !ho_retry() || !g_workers_opt;
    if (T->cls == CLS_FIBER || T->cls == CLS_MAIN) return !ho_retry();
    return 0;
}
/* the control file's skip= list (r297); r415 (port): also applied to threads registered after it changed */
static char g_skip[128];
static int skip_match(const char *name)
{
    const char *p = g_skip;
    while (*p) {
        const size_t len = strcspn(p, ",");
        if (len && len == strlen(name) && !strncmp(p, name, len)) return 1;
        p += len + (p[len] == ',');
    }
    return 0;
}

/* a thread to sample (dpl_cores_watch and the threads made outside it); not dpl_log (r292: see the header)
 * r415 (port): the id is checked (it must name a live VM thread of this process) and its kernel name, entry and stack
 * are kept for the checks that follow; a slot is claimed with a compare-and-swap (two creating threads never share
 * one), a dead slot of the same name first */
void dpl_vmprof_target(const char *name, int thid)
{
    if (thid < 0 || !g_attr_ok || !vm_enabled() || never_sampled(name)) return;
    SceKernelThreadInfo ti;
    const int q = status_of(thid, &ti);
    if (q < 0) { VLOG("[fail] %s (thread %08X): no thread info (0x%08X): not sampled\n", name, (unsigned)thid, (unsigned)q); return; }
    if (!g_pid) { SceKernelThreadInfo me; if (status_of(sceKernelGetThreadId(), &me) >= 0) g_pid = me.processId; }
    if (g_pid && ti.processId != g_pid) {
        VLOG("[fail] %s (thread %08X) belongs to another process (%08X): not sampled\n", name, (unsigned)thid, (unsigned)ti.processId);
        return;
    }
    ti.name[sizeof ti.name - 1] = 0;
    if (never_sampled(ti.name)) return;
    if (!(ti.attr & VM_ATTR)) { VLOG("[fail] %s (thread %08X) was made without the VM attribute: not sampled\n", name, (unsigned)thid); return; }
    if (has_ended(&ti, 0)) return;
    const unsigned nt = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < nt; ++i)
        if (__atomic_load_n(&g_t[i].st, __ATOMIC_ACQUIRE) == ST_LIVE && g_t[i].thid == thid) return;
    int i = -1;
    for (unsigned k = 0; k < nt && i < 0; ++k)
        if (!strncmp(g_t[k].name, name, sizeof g_t[k].name - 1)) {
            int want = ST_DEAD;
            if (__atomic_compare_exchange_n(&g_t[k].st, &want, ST_CLAIM, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) i = (int)k;
        }
    for (unsigned k = 0; k < MAX_TARGETS && i < 0; ++k) {
        int want = ST_FREE;
        if (__atomic_compare_exchange_n(&g_t[k].st, &want, ST_CLAIM, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) i = (int)k;
    }
    if (i < 0) { static int once; if (!once) { once = 1; VLOG("[fail] more than %d threads: %s and later ones not sampled\n", MAX_TARGETS, name); } return; }
    struct target *const T = &g_t[i];
    snprintf(T->name, sizeof T->name, "%s", name);
    memcpy(T->kname, ti.name, sizeof T->kname - 1); T->kname[sizeof T->kname - 1] = 0;
    T->thid = thid; T->entry = ti.entry;
    if (ti.stack && ti.stackSize > 0) {       /* r293: its stack, for the scan of return addresses */
        T->stack_lo = (uintptr_t)ti.stack;
        T->stack_hi = (uintptr_t)ti.stack + (uintptr_t)ti.stackSize;
    } else T->stack_lo = T->stack_hi = 0;
    /* R449 (port, 11-17): the never-sampled classes first, by the registered or the kernel name */
    T->cls = name_in(name, k_gpu) || name_in(T->kname, k_gpu) ? CLS_GPU : name_in(name, k_io) || name_in(T->kname, k_io) ? CLS_IO
           : !strcmp(name, "guest fiber") ? CLS_FIBER : !strcmp(name, "guest") ? CLS_MAIN
           : name_in(name, k_handoff) ? CLS_HANDOFF : CLS_PLAIN;
    T->critical = T->cls == CLS_HANDOFF || name_in(name, k_critical);
    T->transient = (uint8_t)name_in(name, k_transient);
    T->why = WHY_NONE; T->seen_alive = 0; T->started = !(ti.status & TS_ENDED); T->fails_row = 0;
    T->last_pc = T->last_sp = 0;
    T->gctx = NULL; T->gctx_rt = 0;
    T->skip = skip_match(name);
    const char *const nw = never_why(T);     /* R449 (port, 11-17): read before the slot is live */
    const int gpu = T->cls == CLS_GPU;
    __atomic_store_n(&T->st, ST_LIVE, __ATOMIC_RELEASE);
    unsigned cur = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
    while (cur < (unsigned)i + 1u && !__atomic_compare_exchange_n(&g_nt, &cur, (unsigned)i + 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { }
    if (nw) VLOG("%s (thread %08X): registered, never sampled (%s)%s\n", name, (unsigned)thid, nw,
                 gpu ? ": a suspension inside SceGxm froze the render pipeline (GXM DRIVER 0x805B0017: r296, R444)" : "");
}

/* r415 (port): spin words - the word of a spin lock (the vehicle job's vj_lock_word, ...). While one is non-zero no
 * fiber, guest or job worker is suspended (its holder may be the one picked), and one taken during a hold lets that
 * hold go. Registered by the lock's owner (a hook not made yet: see the r415 notes); none registered = no check. */
#define MAX_SPINWORDS 8
static const volatile int *g_sw[MAX_SPINWORDS];
static volatile uint32_t g_sw_lost;          /* R423 (port): words past MAX_SPINWORDS (the run's start line says) */
void dpl_vmprof_spinword(const volatile int *w, const char *name)
{
    /* R423 (port, review 1): a call before env.txt is read (vm_enabled() not decided) keeps its word too - the words
     * are read only while sampling; once decided off, nothing is kept */
    if (!w) return;
    const int say = vm_enabled();
    if (!say && __atomic_load_n(&g_vm_enabled, __ATOMIC_ACQUIRE) == 0) return;
    for (unsigned k = 0; k < MAX_SPINWORDS; ++k) {
        const volatile int *want = NULL;
        if (__atomic_compare_exchange_n(&g_sw[k], &want, w, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (say) VLOG("spin word %s at %p: no thread is suspended while it is held\n", name ? name : "?", (const void *)w);
            return;
        }
        if (want == w) return;
    }
    __atomic_add_fetch(&g_sw_lost, 1u, __ATOMIC_RELAXED);
    if (say) VLOG("[fail] more than %d spin words: %s not checked\n", MAX_SPINWORDS, name ? name : "?");
}
static unsigned spin_words(void)
{
    unsigned n = 0;
    while (n < MAX_SPINWORDS && __atomic_load_n(&g_sw[n], __ATOMIC_ACQUIRE)) ++n;
    return n;
}
static int spin_held(void)
{
    for (unsigned k = 0; k < MAX_SPINWORDS; ++k) {
        const volatile int *w = __atomic_load_n(&g_sw[k], __ATOMIC_ACQUIRE);
        if (!w) break;
        if (__atomic_load_n(w, __ATOMIC_ACQUIRE)) return 1;
    }
    return 0;
}

/* r295: which guest context each sampled thread runs - the guest fibers' (xk_thread_ctxs, matched by the fiber's
 * host thread) and the region thread's (dpl_rt_ctx, read at every sample: it is set when the offload starts).
 * Called when sampling starts and once a second (threads made later). r415 (port): only live fiber slots; a NULL
 * fiber (a guest thread without one) is skipped. */
static void map_ctxs(void)
{
    const unsigned nt = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < nt; ++i)
        if (!strcmp(g_t[i].name, "dpl_region")) g_t[i].gctx_rt = 1;
    if (!xk_thread_ctxs || !xk_os_fiber_thid) return;
    const struct xctx *ctx[64];
    xk_fiber *fib[64];
    const unsigned n = xk_thread_ctxs(ctx, fib, 64);
    for (unsigned k = 0; k < n; ++k) {
        if (!fib[k]) continue;
        const int thid = xk_os_fiber_thid(fib[k]);
        if (thid < 0) continue;
        for (unsigned i = 0; i < nt; ++i)
            if (__atomic_load_n(&g_t[i].st, __ATOMIC_ACQUIRE) == ST_LIVE && g_t[i].cls == CLS_FIBER && g_t[i].thid == thid && !g_t[i].gctx_rt)
                g_t[i].gctx = (const uint32_t *)(const void *)ctx[k];
    }
}
/* r415 (port): a guest fiber's host thread that was never registered (made before DPL_VMPROF was read, ...): added
 * when sampling starts, if the kernel names it xk_fiber (a stale fiber pointer gives some other id) */
static void register_missed_fibers(void)
{
    if (!xk_thread_ctxs || !xk_os_fiber_thid) return;
    const struct xctx *ctx[64];
    xk_fiber *fib[64];
    const unsigned n = xk_thread_ctxs(ctx, fib, 64);
    for (unsigned k = 0; k < n; ++k) {
        if (!fib[k]) continue;
        const int thid = xk_os_fiber_thid(fib[k]);
        if (thid <= 0) continue;
        int known = 0;
        const unsigned nt = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
        for (unsigned i = 0; i < nt && !known; ++i)
            known = __atomic_load_n(&g_t[i].st, __ATOMIC_ACQUIRE) == ST_LIVE && g_t[i].thid == thid;
        if (known) continue;
        SceKernelThreadInfo ti;
        if (status_of(thid, &ti) < 0 || strncmp(ti.name, "xk_fiber", sizeof ti.name) || has_ended(&ti, 0)) continue;
        VLOG("guest fiber thread %08X was not registered: added\n", (unsigned)thid);
        dpl_vmprof_target("guest fiber", thid);
    }
}
/* r415 (port): does this fiber slot's thread hold the baton now (xk_os_vita_dpl.c's g_current)? The guest thread
 * ("guest") runs the main fiber. Without the fiber functions: yes (the state checks alone). */
static int fiber_holds(const struct target *T)
{
    if (!xk_os_fiber_current || !xk_os_fiber_thid) return 1;
    const xk_fiber *c = xk_os_fiber_current();
    if (T->cls == CLS_MAIN) return xk_os_fiber_main ? c == xk_os_fiber_main() : 1;
    return c && xk_os_fiber_thid(c) == T->thid;
}
static inline uint32_t gm32(uint32_t a)       /* a 4-aligned guest word through the page table (never faults) */
{
    uint32_t v;
    memcpy(&v, g_xram + g_xpt[a >> 12] + (a & 0xFFFu), 4);
    return v;
}
/* the saved-ebp chain from a guest context: [ebp] the caller's ebp, [ebp + 4] the return address
 * r415 (port): from an esp / ebp read while the thread is held (R423: and walked then too) */
static unsigned guest_frames(uint32_t esp, uint32_t ebp, uint32_t *out)
{
    unsigned n = 0;
    if (!g_xram || !g_xpt) return 0;
    while (n < MAX_GFRAMES && ebp && !(ebp & 3u) && ebp >= esp && ebp - esp < 0x100000u) {
        const uint32_t next = gm32(ebp), ret = gm32(ebp + 4u);
        out[n++] = ret;
        if (next <= ebp) break;
        esp = ebp; ebp = next;
    }
    return n;
}

/* resumes a thread whose sampler / probe call has not returned in g_w_limit_us; logs only after the resume (the
 * suspended thread may hold the log's lock)
 * r415 (port): on core 1 at priority 64 (it was on the sampler's own core 3, so whatever starved the sampler starved
 * it too); it acts only on a token it won (see susp_begin), resumes until the suspend call has returned (3 s at most)
 * and then once more, and leaves the logging to the sampler - it logs itself only when that call never returned. The
 * limit is 1 s per probe call (W_CALL restarts it) and 20 ms for a whole hold while sampling. */
static int watchdog(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        sceKernelDelayThread(g_run ? 2000 : 20000);
        const uint32_t tok = __atomic_load_n(&g_tok, __ATOMIC_ACQUIRE);
        if (!tok) continue;
        const SceUID t = g_tok_thid;
        const uint32_t t0 = __atomic_load_n(&g_tok_t0, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_tok, __ATOMIC_ACQUIRE) != tok) continue;
        if ((uint32_t)(now32() - t0) < g_w_limit_us) continue;
        uint32_t want = tok;
        if (!__atomic_compare_exchange_n(&g_tok, &want, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        const char *desc = g_w_desc;
        int r = sceKernelResumeThreadForVM(t);
        const uint32_t s = now32();
        int done = tok_returned(tok);                /* R423: or a later token's (review 0) */
        while (!done && (uint32_t)(now32() - s) < 3000000u) {
            sceKernelDelayThread(1000);
            const int r2 = sceKernelResumeThreadForVM(t);
            if (r2 >= 0) r = r2;
            done = tok_returned(tok);
        }
        if (done) { const int r2 = sceKernelResumeThreadForVM(t); if (r2 >= 0) r = r2; }
        g_wd_thid = t; g_wd_r = r; g_wd_desc = desc; g_wd_ms = g_w_limit_us / 1000u; g_wd_gaveup = !done;
        g_w_fired = 1;
        __atomic_add_fetch(&g_wd_fires, 1u, __ATOMIC_RELEASE);
        if (!done) VLOG("[fail] watchdog: \"%s\" had not returned after %u ms with thread 0x%08X suspended, nor 3 s later: resumed it (0x%08X)\n",
                        desc, (unsigned)g_wd_ms, (unsigned)t, (unsigned)r);
    }
    return 0;
}
/* r415 (port): the watchdog's resumes, logged by the sampler thread (never inside a hold) */
static uint32_t g_wd_seen;
static void wd_report(void)
{
    const uint32_t f = __atomic_load_n(&g_wd_fires, __ATOMIC_ACQUIRE);
    if (f == g_wd_seen) return;
    g_wd_seen = f;
    if (!g_wd_gaveup)
        VLOG("[fail] watchdog: \"%s\" had not returned after %u ms with thread 0x%08X suspended: resumed it (0x%08X)\n",
             g_wd_desc, (unsigned)g_wd_ms, (unsigned)g_wd_thid, (unsigned)g_wd_r);
}

static void buffers(int kind, vm_cpu_regs_t *stack_cpu, vm_vfp_regs_t *stack_vfp, vm_cpu_regs_t **cpu, vm_vfp_regs_t **vfp)
{
    *cpu = kind == BUF_STATIC ? &g_cpu_static : kind == BUF_VMBLK ? g_cpu_vm : stack_cpu;
    *vfp = kind == BUF_STATIC ? &g_vfp_static : kind == BUF_VMBLK ? g_vfp_vm : stack_vfp;
    if (*cpu) { memset(*cpu, 0, sizeof **cpu); (*cpu)->size = sizeof **cpu; }
    if (*vfp) { memset(*vfp, 0, sizeof **vfp); (*vfp)->size = sizeof **vfp; }
}

/* the probe's own threads: one spinning in user mode, one waiting in the kernel */
static volatile int g_dummies_run;
static volatile int g_spin_run;              /* r415 (port): the spinning thread ends before the FPSCR thread needs core 1 */
static volatile uint32_t g_spins;
static SceUID g_wait_sema = -1;
static volatile uint32_t g_wait_errs;        /* r415 (port): the waiting thread's waits that failed (not timeouts) */
static volatile int g_wait_err;
/* E1 11-25 (port): R456 suspended both probe threads before either had run (B9: spin pc = spin_entry, sp at the stack
 * top; cores 1 / 3 busy 98 / 92 %, the spinner at 191 on core 1). They run above the job workers at their default
 * priority (dpl_par 0x10000100 - 15, dpl_wma - 10; a menu job priority of - 20 / - 30 is above them again), below the
 * probe (- 20) and the wake thread (- 25); the probe waits until both ran. The spinner holds core 1 above the render thread
 * while it runs: it is stopped on every way out of the probe, and it stops itself after SPIN_CAP counts. */
#define PROBE_PRIO (0x10000100 - 16)
#define PROBE_READY_STEPS 60          /* x 2 ms */
#define SPIN_CAP (1u << 27)
static const char *volatile g_probe_notrun;   /* why the probe was not made (a thread not made / not started / never ran) */
static int __attribute__((noinline)) spin_entry(SceSize args, void *argp)
{
    (void)args; (void)argp;
    while (g_dummies_run && g_spin_run && g_spins < SPIN_CAP) ++g_spins;   /* E1 11-25 (port): the cap */
    return 0;
}
/* the probe runs on a thread of its own (probe_entry) that the sampler gives up on when a call never returns;
 * an abandoned probe touches nothing if its call returns later (r415: and no sampling follows it this session)
 * R423 (port, review 0): except that a suspension it made is still undone (P_UNDO); the exit handler ends it too */
static volatile int g_p_abandoned, g_p_done;
#define P_GONE() (g_p_abandoned || g_exiting)
#define P_UNDO(suspended) do { susp_end(tok, t, (suspended), NULL); return 0; } while (0)

/* r297: does a VM suspend / resume (or a context read) keep a thread's FPSCR? The guest fibers run with DN and FZ
 * off (x86_float_mode, vita/xk_os_vita_dpl.c: the SSE helpers misbehave with them on); r296 froze with the profiler
 * sampling the game fiber while it drew (DRAW PASSES on the game thread). This thread sets a known FPSCR and checks
 * it in a loop; the probe suspends and resumes it 500 times per way (no read, cpu read, cpu + vfp read).
 * r415 (port): on r331 and r353 it never ran ("0 checks", FPSCR "set to 00000000"): the spinning thread, at the same
 * priority on the same core, was still spinning. That one ends first now; the probe waits up to 100 ms for this one
 * and says "not tested" when it did not run. */
static volatile uint32_t g_fp_init, g_fp_want, g_fp_bad, g_fp_badval, g_fp_checks;
static int g_fp_changed;                     /* R423 (port, reviews 0 + 1): suspend + resume (or + a cpu read) changed FPSCR:
                                              * no sampling this session */
static int fp_entry(SceSize args, void *argp)
{
    (void)args; (void)argp;
    uint32_t f;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f));
    g_fp_init = f;
    f = (f & ~0x03C00000u) | 0x00C00000u;            /* DN (25), FZ (24) off; RMode (23:22) round toward zero */
    __asm__ volatile("vmsr fpscr, %0" :: "r"(f));
    g_fp_want = f;
    while (g_dummies_run) {
        uint32_t now;
        __asm__ volatile("vmrs %0, fpscr" : "=r"(now));
        ++g_fp_checks;
        if ((now & 0x03C00000u) != (f & 0x03C00000u)) {
            ++g_fp_bad; g_fp_badval = now;
            __asm__ volatile("vmsr fpscr, %0" :: "r"(f));
        }
    }
    return 0;
}
static void probe_fpscr(void)
{
    const SceUID t = sceKernelCreateThread("dpl_vmprof_fp", fp_entry, 191, 4096, VM_ATTR, CORE1, NULL);
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) { VLOG("probe fpscr: [fail] its thread (0x%08X)\n", (unsigned)t); return; }
    for (int k = 0; k < 50 && !g_fp_want && !P_GONE(); ++k) { W_CALL("fpscr probe: its thread starts"); sceKernelDelayThread(2000); }
    VLOG("probe fpscr: a new thread starts with FPSCR %08X; set to %08X\n", (unsigned)g_fp_init, (unsigned)g_fp_want);
    if (!g_fp_want) { VLOG("[fail] probe fpscr: its thread never ran in 100 ms: not tested\n"); return; }
    static const char *const way[3] = { "suspend + resume", "suspend + cpu read + resume", "suspend + cpu and vfp read + resume" };
    for (int w = 0; w < 3 && !g_w_fired && !P_GONE(); ++w) {
        const uint32_t bad0 = g_fp_bad, checks0 = g_fp_checks;
        uint32_t seen_fpscr = 0;
        for (int k = 0; k < 500 && !g_w_fired && !P_GONE(); ++k) {
            const uint32_t tok = susp_begin(t, NULL);
            W_CALL("fpscr probe");
            const int sr = sceKernelSuspendThreadForVM(t);
            __atomic_store_n(&g_tok_done, tok, __ATOMIC_RELEASE);
            if (sr < 0) { susp_end(tok, t, 0, NULL); break; }
            if (w) {
                vm_cpu_regs_t cpu; vm_vfp_regs_t vfp;
                memset(&cpu, 0, sizeof cpu); cpu.size = sizeof cpu;
                memset(&vfp, 0, sizeof vfp); vfp.size = sizeof vfp;
                if (g_fn) g_fn(t, &cpu, w == 2 ? &vfp : NULL);
                if (w == 2) seen_fpscr = vfp.fpscr;
            }
            susp_end(tok, t, 1, NULL);
            sceKernelDelayThread(200);
        }
        sceKernelDelayThread(5000);
        const uint32_t checks = g_fp_checks - checks0;
        if (w < 2 && checks && g_fp_bad != bad0) g_fp_changed = 1;   /* R423: the ways the sampler uses (no vfp read) */
        VLOG("probe fpscr: %s x500: FPSCR changed %u times (last %08X; wanted %08X); %u checks%s\n", way[w],
             (unsigned)(g_fp_bad - bad0), (unsigned)g_fp_badval, (unsigned)g_fp_want, (unsigned)checks,
             checks ? "" : " - [fail] its thread did not run: not tested");
        if (w == 2) VLOG("probe fpscr: the vfp read reports FPSCR %08X\n", (unsigned)seen_fpscr);
    }
}
static int wait_entry(SceSize args, void *argp)
{
    (void)args; (void)argp;
    while (g_dummies_run) {
        SceUInt to = 100000;
        const int r = sceKernelWaitSema(g_wait_sema, 1, &to);
        if (r < 0 && r != E_WAIT_TIMEOUT) { ++g_wait_errs; g_wait_err = r; }   /* r415 (port): counted (r292 ignored them) */
    }
    return 0;
}
static unsigned g_st_user = ~0u, g_st_wait = ~0u;   /* the status the kernel reports for a suspended thread: spinning, waiting */

/* every way of reading one probe thread's context, each logged as it returns; 1 when the reads are usable on it:
 * for the spinning thread, a read whose pc is inside spin_entry. The calls with a NULL buffer come last: on r291 the
 * first one (NULL, NULL) is the likely blocker. r415 (port): the suspension is held with a token (susp_begin). */
static int probe_one(const char *who, SceUID t, int spinner, int with_vmblock)
{
    static const struct { const char *name; ctx_fn_t fn; } fns[2] = {
        { "syscall", _sceKernelGetThreadContextForVM }, { "wrapper", sceKernelGetThreadContextForVM } };
    const uintptr_t lo = (uintptr_t)spin_entry & ~1u, hi = lo + 0x40;
    SceKernelThreadInfo ti;
    int r = status_of(t, &ti);
    VLOG("probe %s: info 0x%08X attr 0x%08X status 0x%X wait type 0x%X\n", who, (unsigned)r, (unsigned)ti.attr, (unsigned)ti.status, (unsigned)ti.waitType);
    const uint32_t tok = susp_begin(t, NULL);
    W_CALL("suspend");
    r = sceKernelSuspendThreadForVM(t);
    __atomic_store_n(&g_tok_done, tok, __ATOMIC_RELEASE);
    if (P_GONE()) P_UNDO(r >= 0);                /* R423: our suspension is undone, abandoned or not */
    VLOG("probe %s: suspend -> 0x%08X\n", who, (unsigned)r);
    if (r < 0) { susp_end(tok, t, 0, NULL); return 0; }
    W_CALL("thread info while suspended");
    r = status_of(t, &ti);
    if (P_GONE()) P_UNDO(1);
    VLOG("probe %s: info while suspended 0x%08X status 0x%X\n", who, (unsigned)r, (unsigned)ti.status);
    if (r >= 0) { if (spinner) g_st_user = ti.status; else g_st_wait = ti.status; }
    int ok = 0;
    /* shapes: 0 cpu + vfp, 1 cpu only (every function and buffer), then 2 vfp only and 3 neither (stack buffers) */
    for (int pass = 0; pass < 2 && !g_w_fired; ++pass)
        for (int f = 0; f < 2 && !g_w_fired; ++f)
            for (int b = 0; b < (pass ? 1 : BUF_KINDS) && !g_w_fired; ++b) {
                if (b == BUF_VMBLK && (!with_vmblock || !g_cpu_vm)) continue;
                if (pass == 1 && f == 0 && !g_w_fired) {   /* the size field the kernel accepts (cpu only, a 512-byte buffer) */
                    static uint32_t room[128] __attribute__((aligned(64)));
                    static const SceSize sw[] = { 0, 80, 84, 88, 92, 96, 104, 128, 256 };
                    char sl[300];
                    int m = snprintf(sl, sizeof sl, "probe %s: cpu size sweep (wrapper)", who);
                    for (unsigned k = 0; k < sizeof sw / sizeof sw[0] && !g_w_fired; ++k) {
                        memset(room, 0, sizeof room); room[0] = sw[k];
                        W_CALL("size sweep");
                        r = sceKernelGetThreadContextForVM(t, (vm_cpu_regs_t *)room, NULL);
                        if (P_GONE()) P_UNDO(1);
                        if (m < (int)sizeof sl) m += snprintf(sl + m, sizeof sl - m, " %u:%08X", (unsigned)sw[k], (unsigned)r);
                    }
                    VLOG("%s\n", sl);
                }
                for (int shape = pass * 2; shape < pass * 2 + 2 && !g_w_fired; ++shape) {
                    vm_cpu_regs_t sc, *cpu; vm_vfp_regs_t sv, *vfp;
                    buffers(b, &sc, &sv, &cpu, &vfp);
                    if (shape == 2 || shape == 3) cpu = NULL;
                    if (shape == 1 || shape == 3) vfp = NULL;
                    static char desc[64];
                    snprintf(desc, sizeof desc, "%s/%s shape %d", fns[f].name, k_buf_name[b], shape);
                    W_CALL(desc);
                    r = fns[f].fn(t, cpu, vfp);
                    if (P_GONE()) P_UNDO(1);
                    if (g_w_fired) break;
                    if (r >= 0 && cpu) {
                        /* E1 11-25 (port): the entry pc (a thread that never ran) is not "in the loop" */
                        const int at_entry = cpu->reg[15] == lo || g_spins == 0;
                        const int in = cpu->reg[15] >= lo && cpu->reg[15] < hi && !at_entry;
                        VLOG("probe %s: %s -> 0x%08X pc %08X lr %08X cpsr %08X sp %08X%s\n", who, desc, (unsigned)r, (unsigned)cpu->reg[15],
                             (unsigned)cpu->reg[14], (unsigned)cpu->cpsr, (unsigned)cpu->reg[13], spinner ? (in ? " (pc in the spin loop)" : at_entry ? " (pc at the entry: never ran)" : " (pc NOT in the spin loop)") : "");
                        if ((!spinner || in) && !ok) {
                            ok = 1;
                            if (spinner && !g_fn) { g_fn = fns[f].fn; g_bufkind = b; g_with_vfp = shape == 0; }
                        }
                    } else VLOG("probe %s: %s -> 0x%08X\n", who, desc, (unsigned)r);
                }
            }
    if (g_w_fired) { susp_end(tok, t, 1, NULL); VLOG("probe %s: a call blocked (the watchdog resumed the thread); usable %d\n", who, ok); return ok; }
    W_CALL("resume");
    int rr = 0;
    susp_end(tok, t, 1, &rr);
    if (P_GONE()) return 0;
    VLOG("probe %s: resume -> 0x%08X; usable %d\n", who, (unsigned)rr, ok);
    return ok;
}

/* r415 (port): r353's mechanism, on threads of the probe's own (they hold nothing): a thread asleep in a wait is
 * suspended, the wake comes while it is suspended, then it is resumed - what does its wait return? The same rounds
 * without the suspend are the control. A semaphore (dpl_ho_wait, fiber_park), an event flag, an LwMutex (the C
 * library's heap lock). Logged after the resumes; sampling starts only when the semaphore rounds ran.
 * R423 (port, reviews 0 + 1): also a kernel mutex (the log ring, the audio mutex, vgl_lock); the verdict now decides:
 * a wake lost while suspended, a broken semaphore wait whose count is spent (g_wake_spent: the raw semaphore loops
 * and fiber_park would wait again for it), or a broken mutex / LwMutex / event flag wait (none of the port's callers
 * retries those), = no sampling this session; a broken semaphore wait with its count kept = the hand-off and baton
 * threads sampled only when R416 retries that code (g_wake_fatal); no break at all = r353's mechanism not reproduced
 * (a [fail] line says so). */
static volatile int g_wk_run, g_wk_mode, g_wk_round, g_wk_enter, g_wk_ret;
static volatile uint32_t g_wk_n;
static SceUID g_wk_sema = -1, g_wk_evf = -1, g_wk_mtx = -1;
static SceKernelLwMutexWork g_wk_lw __attribute__((aligned(8)));
static int g_wk_lw_ok, g_wake_done;
static int g_wake_lost, g_wake_sema_code;    /* R423: a wake lost while suspended; the semaphore rounds' first error */
static char g_wake_other[40];                /* R423: the first mutex / LwMutex / event flag break ("" = none) */
static char g_wake_line[160] = "probe wake: not run";
static int wake_entry(SceSize args, void *argp)
{
    (void)args; (void)argp;
    int seen = 0;
    while (g_wk_run) {
        const int round = g_wk_round;
        if (round == seen) { sceKernelDelayThread(200); continue; }
        seen = round;
        g_wk_enter = round;
        int r;
        if (g_wk_mode == 0) r = sceKernelWaitSema(g_wk_sema, 1, NULL);
        else if (g_wk_mode == 1) { unsigned int bits = 0; r = sceKernelWaitEventFlag(g_wk_evf, 1u, SCE_EVENT_WAITAND | SCE_EVENT_WAITCLEAR, &bits, NULL); }
        else if (g_wk_mode == 2) { r = sceKernelLockLwMutex(&g_wk_lw, 1, NULL); if (r >= 0) sceKernelUnlockLwMutex(&g_wk_lw, 1); }
        else { r = sceKernelLockMutex(g_wk_mtx, 1, NULL); if (r >= 0) sceKernelUnlockMutex(g_wk_mtx, 1); }   /* R423 */
        g_wk_ret = r;
        __atomic_add_fetch(&g_wk_n, 1u, __ATOMIC_SEQ_CST);
    }
    return 0;
}
static void wake_give(int mode)              /* the wake: post / set / unlock */
{
    if (mode == 0) sceKernelSignalSema(g_wk_sema, 1);
    else if (mode == 1) sceKernelSetEventFlag(g_wk_evf, 1u);
    else if (mode == 2) sceKernelUnlockLwMutex(&g_wk_lw, 1);
    else sceKernelUnlockMutex(g_wk_mtx, 1);
}
/* one round: 0 with the wait's return code in *code (and the semaphore's count left in *left), < 0 when the round
 * could not run (-4: the waiter never returned; R423: -5 = it never returned after a wake during its suspension) */
static int wake_round(SceUID w, int mode, int suspend, int *code, int *left)
{
    *code = 0; *left = -1;
    if (mode == 0) { while (sceKernelPollSema(g_wk_sema, 1) >= 0) { } }   /* a stale count from an earlier round */
    else if (mode == 1) sceKernelClearEventFlag(g_wk_evf, 0u);
    else if (mode == 2) { SceUInt to = 100000; if (sceKernelLockLwMutex(&g_wk_lw, 1, &to) < 0) return -1; }
    else { SceUInt to = 100000; if (sceKernelLockMutex(g_wk_mtx, 1, &to) < 0) return -1; }
    const uint32_t n0 = g_wk_n;
    const int round = g_wk_round + 1;
    g_wk_mode = mode;
    g_wk_round = round;
    int blocked = 0;
    for (int k = 0; k < 100 && !blocked; ++k) {
        W_CALL("wake probe: the waiter blocks");
        sceKernelDelayThread(1000);
        SceKernelThreadInfo ti;
        blocked = k >= 2 && g_wk_enter == round && g_wk_n == n0 && status_of(w, &ti) >= 0 && (ti.status & TS_WAITING);
    }
    if (!blocked) {
        wake_give(mode);
        for (int k = 0; k < 100 && g_wk_n == n0; ++k) sceKernelDelayThread(1000);
        return g_wk_n == n0 ? -4 : -2;
    }
    uint32_t tok = 0;
    if (suspend) {
        tok = susp_begin(w, NULL);
        W_CALL("wake probe: suspend");
        const int sr = sceKernelSuspendThreadForVM(w);
        __atomic_store_n(&g_tok_done, tok, __ATOMIC_RELEASE);
        if (sr < 0) {
            susp_end(tok, w, 0, NULL);
            wake_give(mode);
            for (int k = 0; k < 100 && g_wk_n == n0; ++k) sceKernelDelayThread(1000);
            return g_wk_n == n0 ? -4 : -3;
        }
    }
    wake_give(mode);
    if (suspend) {
        sceKernelDelayThread(1000);
        W_CALL("wake probe: resume");
        susp_end(tok, w, 1, NULL);
    }
    for (int k = 0; k < 100 && g_wk_n == n0; ++k) { W_CALL("wake probe: the waiter returns"); sceKernelDelayThread(1000); }
    if (g_wk_n == n0) return suspend ? -5 : -4;
    *code = g_wk_ret;
    if (mode == 0) {
        SceKernelSemaInfo si;
        memset(&si, 0, sizeof si); si.size = sizeof si;
        if (sceKernelGetSemaInfo(g_wk_sema, &si) >= 0) *left = si.currentCount;
    }
    return 0;
}
static void probe_wake(void)
{
    g_wk_sema = sceKernelCreateSema("dpl_vmprof_wk", 0, 0, 1, NULL);
    g_wk_evf = sceKernelCreateEventFlag("dpl_vmprof_wk", 0, 0, NULL);
    g_wk_lw_ok = sceKernelCreateLwMutex(&g_wk_lw, "dpl_vmprof_wk", 0, 0, NULL) >= 0;
    g_wk_mtx = sceKernelCreateMutex("dpl_vmprof_wk", 0, 0, NULL);   /* R423 (port, review 0) */
    g_wk_run = 1;
    /* above the probe on its core: a wake runs it at once */
    const SceUID w = g_wk_sema < 0 ? -1 : sceKernelCreateThread("dpl_vmprof_wake", wake_entry, 0x10000100 - 25, 4096, VM_ATTR, CORE3, NULL);
    if (w < 0 || sceKernelStartThread(w, 0, NULL) < 0) {
        VLOG("[fail] probe wake: its semaphore / thread (0x%08X / 0x%08X): not tested\n", (unsigned)g_wk_sema, (unsigned)w);
        g_wk_run = 0;
        return;
    }
    static const char *const kn[4] = { "sema", "event flag", "lwmutex", "mutex" };
    static const int rounds[4] = { 20, 10, 10, 10 };
    int stuck = 0, sema_ran = 0, all_zero = 1;
    for (int mode = 0; mode < 4 && !stuck && !P_GONE(); ++mode) {
        if ((mode == 1 && g_wk_evf < 0) || (mode == 2 && !g_wk_lw_ok) || (mode == 3 && g_wk_mtx < 0)) { VLOG("probe wake: %s not made: not tested\n", kn[mode]); all_zero = 0; continue; }
        for (int sus = 1; sus >= 0 && !stuck && !P_GONE(); --sus) {
            unsigned zero = 0, errs = 0, ran = 0;
            int first = 0, left = -1, why = 0, fatal = 0, spent = 0;
            for (int k = 0; k < rounds[mode] && !P_GONE(); ++k) {
                int c, l;
                const int q = wake_round(w, mode, sus, &c, &l);
                if (q <= -4) { stuck = 1; why = q; break; }
                if (q < 0) { why = q; break; }
                ++ran;
                if (c == 0) ++zero; else { if (!errs) first = c; ++errs; if (HO_FATAL(c)) fatal = 1; if (mode == 0 && l <= 0) spent = 1; }   /* (count unread: taken as spent) */
                if (l >= 0) left = l;
            }
            if (sus && why == -5) g_wake_lost = 1;   /* R423: the verdict (see above) */
            if (sus && errs) {
                if (mode == 0) { g_wake_sema_code = first; if (fatal) g_wake_fatal = 1; if (spent) g_wake_spent = 1; }
                else if (!g_wake_other[0]) snprintf(g_wake_other, sizeof g_wake_other, "%s 0x%08X", kn[mode], (unsigned)first);
            }
            if (sus && (errs || (int)ran != rounds[mode])) all_zero = 0;
            if (mode == 0 && (int)ran == rounds[0]) ++sema_ran;
            char ls[24] = "";
            if (mode == 0 && left >= 0) snprintf(ls, sizeof ls, ", count left %d", left);
            VLOG("probe wake: %s %s -> 0 x%u, errors x%u (first 0x%08X)%s, %u of %d rounds%s\n", kn[mode],
                 sus ? "woken while suspended" : "woken (control)", zero, errs, (unsigned)first, ls, ran, rounds[mode],
                 why == -5 ? " - [fail] the wake was lost: the waiter never returned" : why == -4 ? " - [fail] the waiter never returned"
                 : why < 0 ? " - a round could not run" : "");
            if (mode == 0 && sus)
                snprintf(g_wake_line, sizeof g_wake_line, "probe wake: sema woken while suspended -> 0 x%u, errors x%u (first 0x%08X)%s",
                         zero, errs, (unsigned)first, stuck ? ", the waiter never returned" : "");
        }
    }
    g_wk_run = 0;
    if (g_wk_sema >= 0) sceKernelSignalSema(g_wk_sema, 1);   /* the waiter, if it still waits, ends */
    if (g_wk_evf >= 0) sceKernelSetEventFlag(g_wk_evf, 1u);
    g_wake_done = sema_ran == 2 && !P_GONE();
    /* R423 (port, review 1): what the verdict means for the sampling, in one line */
    if (g_wake_lost)
        VLOG("[fail] probe wake: a wake that came while its waiter was suspended was lost (the waiter never returned): no sampling this session\n");
    else if (g_wake_other[0])
        VLOG("[fail] probe wake: a wait woken while suspended fails (%s); the port's mutex locks (log ring, audio, vgl) and the heap's LwMutex do not retry that: no sampling this session\n", g_wake_other);
    else if (g_wake_spent)   /* R423 (port, review 2): every class, not only the fibers - see guarded() */
        VLOG("[fail] probe wake: a semaphore wait woken while suspended fails (first 0x%08X) with its count spent; the port's raw semaphore loops (dpl_region, dpl_tick, dpl_shaders) and fiber_park would wait again for a wake already given: no sampling this session\n", (unsigned)g_wake_sema_code);
    else if (g_wake_sema_code && !dpl_ho_wait_err)
        VLOG("[fail] probe wake: a semaphore wait woken while suspended returns 0x%08X and this build's hand-off waits do not retry it (no dpl_ho_wait_err): the guest fibers, the guest thread and the job workers are not sampled\n", (unsigned)g_wake_sema_code);
    else if (g_wake_sema_code && g_wake_fatal)
        VLOG("[fail] probe wake: a semaphore wait woken while suspended returns a code R416's dpl_ho_wait / fiber_park take for a deleted semaphore (first 0x%08X): the guest fibers, the guest thread and the job workers are not sampled\n", (unsigned)g_wake_sema_code);
    else if (g_wake_sema_code)
        VLOG("probe wake: a semaphore wait woken while suspended returns 0x%08X, its count kept: R416's dpl_ho_wait / fiber_park retry it (the 5 s jobs line counts the retries)\n", (unsigned)g_wake_sema_code);
    else if (all_zero && g_wake_done)
        VLOG("[fail] probe wake: every wait woken while suspended returned 0: r353's mechanism was not reproduced here (dpl_par2's DORMANT end needs another explanation); the sampling keeps the same rules\n");
}

static void probe(void)
{
    g_w_limit_us = 1000000;
    g_dummies_run = 1; g_spin_run = 1;
    g_wait_sema = sceKernelCreateSema("dpl_vmprof_w", 0, 0, 1, NULL);
    if (g_wait_sema < 0) {       /* E1 11-25 (port, review 2): the waiter would busy-loop above the workers */
        g_spin_run = 0;
        g_probe_notrun = "the probe's semaphore was not made: probe not made";
        VLOG("[fail] probe: its semaphore (0x%08X): probe not made\n", (unsigned)g_wait_sema);
        return;
    }
    const SceUID a = sceKernelCreateThread("dpl_vmprof_spin", spin_entry, PROBE_PRIO, 4096, VM_ATTR, CORE1, NULL);
    const SceUID w = sceKernelCreateThread("dpl_vmprof_wait", wait_entry, PROBE_PRIO, 4096, VM_ATTR, CORE3, NULL);
    const int ra = a >= 0 ? sceKernelStartThread(a, 0, NULL) : a;
    const int rw = w >= 0 ? sceKernelStartThread(w, 0, NULL) : w;
    VLOG("probe: threads spin 0x%08X wait 0x%08X; spin_entry at %p\n", (unsigned)a, (unsigned)w, (void *)spin_entry);
    /* E1 11-25 (port): both must have run before a suspend: the spinner's count moves, the waiter sits in its wait */
    if (ra < 0 || rw < 0) {
        g_spin_run = 0;
        g_probe_notrun = "a probe thread was not made or not started: probe not made";
        if (a >= 0 && ra < 0) sceKernelDeleteThread(a);   /* review 2: not left DORMANT */
        if (w >= 0 && rw < 0) sceKernelDeleteThread(w);
        VLOG("[fail] probe: thread %s not made / not started (0x%08X)\n", ra < 0 ? "dpl_vmprof_spin" : "dpl_vmprof_wait",
             (unsigned)(ra < 0 ? ra : rw));
        return;
    }
    int spin_ready = 0, wait_ready = 0, steps = 0;
    uint32_t s0 = g_spins;
    for (; steps < PROBE_READY_STEPS && !P_GONE() && !(spin_ready && wait_ready); ++steps) {
        W_CALL("probe threads start");
        sceKernelDelayThread(2000);
        const uint32_t s1 = g_spins;
        spin_ready = s1 != s0 && s1 != 0;
        s0 = s1;
        SceKernelThreadInfo wi;
        wait_ready = status_of(w, &wi) >= 0 && (wi.status & TS_WAITING) && wi.waitType == 0x20;
    }
    if (P_GONE()) return;
    if (g_spins >= SPIN_CAP) {    /* E1 11-25 (port, review 2): the spinner stopped itself: the probe stalled */
        g_spin_run = 0;
        g_probe_notrun = "the spinner hit its cap: the probe stalled (a lock held on core 1?)";
        VLOG("[fail] probe: the spinner hit its cap (%u counts): probe not made\n", (unsigned)g_spins);
        return;
    }
    VLOG("probe: threads ran after %d x 2 ms: spin %d (count %u), wait %d\n", steps, spin_ready, (unsigned)g_spins, wait_ready);
    if (!spin_ready || !wait_ready) {
        g_spin_run = 0;          /* it must not hold core 1 above the workers until run_probe notices */
        g_probe_notrun = "a probe thread never ran: probe not made";
        VLOG("[fail] probe not made (thread never ran): %s%s%s in %d ms\n", spin_ready ? "" : g_spins ? "dpl_vmprof_spin (it counted, then stopped)" : "dpl_vmprof_spin",
             !spin_ready && !wait_ready ? " and " : "", wait_ready ? "" : "dpl_vmprof_wait", 2 * steps);
        return;
    }
    int ok_a = probe_one("spin", a, 1, 0);
    if (P_GONE()) return;
    if (g_spins >= SPIN_CAP) {    /* E1 11-25 (port, review 2): the spinner stopped itself: the probe stalled */
        g_spin_run = 0;
        g_probe_notrun = "the spinner hit its cap: the probe stalled (a lock held on core 1?)";
        VLOG("[fail] probe: the spinner hit its cap (%u counts): probe not made\n", (unsigned)g_spins);
        return;
    }
    if (!ok_a && !g_w_fired) {   /* only when nothing else worked: a VM memory block for the buffers */
        g_spin_run = 0;          /* rev 4 (coordinator 11-25): stopped BEFORE the flush below; a fresh one for the retry */
        static const SceSize sizes[] = { 0x1000, 0x10000, 0x100000 };
        for (unsigned k = 0; k < sizeof sizes / sizeof sizes[0] && !g_cpu_vm; ++k) {
            const SceUID b = sceKernelAllocMemBlockForVM("dpl_vmprof", sizes[k]);
            void *base = NULL;
            const int r = b < 0 ? b : sceKernelGetMemBlockBase(b, &base);
            VLOG("probe: sceKernelAllocMemBlockForVM(0x%X) -> 0x%08X, base %p (0x%08X); writing to it next\n", (unsigned)sizes[k], (unsigned)b, base, (unsigned)r);
            dpl_log_flush();                                  /* the write may fault: the lines above reach the log first */
            if (b >= 0 && r >= 0 && base) {
                memset(base, 0, 512);
                g_cpu_vm = (vm_cpu_regs_t *)base;
                g_vfp_vm = (vm_vfp_regs_t *)((uint8_t *)base + 256);
                VLOG("probe: the VM block is writable\n");
            }
        }
        if (g_cpu_vm) {          /* rev 4: the old spinner must have ended, then a fresh one must count */
            SceKernelThreadInfo oi;
            int gone = 0, k = 0;
            for (; k < PROBE_READY_STEPS && !P_GONE() && !gone; ++k) {
                W_CALL("probe spinner ends");
                gone = status_of(a, &oi) < 0 || has_ended(&oi, 1);
                if (!gone) sceKernelDelayThread(2000);
            }
            if (P_GONE()) return;
            const uint32_t c0 = g_spins;
            SceUID a2 = -1;
            int ready = 0;
            if (gone) {
                g_spin_run = 1;
                a2 = sceKernelCreateThread("dpl_vmprof_spin", spin_entry, PROBE_PRIO, 4096, VM_ATTR, CORE1, NULL);
                const int r2 = a2 >= 0 ? sceKernelStartThread(a2, 0, NULL) : a2;
                if (a2 >= 0 && r2 < 0) sceKernelDeleteThread(a2);
                for (k = 0; r2 >= 0 && k < PROBE_READY_STEPS && !P_GONE() && !ready; ++k) {
                    W_CALL("probe spinner restarts");
                    sceKernelDelayThread(2000);
                    ready = g_spins != c0;
                }
                if (P_GONE()) return;
            }
            if (!ready) {
                g_spin_run = 0;
                g_probe_notrun = "the VM-block retry's spinner did not run: probe not made";
                VLOG("[fail] probe: the VM-block retry's spinner %s (0x%08X): probe not made\n",
                     gone ? "never ran" : "(the first) never ended", (unsigned)a2);
                return;
            }
            ok_a = probe_one("spin", a2, 1, 1);
        }
        if (P_GONE()) return;
        if (g_spins >= SPIN_CAP) {    /* E1 11-25 (port, review 2): the spinner stopped itself: the probe stalled */
            g_spin_run = 0;
            g_probe_notrun = "the spinner hit its cap: the probe stalled (a lock held on core 1?)";
            VLOG("[fail] probe: the spinner hit its cap (%u counts): probe not made\n", (unsigned)g_spins);
            return;
        }
    }
    g_w_fired = 0;
    g_spin_run = 0;              /* E1 11-25 (port): the spinner ends now (it runs above the workers on core 1) */
    if (w >= 0 && ok_a) {        /* r415 (port): what matters here is the status it reports while suspended (g_st_wait) */
        (void)probe_one("wait", w, 0, g_bufkind == BUF_VMBLK);
        if (P_GONE()) return;
    }
    g_w_fired = 0;
    g_spin_run = 0;              /* r415 (port): ended above already (E1 11-25); kept for the FPSCR thread on its core */
    if (ok_a) {                  /* r415 (port) */
        probe_wake();
        if (P_GONE()) return;
        g_w_fired = 0;
    }
    if (g_fn) {
        g_w_limit_us = 1000000;
        probe_fpscr();                                /* r297 */
        if (P_GONE()) return;
        g_w_fired = 0;
    }
    g_dummies_run = 0;
    sceKernelSignalSema(g_wait_sema, 1);
    VLOG("probe wait: its 100 ms waits failed %u times besides timeouts (last 0x%08X)\n", (unsigned)g_wait_errs, (unsigned)g_wait_err);
}
static int probe_entry(SceSize args, void *argp)
{
    (void)args; (void)argp;
    probe();
    g_spin_run = 0;              /* E1 11-25 (port): on every way out of probe() (P_GONE returns too) */
    g_p_done = 1;
    return 0;
}
/* the probe on its own thread: the sampler waits while its calls keep returning, and gives up on it 3 s after one
 * has not (the watchdog has resumed that call's thread by then); what it found by that point is used
 * r415 (port): sampling starts only with a way of reading, waiting threads told apart after a suspend, and the wake
 * test run - and never after an abandoned probe (its thread could still take a token later) */
static void run_probe(void)
{
    g_probed = 1;
    const SceUID p = sceKernelCreateThread("dpl_vmprof_probe", probe_entry, 0x10000100 - 20, 16 * 1024, VM_ATTR, CORE3, NULL);
    if (p < 0 || sceKernelStartThread(p, 0, NULL) < 0) { VLOG("[fail] the probe thread (0x%08X): no sampling this session\n", (unsigned)p); g_disabled = 1;
        snprintf(g_disabled_why, sizeof g_disabled_why, "the probe thread was not made / not started"); return; }   /* review 2 */
    unsigned seen = g_w_beat, still = 0;
    while (!g_p_done) {
        sceKernelDelayThread(50000);
        wd_report();
        const unsigned b = g_w_beat;
        if (b != seen) { seen = b; still = 0; continue; }
        if (++still >= 60) {
            g_p_abandoned = 1;
            g_spin_run = 0; g_dummies_run = 0;   /* E1 11-25 (port): BEFORE the VLOG, which may wait on a lock a starved
                                                  * core-1 thread holds (the review's freeze) */
            release_stray();
            VLOG("[fail] probe: \"%s\" never returned: the probe is abandoned (its thread stays blocked)\n", g_w_desc);
            break;
        }
    }
    wd_report();
    g_w_fired = 0;
    g_dummies_run = 0; g_spin_run = 0; g_wk_run = 0;
    if (g_wait_sema >= 0) sceKernelSignalSema(g_wait_sema, 1);
    /* after a suspend the kernel reports a thread in a wait as WAITING (8); sampling skips those when the two
     * probe threads' statuses told them apart */
    const int tell = g_st_user != ~0u && g_st_wait != ~0u && !(g_st_user & 8) && (g_st_wait & 8);
    VLOG("probe: status while suspended: spinning 0x%X, waiting 0x%X (%s)\n", g_st_user, g_st_wait, tell ? "told apart" : "not told apart");
    if (g_fn) VLOG("probe: sampling with the %s, %s buffers, %s; threads in a wait are not read\n", g_fn == _sceKernelGetThreadContextForVM ? "syscall" : "wrapper",
                   k_buf_name[g_bufkind], g_with_vfp ? "cpu + vfp" : "cpu only");
    else if (g_p_abandoned || g_exiting) {   /* E1 11-25 (port, review 2): not "no way of reading" */
        g_disabled = 1;
        snprintf(g_disabled_why, sizeof g_disabled_why, "%s", g_p_abandoned ? "the probe was abandoned" : "the game is exiting");
    }
    else if (g_probe_notrun) {   /* E1 11-25 (port): its own reason, not "no way of reading" */
        g_disabled = 1;
        snprintf(g_disabled_why, sizeof g_disabled_why, "%s", g_probe_notrun);
    }
    else { g_disabled = 1; VLOG("[fail] probe: no way of reading a thread's context worked: no sampling this session\n"); }
    g_st_tell = tell;
    if (!g_disabled) {   /* R423 (port, review 1): each reason of its own; the wake and FPSCR verdicts decide too */
        const char *no = g_p_abandoned ? "the probe was abandoned"
                       : g_exiting ? "the game is exiting"
                       : g_probe_notrun ? (const char *)g_probe_notrun   /* E1 11-25 (port): a cap hit after a read worked */
                       : !tell ? "waiting threads cannot be told apart after a suspend"
                       : g_wake_lost ? "a wake that came while its waiter was suspended was lost"
                       : g_wake_other[0] ? "a mutex / LwMutex / event flag wait woken while suspended fails, and the port's callers do not retry it"
                       : g_wake_spent ? "a semaphore wait woken while suspended fails with its count spent: dpl_region, dpl_tick, dpl_shaders would wait again for a wake already given"   /* (< 160: g_disabled_why) */
                       : !g_wake_done ? "the wake test could not run (a round did not)"
                       : g_fp_changed ? "a VM suspend / resume changed FPSCR (the guest threads' x86 float mode)" : NULL;
        if (no) {
            g_disabled = 1;
            snprintf(g_disabled_why, sizeof g_disabled_why, "%s", no);
            VLOG("[fail] %s: no sampling this session\n", no);
        }
    }
}

/* r415 (port): a slot is dropped - by the sampler only (never inside a hold). While sampling, the end of a thread that
 * was alive stops the run when it is critical (the job workers, the guest thread, the region and render threads) or
 * when it ended without being deleted (r353's dpl_par2), unless it is made again by design (transient) */
static volatile int g_stop, g_stop_slot = -1, g_stop_code;
/* R423 (port): STOP_MODE0 / STOP_MIXER (a layout the profiler must not run under) stop the run, not the session; so
 * does STOP_STALL now (a load or a movie waits that long too: review 1). The others from STOP_WATCHDOG on are alarms. */
enum { STOP_NONE, STOP_USER, STOP_FULL, STOP_TIME, STOP_MODE0, STOP_MIXER, STOP_WATCHDOG, STOP_DIED, STOP_LEAK, STOP_RESUME, STOP_STALL,
       STOP_SLOW, STOP_LOG, STOP_KINDS };
static const char *const k_stop[STOP_KINDS] = { "", "asked", "the buffer is full", "the time limit",
    "DRAW PASSES moved to the game thread (r296)", "MIXER CORE set to 3", "the watchdog resumed a thread",
    "a sampled thread ended", "a suspension was left in place", "a resume failed", "the game's guest threads stopped running",
    "holds over 2 ms", "a line was logged inside a hold" };
static void slot_dead(unsigned i, int why, int code, int quiet)
{
    struct target *const T = &g_t[i];
    char name[24];
    memcpy(name, T->name, sizeof name);
    const SceUID thid = T->thid;
    const int alarm = g_run && T->seen_alive && why != WHY_READS && (T->critical || (why == WHY_ENDED && !T->transient));
    T->why = (uint8_t)why; T->last_err = (uint32_t)code;
    __atomic_store_n(&T->st, ST_DEAD, __ATOMIC_RELEASE);
    if (alarm) {
        if (!g_stop) { g_stop = STOP_DIED; g_stop_slot = (int)i; g_stop_code = code; }
        VLOG("[fail] %s (thread %08X) %s while sampled (%s 0x%08X): sampling stops\n", name, (unsigned)thid, k_why[why],
             why == WHY_ENDED ? "exit" : "code", (unsigned)code);
    } else if (!quiet) VLOG("%s (thread %08X) %s (0x%08X): no longer sampled\n", name, (unsigned)thid, k_why[why], (unsigned)code);
}
/* a target found suspended with no hold of ours: a suspension was left in place - resumed, no more sampling
 * R423 (port, reviews 0 + 1): only when the profiler's last suspension that took hold was of this thread (it is ours:
 * resumed until the kernel says it is not suspended, 8 times at most). One the profiler did not make (the system, a
 * debugger) is left alone, and the thread is not sampled while it lasts (a few lines, then quiet). */
static SceUID g_last_susp_thid = -1;         /* the thread of the sampler's last suspend that took hold */
static void leak_found(unsigned i, unsigned status)
{
    struct target *const T = &g_t[i];
    if (T->thid != g_last_susp_thid || never_why(T)) {   /* R449 (port, 11-17): a never-sampled thread's is never ours */
        static unsigned told;
        if (told < 8u) {
            ++told;
            VLOG("[fail] %s (thread %08X) is suspended (status 0x%X), not by the profiler: left alone, not sampled while it lasts\n",
                 T->name, (unsigned)T->thid, status);
        }
        return;
    }
    int r = 0, n = 0;
    while (n < 8) { r = sceKernelResumeThreadForVM(T->thid); ++n; if (r < 0) break; }
    g_disabled = 1;
    snprintf(g_disabled_why, sizeof g_disabled_why, "a suspension was left in place");
    if (g_run && !g_stop) { g_stop = STOP_LEAK; g_stop_slot = (int)i; g_stop_code = r; }
    VLOG("[fail] %s (thread %08X) was found suspended (status 0x%X) with no hold of ours: resumed it (%d calls, last 0x%08X)\n",
         T->name, (unsigned)T->thid, status, n, (unsigned)r);
}
/* r415 (port): the slots' identity, once a second and when sampling starts (never inside a hold): a deleted, ended,
 * foreign or reused id is dropped; a thread found suspended is resumed (R423: if ours, leak_found). While sampling,
 * also the stall check: the guest threads' run clocks unchanged for 3 checks stop the run (the file then shows where
 * every thread was; R423: the session goes on - a load or a movie can wait that long). */
static uint64_t g_stall_clocks;
static unsigned g_stall_n;
static void resolve_targets(int at_start)
{
    if (__atomic_load_n(&g_tok, __ATOMIC_ACQUIRE)) return;
    char gone[256];
    int m = 0;
    gone[0] = 0;
    uint64_t clocks = 0;
    unsigned nfib = 0;
    const unsigned nt = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < nt; ++i) {
        struct target *const T = &g_t[i];
        if (__atomic_load_n(&T->st, __ATOMIC_ACQUIRE) != ST_LIVE) continue;
        SceKernelThreadInfo ti;
        const int q = status_of(T->thid, &ti);
        int why = WHY_NONE, code = q;
        if (q < 0) why = WHY_GONE;
        else if (g_pid && ti.processId != g_pid) why = WHY_FOREIGN;
        else if (strncmp(ti.name, T->kname, sizeof T->kname - 1) || ti.entry != T->entry || (T->stack_lo && (uintptr_t)ti.stack != T->stack_lo)) why = WHY_REUSED;
        else if (has_ended(&ti, T->started)) { why = WHY_ENDED; code = ti.exitStatus; }
        else if (ti.status & TS_ENDED) continue;     /* not started yet */
        else T->started = 1;
        if (why) {
            if (at_start && m < (int)sizeof gone - 64)
                m += snprintf(gone + m, sizeof gone - (size_t)m, "%s%s %s (0x%08X)", m ? ", " : "", T->name, k_why[why], (unsigned)code);
            slot_dead(i, why, code, at_start || !g_run);
            continue;
        }
        if (ti.status & TS_SUSPENDED) { leak_found(i, ti.status); continue; }
        if (g_run || at_start) T->seen_alive = 1;
        if (T->cls == CLS_FIBER || T->cls == CLS_MAIN) { clocks += ti.runClocks; ++nfib; }
    }
    if (at_start) {
        register_missed_fibers();
        if (m) VLOG("not sampled, ended before the start: %s\n", gone);
        g_stall_clocks = clocks; g_stall_n = 0;
    } else if (g_run && nfib) {
        if (clocks != g_stall_clocks) { g_stall_clocks = clocks; g_stall_n = 0; }
        else if (++g_stall_n >= 3 && !g_stop) {
            g_stop = STOP_STALL;
            VLOG("[fail] the game's guest threads (%u) have not run for 3 s: this run stops (a new one can start)\n", nfib);
        }
    }
    map_ctxs();
}
/* r415 (port): every slot's state when a run stops on an alarm (where every thread waits, on what) */
static void dump_states(void)
{
    const unsigned nt = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < nt; ++i) {
        const struct target *const T = &g_t[i];
        const int st = __atomic_load_n(&T->st, __ATOMIC_ACQUIRE);
        if (st == ST_DEAD) { VLOG("  %-16s thread %08X %s (0x%08X)\n", T->name, (unsigned)T->thid, k_why[T->why], (unsigned)T->last_err); continue; }
        if (st != ST_LIVE) continue;
        SceKernelThreadInfo ti;
        const int q = status_of(T->thid, &ti);
        if (q < 0) { VLOG("  %-16s thread %08X: no thread info (0x%08X)\n", T->name, (unsigned)T->thid, (unsigned)q); continue; }
        char sn[40] = "";
        if ((ti.status & TS_WAITING) && ti.waitId > 0) {
            SceKernelSemaInfo si;
            memset(&si, 0, sizeof si); si.size = sizeof si;
            if (sceKernelGetSemaInfo(ti.waitId, &si) >= 0) { si.name[sizeof si.name - 1] = 0; snprintf(sn, sizeof sn, " \"%s\"", si.name); }
        }
        VLOG("  %-16s thread %08X status 0x%X wait type 0x%X on %08X%s; last pc %08X%s%s\n", T->name, (unsigned)T->thid, (unsigned)ti.status,
             (unsigned)ti.waitType, (unsigned)ti.waitId, sn, (unsigned)T->last_pc, guarded(T) ? " (not sampled)" : "", (T->cls == CLS_FIBER || T->cls == CLS_MAIN) && fiber_holds(T) ? " (holds the baton)" : "");
    }
}

/* R467 (port, 12-16, ADD96 BA83): the write's numbers for stop_run's proof line (wall time from the open to the close, the
 * 64 KB chunks and the longest one, in us) */
struct wstat { uint64_t wall; uint32_t chunks, longest; };
static void write_file(int why, struct wstat *ws)
{
    const uint64_t w0 = sceKernelGetProcessTimeWide();
    ws->wall = 0; ws->chunks = 0; ws->longest = 0;
    SceUID fd = sceIoOpen("ux0:data/DPLVita/vmprof.bin", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { ws->wall = sceKernelGetProcessTimeWide() - w0; VLOG("[fail] cannot write ux0:data/DPLVita/vmprof.bin (0x%08X)\n", (unsigned)fd); return; }
    uint32_t hd[16] = { 0 };
    memcpy(hd, "DPLVMP1", 8);
    hd[2] = 3; hd[3] = g_wn; hd[4] = 0; hd[5] = (uint32_t)(uintptr_t)&dpl_vmprof_target;   /* the anchor: its ELF address gives the load offset */
    hd[6] = g_nt; hd[7] = 0; hd[8] = MAX_TARGETS;          /* v3: hd[3] = words of records, hd[7] = 0 (variable length) */
    hd[9] = g_n; hd[10] = (uint32_t)g_run_us;              /* samples; the sampling's length in us (the real rate) */
    hd[4] = (uint32_t)g_hz;                                /* r415 (port): the rate used (default 250) */
    /* r415 (port): words 11-15 (zero before; tools/vmprof.py does not read them): the stop reason (STOP_*), this run's
     * watchdog resumes, longest hold (us), holds let go, refused log lines */
    hd[11] = (uint32_t)why; hd[12] = g_wd_fires - g_fires0; hd[13] = g_max_hold; hd[14] = g_letgo_total; hd[15] = g_log_refused - g_refused0;
    sceIoWrite(fd, hd, sizeof hd);
    char names[MAX_TARGETS][24];
    memset(names, 0, sizeof names);
    for (unsigned i = 0; i < g_nt; ++i) memcpy(names[i], g_t[i].name, 24);
    sceIoWrite(fd, names, sizeof names);
    const uint8_t *p = (const uint8_t *)g_buf;
    for (uint32_t left = g_wn * 4u; left; ) {
        const uint32_t k = left > 65536u ? 65536u : left;
        const uint64_t c0 = sceKernelGetProcessTimeWide();
        const int wr = sceIoWrite(fd, p, k);
        const uint64_t cu = sceKernelGetProcessTimeWide() - c0;
        ++ws->chunks; if (cu > ws->longest) ws->longest = cu > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)cu;
        if (wr != (int)k) { VLOG("[fail] short write to vmprof.bin\n"); break; }
        p += k; left -= k;
        if (left) sceKernelDelayThread(1000);   /* R467 (BA83): core 3's other threads get a turn between the chunks */
    }
    sceIoClose(fd);
    ws->wall = sceKernelGetProcessTimeWide() - w0;
    VLOG("wrote %u samples (%u KB) to ux0:data/DPLVita/vmprof.bin (%u threads, %.1f s)\n", g_n, g_wn / 256u, g_nt, g_run_us / 1e6);
    for (unsigned i = 0; i < g_nt; ++i) {
        const int st = __atomic_load_n(&g_t[i].st, __ATOMIC_ACQUIRE);
        VLOG("  %-16s %6u samples, %u failed reads (last 0x%08X)%s%s; held up to %u us, let go %u\n", g_t[i].name, g_t[i].samples, g_t[i].fails,
             (unsigned)g_t[i].last_err, st == ST_DEAD ? " (dropped)" : "",
             st != ST_LIVE ? "" : guarded(&g_t[i]) ? (g_t[i].cls == CLS_GPU ? " (not sampled: GPU driver)"   /* R449 (port, 11-17) */
                                                      : g_t[i].cls == CLS_IO ? " (not sampled: I/O)" : g_t[i].cls == CLS_HANDOFF ? " (not sampled: job worker)"
                                                      : " (not sampled: hand-off / baton waits not retried)") : g_t[i].skip ? " (skipped)" : "",
             (unsigned)g_t[i].max_hold, (unsigned)g_t[i].letgo);
    }
}
/* the control file: -1 none, else 0 / 1. r297: "1 skip=NAME[,NAME...]" leaves those threads out of the sampling (the
 * r296 freeze bisect: DRAW PASSES on the game thread froze only with the profiler on); "1" alone samples them all
 * r415 (port): "1 workers" also samples the job workers - only in a build whose dpl_ho_wait survives a failed wait
 * R423 (port, review 1): "workers" counts only as a word of its own (a skip= list holding it does not) */
static int read_ctl(void)
{
    SceUID fd = sceIoOpen("ux0:data/DPLVita/vmprof_ctl.txt", SCE_O_RDONLY, 0);
    if (fd < 0) return -1;
    char b[160];
    const int n = sceIoRead(fd, b, sizeof b - 1);
    sceIoClose(fd);
    if (n < 1) return -1;
    b[n] = 0;
    const char *s = strstr(b, "skip=");
    char skip[128] = "";
    if (s) { snprintf(skip, sizeof skip, "%s", s + 5); skip[strcspn(skip, " \r\n")] = 0; }
    if (strcmp(skip, g_skip)) {
        snprintf(g_skip, sizeof g_skip, "%s", skip);
        for (unsigned i = 0; i < g_nt; ++i) g_t[i].skip = skip_match(g_t[i].name);
        VLOG("control file: %s\n", g_skip[0] ? g_skip : "every thread sampled");
    }
    int wk = 0;
    for (const char *p = b; *p; ) {
        p += strspn(p, " \t\r\n");
        const size_t len = strcspn(p, " \t\r\n");
        if (len == 7 && !strncmp(p, "workers", 7)) wk = 1;
        p += len;
    }
    if (wk != g_workers_opt) {
        g_workers_opt = wk;
        if (wk && !ho_retry())
            VLOG("[fail] control file: \"workers\", but a failed hand-off wait is not retried here (%s): the job workers stay unsampled\n",
                 !dpl_ho_wait_err ? "no R416 dpl_ho_wait_err in this build" : "the probe's semaphore woken while suspended returned a fatal code");
        else VLOG("control file: the job workers %s\n", wk ? "are sampled" : "are not sampled");
    }
    return b[0] == '1';
}

/* r415 (port): one target's sample. Between the suspend and the resume only the thread manager's calls, the register
 * read and plain loads / one memcpy run: no lock, log, allocation or port call. R423 (port): and the guest frames'
 * page-table reads (gm32: plain loads, never a fault). */
static uint32_t g_stk[SCAN_BYTES / 4u];      /* the stack copy taken while the thread is held */
static uint32_t g_gf[MAX_GFRAMES];           /* R423 (port): the guest frames, walked while the thread is held */
static void rec_code(unsigned i, uint32_t code)   /* a kind 2 record */
{
    uint32_t *const rec = g_buf + g_wn;
    rec[0] = i | 2u << 16; rec[1] = code;
    g_wn += 2; ++g_n; ++g_t[i].samples;
    g_t[i].last_pc = g_t[i].last_sp = 0;     /* tools/vmprof.py's kind 1 repeats the slot's last record: none follows this */
}
static void suspend_failed(unsigned i, int r)
{
    struct target *const T = &g_t[i];
    const SceUID t = T->thid;
    /* R423 (port): suspended by someone else - left alone (leak_found), not dropped */
    if (r == E_THREAD_SUSPENDED && t != g_last_susp_thid) { leak_found(i, TS_SUSPENDED); rec_code(i, (uint32_t)r); return; }
    VLOG("[fail] %s cannot be suspended (0x%08X): dropped\n", T->name, (unsigned)r);
    {   /* r360: why - the thread's kernel state as the kernel reports it now */
        SceKernelThreadInfo ti;
        const int q = status_of(t, &ti);
        if (q < 0) VLOG("  %s thid %08X: no thread info (0x%08X): a stale or foreign id\n", T->name, (unsigned)t, (unsigned)q);
        else VLOG("  %s thid %08X: attr %08X status %08X priority %d (init %d) affinity %08X (init %08X) stack %08X+%X\n",
                  T->name, (unsigned)t, (unsigned)ti.attr, (unsigned)ti.status, ti.currentPriority, ti.initPriority,
                  (unsigned)ti.currentCpuAffinityMask, (unsigned)ti.initCpuAffinityMask, (unsigned)(uintptr_t)ti.stack,
                  (unsigned)ti.stackSize);
    }
    if (r == E_THREAD_SUSPENDED) { leak_found(i, TS_SUSPENDED); }
    slot_dead(i, r == E_DORMANT ? WHY_ENDED : r == E_UNKNOWN_THREAD ? WHY_GONE : WHY_SUSPEND, r, 1);
}
static void sample_one(unsigned i)
{
    struct target *const T = &g_t[i];
    if (never_why(T)) return;                /* R449 (port, 11-17): never suspended (the pass skips them already: guarded) */
    const SceUID t = T->thid;
    const int fiber = T->cls == CLS_FIBER || T->cls == CLS_MAIN;
    const int locker = fiber || T->cls == CLS_HANDOFF;     /* the threads that take the registered spin locks */
    SceKernelThreadInfo ti;
    /* a. a guest fiber without the baton is parked (or parking) in fiber_park's sceKernelWaitSema: not touched */
    if (fiber && !fiber_holds(T)) { rec_code(i, 1); return; }
    vm_cpu_regs_t sc, *cpu; vm_vfp_regs_t *vfp;
    buffers(g_bufkind, &sc, NULL, &cpu, &vfp);   /* R423 (port, review 1): the probe's choice of buffer, cleared before the hold */
    (void)vfp;
    /* b. the kernel's state before the suspend: a thread in a wait (or neither running nor ready) is not suspended;
     * c. a registered spin lock held: its holder may be this thread; d. the suspend, owned by a token.
     * R423 (port, reviews 0 + 1: the gap): the token and the clock are taken before the state read, so only the read's
     * return, these checks and the suspend call's entry lie between the read and the suspend (r415 also had
     * susp_begin's clock read there); the classification and its logging wait until the token is given back. */
    uint32_t t0;
    const uint32_t tok = susp_begin(t, &t0);
    int q = status_of(t, &ti);
    const int go = q >= 0 && !(ti.status & (TS_SUSPENDED | TS_ENDED | TS_WAITING | TS_STAGNANT)) && (ti.status & TS_RUNNABLE)
                && !(locker && spin_held()) && !__atomic_load_n(&g_exiting, __ATOMIC_SEQ_CST);
    int r = 0;
    if (go) { g_samp_holds = 1; r = sceKernelSuspendThreadForVM(t); }
    __atomic_store_n(&g_tok_done, tok, __ATOMIC_RELEASE);
    if (!go || r < 0) {
        g_samp_holds = 0;
        if (!susp_end(tok, t, 0, NULL) && !g_stop) { g_stop = STOP_WATCHDOG; g_stop_slot = (int)i; }   /* R423 (review 0): the watchdog took it */
        if (go) { T->seen_alive = 1; T->started = 1; suspend_failed(i, r); return; }
        if (__atomic_load_n(&g_exiting, __ATOMIC_SEQ_CST)) return;
        if (q < 0) { slot_dead(i, WHY_GONE, q, 0); return; }
        if (ti.status & TS_SUSPENDED) { leak_found(i, ti.status); return; }
        if (has_ended(&ti, T->started)) { slot_dead(i, WHY_ENDED, ti.exitStatus, 0); return; }
        if (ti.status & TS_ENDED) { rec_code(i, 1); return; }   /* not started yet */
        T->seen_alive = 1; T->started = 1;
        rec_code(i, (ti.status & (TS_WAITING | TS_STAGNANT)) || !(ti.status & TS_RUNNABLE) ? 1u : 4u);   /* 4: a spin word held */
        return;
    }
    T->seen_alive = 1; T->started = 1;
    g_last_susp_thid = t;                    /* R423: this suspension is ours (leak_found) */
    const int extra = r > 1 ? r - 1 : 0;     /* a count above 1: it was suspended already (a suspension left in place) */
    /* e. the state while suspended: exact for the whole hold (a stopped thread cannot start a wait or take a lock) */
    q = status_of(t, &ti);
    int keep = q >= 0 && (ti.status & TS_SUSPENDED) && !(ti.status & (TS_WAITING | TS_ENDED | TS_STAGNANT));
    uint32_t why = keep ? 0u : (q >= 0 && (ti.status & TS_WAITING)) ? 1u : 3u;
    if (keep && fiber && !fiber_holds(T)) { keep = 0; why = 1; }
    if (keep && locker && spin_held()) { keep = 0; why = 4; }
    if (keep && __atomic_load_n(&g_tok, __ATOMIC_ACQUIRE) != tok) { keep = 0; why = 3; }
    /* f. the read (cpu registers only); h. R423 (port, review 1): whatever the pc (r415 let a pc outside the eboot go
     * with no copy: samples in SceGxm / SceLibKernel lost their chain), while held: the stack copy and the guest frames
     * from the guest context's esp / ebp (r415 walked those after the resume, from a running stack). A repeat - the same
     * place in a system module - takes neither (as before r415). The scan of the copy runs after the resume. */
    uint32_t pc = 0, lr = 0, sp = 0;
    unsigned copied = 0, gn = 0;
    int repeat = 0;
    r = 0;
    if (keep) {
        r = g_fn && cpu ? g_fn(t, cpu, NULL) : (int)0x80022005;
        if (r >= 0) {
            pc = cpu->reg[15]; lr = cpu->reg[14]; sp = cpu->reg[13];
            repeat = pc == T->last_pc && sp == T->last_sp && (pc < g_text_lo || pc >= g_text_hi);
            if (!repeat) {
                if (sp >= T->stack_lo && sp < T->stack_hi && !(sp & 3u)) {
                    const uintptr_t room = T->stack_hi - sp;
                    copied = room < SCAN_BYTES ? (unsigned)room : SCAN_BYTES;
                    memcpy(g_stk, (const void *)(uintptr_t)sp, copied);
                }
                const uint32_t *gc = T->gctx_rt ? (const uint32_t *)(const void *)(&dpl_rt_ctx ? dpl_rt_ctx : NULL) : T->gctx;
                if (gc) gn = guest_frames(gc[4], gc[5], g_gf);
            }
        }
    }
    int rr = 0;
    const int mine = susp_end(tok, t, 1, &rr);
    g_samp_holds = 0;
    /* i. after the resume: the hold's length, then the record */
    const uint32_t held = now32() - t0;
    if (held > T->max_hold) T->max_hold = held;
    if (held > g_max_hold) g_max_hold = held;
    if (extra) {
        for (int k = 0; k < extra && k < 8; ++k) sceKernelResumeThreadForVM(t);
        g_disabled = 1;
        if (!g_stop) { g_stop = STOP_LEAK; g_stop_slot = (int)i; g_stop_code = extra; }
        VLOG("[fail] %s (thread %08X): the suspend returned %d (suspended already): resumed it %d more times\n", T->name, (unsigned)t, extra + 1, extra);
    }
    if (held > 2000u && ++g_slow >= 8u && !g_stop) { g_stop = STOP_SLOW; g_stop_slot = (int)i; }
    if (rr < 0 && rr != E_NOT_SUSPENDED && !g_stop) { g_stop = STOP_RESUME; g_stop_slot = (int)i; g_stop_code = rr; }
    if (!mine) {
        rec_code(i, (uint32_t)E_WATCHDOG);
        ++T->fails; T->last_err = (uint32_t)E_WATCHDOG;
        if (!g_stop) { g_stop = STOP_WATCHDOG; g_stop_slot = (int)i; }
        return;
    }
    if (!keep) { ++T->letgo; ++g_letgo_total; rec_code(i, why); return; }
    if (r < 0) {
        rec_code(i, (uint32_t)r);            /* a failed read: tools/vmprof.py's "(no context ...)" */
        ++T->fails; T->last_err = (uint32_t)r;
        if (++T->fails_row >= DROP_AFTER) {
            VLOG("[fail] %s: %u context reads failed in a row (0x%08X): dropped\n", T->name, DROP_AFTER, (unsigned)r);
            slot_dead(i, WHY_READS, r, 1);
        }
        return;
    }
    if (repeat) {                            /* the same place in a system module: a repeat */
        g_buf[g_wn] = i | 1u << 16;
        g_wn += 1; ++g_n; ++T->samples;
        T->fails_row = 0;
        return;
    }
    uint32_t *const rec = g_buf + g_wn;
    unsigned n = 0;
    for (unsigned k = 0; k < copied / 4u && n < MAX_CANDS; ++k) {   /* odd words pointing into the eboot's code */
        const uint32_t v = g_stk[k];
        if ((v & 1u) && v - 1u >= g_text_lo && v - 1u < g_text_hi) rec[3 + n++] = v;
    }
    rec[0] = i | n << 8; rec[1] = pc; rec[2] = lr;
    g_wn += 3 + n;
    if (gn) {                                /* r295: the guest frames (R423: walked while held) */
        g_buf[g_wn] = i | gn << 8 | 4u << 16;
        memcpy(g_buf + g_wn + 1, g_gf, gn * 4u);
        g_wn += 1 + gn;
    }
    T->last_pc = pc; T->last_sp = sp;
    T->fails_row = 0;
    ++g_n; ++T->samples;
}
/* r415 (port): the end of a run - by the menu / control file, the buffer, the time limit or an alarm (then no more
 * sampling this session) */
static uint32_t g_hoerr0;                    /* R423 (port): dpl_ho_wait_errors at the run's start */
static void stop_run(int why)
{
    g_run_us = sceKernelGetProcessTimeWide() - g_run_t0;
    release_stray();
    resolve_targets(0);                      /* the deaths seen last; a suspension left in place is resumed here */
    if (why < STOP_WATCHDOG && g_stop >= STOP_WATCHDOG) why = g_stop;
    g_run = 0; g_want = 0; dpl_vmprof_on = 0;
    wd_report();
    if (why == STOP_FULL) VLOG("buffer full\n");
    const int alarm = why >= STOP_WATCHDOG && why != STOP_STALL;   /* R423 (port, review 1): a stall ends the run only */
    if (alarm || why == STOP_STALL) {
        const int s = g_stop_slot;
        VLOG("[fail] sampling stops: %s (%s, code 0x%08X)\n", k_stop[why], s >= 0 && s < MAX_TARGETS ? g_t[s].name : "-", (unsigned)g_stop_code);
        dump_states();
    }
    /* R467 (port, 12-16, ADD96 BA83): the write runs at the bottom user priority. A slow card write shows as seconds of this
     * thread's run clock on core 3 (R457 B9 1338 ms a frame, R466 D1 419.8 - both just before "wrote"); at 65 that starved
     * dpl_par (the vehicle job's 2 s watchdog both times). At 191 every game thread on core 3 runs first. No suspension may be
     * held here: release_stray above gave back any token, resolve_targets(0) resumed any suspension left in place. */
    {
        const uint32_t tk = __atomic_load_n(&g_tok, __ATOMIC_ACQUIRE);
        if (tk || g_samp_holds) {
            VLOG("[fail] the file write: a hold was still marked (token %08X, holds %d): given back first\n", (unsigned)tk, (int)g_samp_holds);
            release_stray(); g_samp_holds = 0;
        }
    }
    const int pr_was = sceKernelGetThreadCurrentPriority();
    const int pr_back = pr_was >= 64 && pr_was <= 191 ? pr_was : 65;   /* the sampler is made at 65 (make_sampler) */
    const int pr_low = sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 191);
    if (pr_low < 0) VLOG("[fail] the file write: priority 191 refused (0x%08X): written at %d\n", (unsigned)pr_low, pr_was);
    struct wstat ws;
    write_file(why, &ws);
    const int pr_up = sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, pr_back);
    if (pr_up < 0) VLOG("[fail] the file write: priority back to %d refused (0x%08X)\n", pr_back, (unsigned)pr_up);
    VLOG("file write at priority %d: %.1f ms from open to close, %u chunks of 64 KB, longest %.1f ms; priority back to %d%s\n",
         pr_low < 0 ? pr_was : 191, ws.wall / 1e3, (unsigned)ws.chunks, ws.longest / 1e3, pr_up < 0 ? pr_was : pr_back, pr_up < 0 ? " ([fail] see above)" : "");
    free(g_buf); g_buf = NULL;
    VLOG("sampling stopped (%s) after %.1f s: %u holds let go, longest hold %u us, %u over 2 ms, %u log lines refused, %u watchdog resumes\n",
         k_stop[why], g_run_us / 1e6, (unsigned)g_letgo_total, (unsigned)g_max_hold, (unsigned)g_slow,
         (unsigned)(g_log_refused - g_refused0), (unsigned)(g_wd_fires - g_fires0));
    if (&dpl_ho_wait_errors) {   /* R423 (port): what the run cost the hand-off waits (R416 retries; a [fail] line when any) */
        const uint32_t he = dpl_ho_wait_errors - g_hoerr0;
        if (he) VLOG("[fail] %u hand-off wait errors were retried during the run (R416's dpl_ho_wait / fiber_park)\n", (unsigned)he);
        else VLOG("  no hand-off wait errors during the run\n");
    }
    if (alarm) {
        g_disabled = 1;
        snprintf(g_disabled_why, sizeof g_disabled_why, "sampling stopped: %s", k_stop[why]);
        VLOG("[fail] no more sampling this session (%s)\n", k_stop[why]);
    }
}
/* R423 (port, reviews 0 + 1): layouts the profiler does not run under - a start is refused (the session goes on; set
 * the row and start again) and a run stops when one appears: DRAW PASSES on the game thread (r296: profiler on +
 * rgmode 0 froze twice, GXM DRIVER 0x805B0017), MIXER CORE 3 (dpl_mix0, priority 64, would preempt the sampler at 65
 * inside its holds: 1-9 ms bursts) */
extern int dpl_offload_mode(void) __attribute__((weak));
extern int dpl_mix_core __attribute__((weak));
static int layout_refused(void)
{
    if (dpl_offload_mode && dpl_offload_mode() == 0) return STOP_MODE0;
    if (&dpl_mix_core && dpl_mix_core == 3) return STOP_MIXER;
    return STOP_NONE;
}
static int sampler(SceSize args, void *argp)
{
    (void)args; (void)argp;
    const char *e = getenv("DPL_VMPROF_HZ");
    g_hz = e && atoi(e) > 0 ? atoi(e) : 250;             /* r415 (port): 250 by default (was 1000), at most 1000 */
    if (g_hz > 1000) g_hz = 1000;
    e = getenv("DPL_VMPROF_SECS");                       /* r415 (port): each run stops by itself (default 20 s, at most 600) */
    g_secs = e && atoi(e) > 0 ? atoi(e) : 20;
    if (g_secs > 600) g_secs = 600;
    const uint64_t period = 1000000u / (uint64_t)g_hz;
    uint64_t next_ctl = 0;
    /* r415 (port): g_fires0 / g_refused0 are set at each run start */
    for (;;) {
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (now >= next_ctl) {
            next_ctl = now + 1000000u;
            /* r332: only a CHANGE of the file's value acts - a stale "0" left from an earlier session stopped every
             * menu start after a second (10-27) */
            static int last_c = -2;
            const int c = read_ctl();
            if (c >= 0 && c != last_c && !(last_c == -2 && c == 0)) { g_want = c; dpl_vmprof_on = c; }   /* "1" at boot still starts */
            last_c = c;
            resolve_targets(0);                          /* r415 (port): the ids, once a second (and the stall check) */
            if (g_run && !g_stop && layout_refused() == STOP_MIXER) {   /* R423: MIXER CORE, once a second */
                g_stop = STOP_MIXER;
                VLOG("[fail] MIXER CORE set to 3: the mixer would preempt the sampler's holds there: this run stops\n");
            }
        }
        wd_report();
        if (__atomic_load_n(&g_exiting, __ATOMIC_SEQ_CST)) { sceKernelDelayThread(100000); continue; }   /* R423: exiting */
        if (g_want && !g_run) {
            {   /* R423 (port): the layouts it does not run under refuse the start (not the session), before the probe */
                const int lay = layout_refused();
                if (lay) {
                    g_want = 0; dpl_vmprof_on = 0;
                    VLOG("[fail] sampling not started: %s\n", lay == STOP_MODE0
                         ? "DRAW PASSES run on the game thread (mode 0) - r296 froze twice profiling that way; pick another DRAW PASSES mode and start again"
                         : "MIXER CORE is 3 - the mixer (priority 64) would preempt the sampler's holds there; pick core 1 or 2 and start again");
                    continue;
                }
            }
            if (!g_probed) run_probe();
            if (g_disabled) { g_want = 0; dpl_vmprof_on = 0; VLOG("[fail] no sampling this session (%s)\n", g_disabled_why); continue; }
            if (!g_buf) {   /* r293: the largest buffer the heap gives (freed after the write) */
                static const unsigned mb[] = { 16, 12, 8, 4 };
                for (unsigned k = 0; k < sizeof mb / sizeof mb[0] && !g_buf; ++k) {
                    g_buf = malloc((size_t)mb[k] << 20);
                    g_buf_mb = mb[k];
                }
                g_cap = (g_buf_mb << 20) / 4u;
            }
            if (!g_buf) { VLOG("[fail] no memory for the sample buffer\n"); g_want = 0; dpl_vmprof_on = 0; continue; }
            g_n = g_wn = 0;
            for (unsigned i = 0; i < MAX_TARGETS; ++i) {
                g_t[i].samples = 0; g_t[i].fails = 0; g_t[i].fails_row = 0; g_t[i].last_err = 0; g_t[i].last_pc = g_t[i].last_sp = 0;
                g_t[i].seen_alive = 0; g_t[i].letgo = 0; g_t[i].max_hold = 0;
            }
            g_text_lo = (uintptr_t)_init & ~(uintptr_t)1;
            g_text_hi = ((uintptr_t)_fini & ~(uintptr_t)1) + 0x1000u;
            g_with_vfp = 0;                                       /* r293: the cpu registers are all a sample needs */
            /* r415 (port): a clean run state, then every id checked before the first suspend */
            g_stop = 0; g_stop_slot = -1; g_stop_code = 0; g_slow = 0; g_letgo_total = 0; g_max_hold = 0;
            g_fires0 = g_wd_fires; g_refused0 = g_log_refused;
            g_hoerr0 = &dpl_ho_wait_errors ? dpl_ho_wait_errors : 0u;
            resolve_targets(1);
            if (g_disabled) { free(g_buf); g_buf = NULL; g_want = 0; dpl_vmprof_on = 0; VLOG("[fail] no sampling this session (%s)\n", g_disabled_why); continue; }
            g_w_limit_us = 20000;
            g_w_desc = "sample: suspend, state and register reads";
            g_run_t0 = sceKernelGetProcessTimeWide();
            g_run = 1;
            unsigned ns = 0;
            char guard[160] = "", never[160] = "";   /* R449 (port, 11-17): never: the never-sampled classes, a line of their own */
            int gm = 0, nm = 0;
            const unsigned nt = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
            for (unsigned i = 0; i < nt; ++i) {
                if (__atomic_load_n(&g_t[i].st, __ATOMIC_ACQUIRE) != ST_LIVE) continue;
                const char *const nw = never_why(&g_t[i]);
                if (nw) { if (nm < (int)sizeof never - 40) nm += snprintf(never + nm, sizeof never - (size_t)nm, "%s%s (%s)", nm ? ", " : "", g_t[i].name, nw); }
                else if (guarded(&g_t[i])) { if (gm < (int)sizeof guard - 32) gm += snprintf(guard + gm, sizeof guard - (size_t)gm, "%s%s", gm ? ", " : "", g_t[i].name); }
                else if (!g_t[i].skip) ++ns;
            }
            VLOG("sampling %u threads at %d Hz, %u MB buffer, stack scan %u bytes\n", ns, g_hz, g_buf_mb, SCAN_BYTES);
            VLOG("  stops by itself after %d s; threads in a wait are never suspended; %s\n", g_secs, g_wake_line);
            if (nm) VLOG("  never sampled: %s\n", never);
            if (gm) VLOG("  not sampled: %s (%s)\n", guard, !dpl_ho_wait_err
                         ? "no R416 retry of a failed hand-off wait in this build: the guest fibers, the guest thread and the job workers"
                         : g_wake_fatal ? "a semaphore wait woken while suspended returned a code R416 takes for a deleted semaphore: the guest fibers, the guest thread and the job workers"
                         : "the job workers until the control file says \"workers\"");
            VLOG("  spin words: %u registered%s\n", spin_words(), g_sw_lost ? " ([fail] some past the limit were not kept)" : "");
        }
        if (g_run) {
            int why = STOP_NONE;
            if (g_stop) why = g_stop;
            else if (!g_want) why = STOP_USER;
            else if (g_wn + 5u + MAX_CANDS + MAX_GFRAMES > g_cap) why = STOP_FULL;
            else if (now > g_run_t0 && now - g_run_t0 >= (uint64_t)g_secs * 1000000u) why = STOP_TIME;   /* (`now` is older on the first pass) */
            if (why) stop_run(why);
        }
        if (!g_run) { sceKernelDelayThread(100000); continue; }
        {   /* r294: the marks (the time once a second, the DRAW PASSES mode when it changes) */
            static uint32_t next_tick_ms;
            static int last_mode;
            const uint32_t ms = now > g_run_t0 ? (uint32_t)((now - g_run_t0) / 1000u) : 0u;   /* r297: `now` is from before the start
                                                                                                  * on the run's first pass (r296: a huge first mark, no ticks) */
            const int mode = dpl_offload_mode ? dpl_offload_mode() : -1;
            if (mode == 0 && !g_stop) {          /* R423 (port, reviews 0 + 1): no pass samples under mode 0 */
                g_stop = STOP_MODE0;
                VLOG("[fail] DRAW PASSES moved to the game thread (mode 0): r296 froze twice profiling that way: this run stops\n");
            }
            if (g_n == 0) { next_tick_ms = 0; last_mode = mode - 1; }   /* a new run: both marks at once */
            for (int m = 0; m < 2; ++m) {
                const int due = m == 0 ? ms >= next_tick_ms : mode != last_mode;
                if (!due || g_wn + 4u > g_cap) continue;
                g_buf[g_wn] = 0xFFu | 3u << 8 | 3u << 16;
                g_buf[g_wn + 1] = ms; g_buf[g_wn + 2] = (uint32_t)m; g_buf[g_wn + 3] = m == 0 ? ms / 1000u : (uint32_t)mode;
                g_wn += 4;
                if (m == 0) next_tick_ms = ms - ms % 1000u + 1000u;   /* r415 (port): map_ctxs runs in resolve_targets now */
                else last_mode = mode;
            }
        }
        const unsigned nt = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
        const SceUID self = sceKernelGetThreadId();
        for (unsigned i = 0; i < nt && !g_stop && !g_exiting && g_wn + 5u + MAX_CANDS + MAX_GFRAMES <= g_cap; ++i) {
            const struct target *const T = &g_t[i];
            if (__atomic_load_n(&T->st, __ATOMIC_ACQUIRE) != ST_LIVE || T->skip || T->thid == self || guarded(T)) continue;
            sample_one(i);                                       /* r415 (port) */
        }
        if (!g_stop && g_log_refused != g_refused0) g_stop = STOP_LOG;
        if (!g_stop && g_wd_fires != g_fires0) g_stop = STOP_WATCHDOG;
        /* R423 (port, review 0): every pass sleeps - the rest of its period, at least half a period and 500 us - so a pass
         * that ran over (1000 Hz with many threads, the once-a-second checks) never keeps core 3 busy at priority 65 */
        const uint64_t spent = sceKernelGetProcessTimeWide() - now;
        uint64_t nap = spent < period ? period - spent : 0u;
        if (nap < period / 2u) nap = period / 2u;
        if (nap < 500u) nap = 500u;
        sceKernelDelayThread((SceUInt)nap);
    }
    return 0;
}
/* the menu's row (and dpl_vmprof_on through it): start / stop; the sampler thread is made the first time, or at the
 * first gameplay frame (dpl_vmprof_boot, dpl_menu.c) so the control file works without the menu */
static void make_sampler(void);
void dpl_vmprof_boot(void) { if (g_thread < 0 && g_attr_ok && vm_enabled()) make_sampler(); }   /* r304: only with DPL_VMPROF=1 */
void dpl_vmprof_set(int on)
{
    if (on && !vm_enabled()) {
        static int told;
        if (!told) { told = 1; VLOG("off in normal play (r304): put DPL_VMPROF=1 in env.txt and restart the game to profile\n"); }
        dpl_vmprof_on = 0;
        return;
    }
    if (g_thread < 0 && on) make_sampler();
    g_want = on;
}
/* r415 (port): an orderly exit never leaves a thread suspended
 * R423 (port, review 0): new suspends stop first (g_exiting: the sampler reads it after taking its token and before
 * the suspend, both SEQ_CST, so either it sees the flag or this sees its token), then a hold in progress may end by
 * itself (5 ms at most) before a token still held is taken and its thread resumed (the sampler resumes once more after
 * a suspend whose token it lost). A crash or sceKernelExitProcess does not run this. */
static void vmprof_atexit(void)
{
    __atomic_store_n(&g_exiting, 1, __ATOMIC_SEQ_CST);
    g_want = 0;
    for (int k = 0; k < 10 && __atomic_load_n(&g_tok, __ATOMIC_SEQ_CST); ++k) sceKernelDelayThread(500);
    release_stray();
}
static void make_sampler(void)
{
    {
        extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));
        /* r415 (port): priority 65 (was 0x10000100 - 20): no port thread on its core can stretch a hold now (only a
         * priority-64 one, as the mixer, or the watchdog) */
        g_thread = dpl_cores_create ? dpl_cores_create("dpl_vmprof", sampler, 65, 16 * 1024, 2 /* DPL_ROLE_HELPER: core 3 */)
                                    : sceKernelCreateThread("dpl_vmprof", sampler, 65, 16 * 1024, 0, CORE3, NULL);
        if (g_thread < 0 || sceKernelStartThread(g_thread, 0, NULL) < 0) { VLOG("[fail] the sampler thread (0x%08X)\n", (unsigned)g_thread); g_thread = -1; return; }
        /* the watchdog: above the sampler on its core, so it runs while the sampler is inside a blocked call
         * r415 (port): on core 1 at priority 64 - above the sampler wherever the sampler runs
         * R423 (port, review 1): 64 is the highest a user thread gets, and the mixer dpl_mix0 has it too - on this core
         * with MIXER CORE 1 (the default). Equal priorities do not preempt each other, so a mixer burst (1-9 ms) can
         * delay a watchdog resume by that much: the 20 ms limit is a safety net, not a timing. (Core 2 is the draw
         * core, the frame's limit; MIXER CORE 3 refuses the sampling.) */
        const SceUID wd = sceKernelCreateThread("dpl_vmprof_dog", watchdog, 64, 4096, 0, CORE1, NULL);
        if (wd < 0 || sceKernelStartThread(wd, 0, NULL) < 0) VLOG("[fail] the watchdog thread (0x%08X): a blocking call would not be undone\n", (unsigned)wd);
        atexit(vmprof_atexit);
        VLOG("sampler ready on core 3 (%u threads registered); start: the menu's VM PROFILER or vmprof_ctl.txt = 1\n", g_nt);
    }
}
