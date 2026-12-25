/* xgl_core.c - the GPU layer's start-up, memory, display and scenes (see xgl.h).
 *
 * GXM as vitaGL starts it for this port (vglInitExtended(0x100000, 960, 544, 32 MB, no MSAA) after the renderer's
 * ring sizes): sceGxmVshInitialize with the extended formats, a 32 MB parameter buffer, a display queue of two
 * pending frames behind three 960x544 colour buffers in CDRAM with one D32F+mask+S8 depth-stencil surface, one
 * context (VDM 512 KB, vertex 16 MB, fragment 2 MB rings), a shader patcher with 1 MB of each memory; the rest of
 * free user RAM (less 32 MB, at most 200 MB, uncached) and all free CDRAM as two GPU-mapped heaps. */
#include "xgl.h"
#include <stdlib.h>
#include <stdio.h>
#include <malloc.h>
#include <psp2/appmgr.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr/lw_mutex.h>
#include <psp2/kernel/processmgr.h>          /* gxm28: sceKernelGetProcessTimeWide */

SceGxmContext *gxm_context;                  /* vitaGL's names: dpl_gxd.inc uses them */
SceGxmShaderPatcher *gxm_shader_patcher;
GLuint g_xfb;
uint32_t g_xframe;
/* The renderer's render_thread takes its vitaGL lock around every ring record because vitaGL's heap is not
 * thread-safe and vitaGL's draws allocate from it. Here the heaps have their own lock and only the render thread
 * touches GL state, so the per-record lock is not needed: render_thread reads this (weak) and skips it when set.
 * Switch: 1 (default) no per-record lock; 0 the lock as with vitaGL. The allocators keep their own vgl_lock. */
int xgl_no_lock = 1;
char g_xgl_cache_dir[96];                    /* ux0:data/shader_cache/<title>/v2 (xgl_prog.c) */

/* ---- sizes the renderer sets before vglInitExtended ---- */
static uint32_t g_param_size = 16u << 20, g_vdm_size = 128u << 10, g_vert_size = 2u << 20, g_frag_size = 512u << 10;
void vglSetParamBufferSize(uint32_t size) { g_param_size = size; }
void vglSetVDMBufferSize(uint32_t size) { g_vdm_size = size; }
void vglSetVertexBufferSize(uint32_t size) { g_vert_size = size; }
void vglSetFragmentBufferSize(uint32_t size) { g_frag_size = size; }
static unsigned g_vsync = 1;
void vglWaitVblankStart(GLboolean enable) { g_vsync = enable ? 1u : 0u; }
/* gxm86 MENU FRAME RATE (GPU backend, 12-16; GPU-30, the user's request: heat and battery in menus, not in-game fps). int dpl_menu_fps = 60
 * (the row MENU FRAME RATE, key menufps, 60 / 30; initializer 60 = the row's default). The caller of vglSwapBuffers (the render thread)
 * sets xgl_swap_menu = 1 right before a swap whose frame is a menu frame; vglSwapBuffers takes it (and clears it) into the display queue
 * entry with the frame, so the display queue thread's wait (display_cb) reads THAT frame's flag: 2 vblanks for a menu frame with the row
 * at 30, else as before. A swap whose caller did not set it waits as before. The counts for the 5 s line: xgl_menu_fps_take. */
int dpl_menu_fps = 60;
int xgl_swap_menu;                           /* render thread: set right before vglSwapBuffers, cleared by it */
static unsigned g_mf_n[3], g_mf_waits;      /* swaps: [0] game, [1] menu at 60, [2] menu at 30 (render thread); 2-vblank waits done (display queue thread) */
void xgl_menu_fps_take(unsigned out[4])     /* any thread: the counts since the last take, zeroed */
{
    for (unsigned i = 0; i < 3; ++i) out[i] = __atomic_exchange_n(&g_mf_n[i], 0u, __ATOMIC_RELAXED);
    out[3] = __atomic_exchange_n(&g_mf_waits, 0u, __ATOMIC_RELAXED);
}

/* ---- the two GPU heaps: 0 CDRAM (VGL_MEM_VRAM), 1 RAM (VGL_MEM_RAM) ---- */
static SceClibMspace g_ms[2];
static uint8_t *g_mbase[2], *g_mend[2];
static SceKernelLwMutexWork g_mlock;
static int g_mlock_ok;
static int pool_of(vglMemType type) { return type == VGL_MEM_VRAM ? 0 : type == VGL_MEM_RAM ? 1 : -1; }
static int pool_by_addr(const void *p)
{
    for (int i = 0; i < 2; ++i) if ((const uint8_t *)p >= g_mbase[i] && (const uint8_t *)p < g_mend[i]) return i;
    return -1;
}
static void mlock(void) { if (g_mlock_ok) sceKernelLockLwMutex(&g_mlock, 1, NULL); }
static void munlock(void) { if (g_mlock_ok) sceKernelUnlockLwMutex(&g_mlock, 1); }

/* bytes in use per heap, kept here: sceClibMspaceMallocStats walks every block (0.6 s and more with the vertex
 * cache's thousands - the g003 hitch every 5 s, from the stats line) */
static uint32_t g_mused[2];
/* gxm55: the renderer's RING OVERFLOW TO CDRAM sets xgl_cdram_lent (the CDRAM bytes it holds, freed a few frames on) and
 * xgl_cdram_self around its own allocations. A CDRAM allocation of anyone else that fails while CDRAM is lent prints a
 * [fail] line naming the lent total - the first, then one every 256 - and is counted for the renderer's 5 s line. */
uint32_t xgl_cdram_lent;
int xgl_cdram_self;                          /* gxm58 (Q27): the overflow's own thread id while it allocates (0: none) */
unsigned xgl_cdram_lent_fails;
static void *pool_alloc(int i, uint32_t align, uint32_t size)
{
    if (i < 0 || !g_ms[i]) return NULL;
    mlock();
    void *p = sceClibMspaceMemalign(g_ms[i], align < 8 ? 8 : align, size);
    if (p) g_mused[i] += sceClibMspaceMallocUsableSize(p);
    munlock();
    if (!p && i == 0 && xgl_cdram_lent && xgl_cdram_self != (int)sceKernelGetThreadId()) {   /* gxm58 (Q27): others' refusals too */
        static unsigned n;
        xgl_cdram_lent_fails++;
        if (!(n++ & 255u))
            XFAIL("CDRAM allocation of %u KB failed while %u KB of CDRAM is lent to the vertex ring overflow (gxm55; %u such failures; "
                  "CDRAM free %u KB)\n", size >> 10, xgl_cdram_lent >> 10, n, (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10));
    }
    return p;
}
void *vgl_memalign(size_t alignment, size_t size, vglMemType type)   /* vitaGL's (the renderer declares it) */
{
    if (type == VGL_MEM_EXTERNAL) return memalign(alignment, size);
    return pool_alloc(pool_of(type), (uint32_t)alignment, (uint32_t)size);
}
void *xgl_alloc(uint32_t align, uint32_t size, vglMemType type) { return vgl_memalign(align, size, type); }
static void *gpu_alloc_any(uint32_t align, uint32_t size)    /* CDRAM first, then RAM (vitaGL's _for_gpu) */
{
    void *p = pool_alloc(0, align, size);
    return p ? p : pool_alloc(1, align, size);
}
void *xgl_gpu_alloc(uint32_t align, uint32_t size) { return gpu_alloc_any(align, size); }
void vglFree(void *addr)
{
    if (!addr) return;
    int i = pool_by_addr(addr);
    if (i < 0) { free(addr); return; }
    mlock();
    g_mused[i] -= sceClibMspaceMallocUsableSize(addr);
    sceClibMspaceFree(g_ms[i], addr);
    munlock();
}
void xgl_free(void *p) { vglFree(p); }
size_t vglMemFree(vglMemType type)
{
    int i = pool_of(type);
    if (i < 0 || !g_ms[i]) return 0;
    const uint32_t cap = (uint32_t)(g_mend[i] - g_mbase[i]);
    return cap > g_mused[i] ? cap - g_mused[i] : 0;
}

static int pool_make(int i, const char *name, SceKernelMemBlockType type, uint32_t size)
{
    if (!size) return 0;
    SceUID blk = sceKernelAllocMemBlock(name, type, size, NULL);
    if (blk < 0) { XFAIL("%s: sceKernelAllocMemBlock(%u KB) 0x%08X\n", name, size >> 10, (unsigned)blk); return -1; }
    void *base = NULL;
    sceKernelGetMemBlockBase(blk, &base);
    int r = sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (r < 0) XFAIL("%s: sceGxmMapMemory 0x%08X\n", name, (unsigned)r);
    g_ms[i] = sceClibMspaceCreate(base, size);
    g_mbase[i] = (uint8_t *)base; g_mend[i] = (uint8_t *)base + size;
    if (!g_ms[i]) { XFAIL("%s: sceClibMspaceCreate failed\n", name); return -1; }
    return 0;
}

/* ---- memory freed a few frames later (the GPU and the display queue are up to three frames behind) ---- */
#define XGL_LATER 4096
static struct { void *p; uint32_t frame; } g_later[XGL_LATER];
static unsigned g_later_head, g_later_tail;
void xgl_free_later(void *p)
{
    if (!p) return;
    if (g_later_head - g_later_tail >= XGL_LATER) {   /* full: the oldest is surely done by now */
        XONCE("deferred free list full (%u)\n", XGL_LATER);
        vglFree(g_later[g_later_tail % XGL_LATER].p); g_later_tail++;
    }
    g_later[g_later_head % XGL_LATER].p = p; g_later[g_later_head % XGL_LATER].frame = g_xframe; g_later_head++;
}
static void later_due(void)
{
    while (g_later_tail != g_later_head && g_xframe - g_later[g_later_tail % XGL_LATER].frame >= 4u) {
        vglFree(g_later[g_later_tail % XGL_LATER].p); g_later_tail++;
    }
}

/* ---- this frame's scratch (indices, constant attributes): three rings, one a displayed frame ---- */
#define XGL_TEMP_TOTAL (12u << 20)            /* R481 (BA392): was 32; R480's peak on the device was 358 KB a frame. Full: the rest of the frame comes from the heap, with a log line */
static uint8_t *g_temp[XGL_DISPLAY_BUFFERS];
static uint32_t g_temp_used, g_temp_size;
static unsigned g_temp_over;
unsigned xgl_temp_peak, xgl_temp_limit;       /* R480 (BA381): the most a frame took of the scratch, and its size, bytes (the [mem] line, dpl_menu.c) */
void *xgl_temp(uint32_t size)
{
    uint8_t *ring = g_temp[g_xframe % XGL_DISPLAY_BUFFERS];
    size = XGL_ALIGN(size, 16u);
    if (ring && g_temp_used + size <= g_temp_size) { void *p = ring + g_temp_used; g_temp_used += size; return p; }
    if (g_temp_over++ < 4) XFAIL("frame scratch full (%u KB a frame): %u bytes from the heap\n", g_temp_size >> 10, size);
    void *p = pool_alloc(1, 16, size);
    if (p) xgl_free_later(p);
    return p;
}
void *vglDirectTempAlloc(uint32_t size) { return xgl_temp(size); }

/* ---- the display ---- */
#define DISP_W 960
#define DISP_H 544
#define DISP_STRIDE 960
static SceGxmRenderTarget *g_disp_rt;
static SceGxmColorSurface g_disp_color[XGL_DISPLAY_BUFFERS];
static void *g_disp_addr[XGL_DISPLAY_BUFFERS];
static SceGxmSyncObject *g_disp_sync[XGL_DISPLAY_BUFFERS];
static SceGxmDepthStencilSurface g_disp_ds;
static unsigned g_front, g_back;
typedef struct { void *addr; uint32_t frame, vblanks; } disp_cb_t;   /* gxm78: + the frame it shows (vis.inc's tickets up to it are done);
                                                                     * gxm86: + the vblanks to wait after its flip */
static void vis_complete(uint32_t frame);     /* gxm78 FLARE TEST (vis.inc, below) */
int xgl_dq_thid = -1;                         /* gxm34: SceGxm's display-queue thread (display_cb's), once it has run */
/* gxm56 rev 3 DISPLAY QUEUE PIN (research/gpu_dqpin_1129r3; rev 2 = the Port's research/ideas_1129/dq-pin-off-core0, rev 1 =
 * research/gpu_dqpin_1126, dropped: it assumed core 1). R458 EV1 L1 (M7-c) read SceGxmDisplayQueue on CORE 0: 0.84 ms a frame,
 * ~285 us a release, ~3 releases a frame, never moved (M10's OFF arm: 0.89). At DRAW DISTANCE FULL with VEHICLES OWN CORE OFF
 * core 0 is the frame (the game thread never waits there), so those ms are frame ms.
 * SceGxm makes the thread itself (sceGxmVshInitialize, on the main thread), so nothing of ours sets its cores. The pin is
 * applied from inside the callback below, on the thread itself, whenever the switch differs from the state last applied, with
 * a read-back of the mask; otherwise it costs one load and compare a flip.
 * Switch: int xgl_dq_pin = 0 (exported; the Port's row DISPLAY QUEUE CORE, default 0 = this initializer):
 *   0 OFF = GXM's own affinity, as today; 1 = core 3 (the helpers' core); 2 = core 2 (the region's). Others read as 0.
 * OFF after a pin (rev 3, REVIEW F1): the first pin records the thread's own mask AND the core it was on. A multi-core own mask
 * (0 = the default, 0x70000, a CapUnlocker 0xF0000) alone would let the scheduler leave the thread where the pin put it, so OFF
 * is two steps: (1) that core's single mask, so the thread moves back; (2) at the next flip, on that core, its own mask, so the
 * thread stays put with GXM's mask. A single-core own mask is restored in one step. Step 2 checks the core its flip ran on.
 * The picture and the game are unchanged (where the flip call runs, not what it does): a scheduling change, hence a row, an
 * A/B and the default by its read. Its priority is untouched (GXM's): where it lands it preempts what runs there below it.
 * Logged from the swap (the render thread; the callback itself never logs): once, at the first frames, the thread's priority
 * and masks; each change once (a seqlock copy); a refused change, a mask that reads back otherwise (OFF included), or an OFF
 * whose thread did not move back, as a [fail] line (not retried until the switch changes again). THREAD DETAIL's
 * SceGxmDisplayQueue item shows its core (@n) and moves (mv). */
int xgl_dq_pin = 0;
static int g_dq_applied;                       /* the dq thread's: 0 OFF, 1 core 3, 2 core 2, 3 = OFF step 1 done, step 2 owed */
static int g_dq_mask0 = -1, g_dq_core0 = -1;   /* at the first pin: its own mask (-1 not yet) and the core it was on */
static volatile int g_dq_m0res;                /* the first pin's own-mask read when it failed (below 0), else 0 */
static volatile int g_dq_want, g_dq_step, g_dq_res, g_dq_mask, g_dq_back, g_dq_cpu;   /* the last change (see dq_pin_report) */
static unsigned g_dq_seq;                      /* a seqlock: odd while the dq thread writes a change, +2 a change */
static int dq_one_core(int m) { return m > 0 && !(m & ~0xF0000) && !(m & (m - 1)); }   /* one core's mask (0x10000 << n) */
static int dq_core_now(SceUID self)            /* the core this thread runs on (ThreadMgr, already linked; dpl_cores.c's field) */
{
    SceKernelThreadInfo i; memset(&i, 0, sizeof i); i.size = sizeof i;
    return sceKernelGetThreadInfo(self, &i) < 0 ? -1 : (int)i.lastExecutedCpuId;
}
static void dq_pin_apply(int want)             /* on the display queue thread, from display_cb */
{
    const SceUID self = sceKernelGetThreadId();
    const int cpu = dq_core_now(self);         /* the core this flip runs on (-1: not known) */
    const unsigned s = g_dq_seq;               /* (the one writer) */
    __atomic_store_n(&g_dq_seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (g_dq_mask0 < 0) {                      /* the first pin (OFF never calls here before one): GXM's own mask, the core */
        const int m = sceKernelGetThreadCpuAffinityMask(self);
        g_dq_m0res = m < 0 ? m : 0;
        g_dq_mask0 = m >= 0 ? m : SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT;
        g_dq_core0 = cpu;
    }
    int mask, step = 0, next = want;
    if (want == 1) mask = 0x80000;             /* SCE_KERNEL_CPU_MASK_USER_3 */
    else if (want == 2) mask = SCE_KERNEL_CPU_MASK_USER_2;
    else if (g_dq_applied != 3 && !dq_one_core(g_dq_mask0) && g_dq_core0 >= 0 && g_dq_core0 <= 3) {
        mask = 0x10000 << g_dq_core0; step = 1; next = 3;   /* OFF step 1: back to the core it was on */
    } else { mask = g_dq_mask0; step = g_dq_applied == 3 ? 2 : 0; }   /* OFF step 2 (or one step): its own mask */
    g_dq_want = want; g_dq_step = step; g_dq_mask = mask; g_dq_cpu = cpu;
    g_dq_res = sceKernelChangeThreadCpuAffinityMask(self, mask);
    g_dq_back = sceKernelGetThreadCpuAffinityMask(self);
    g_dq_applied = next;                       /* applied or refused: never retried until the switch changes again */
    __atomic_store_n(&g_dq_seq, s + 2u, __ATOMIC_RELEASE);
}
static void dq_pin_report(void)                /* vglSwapBuffers (the render thread): two loads a swap once told */
{
    static int told;
    if (!told) {                               /* once: where SceGxm put the thread, before any pin */
        const int t = __atomic_load_n(&xgl_dq_thid, __ATOMIC_RELAXED);
        if (t > 0) {
            told = 1;
            SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
            const int r = sceKernelGetThreadInfo(t, &info);
            if (r < 0) XFAIL("DISPLAY QUEUE (gxm56): thread %X: sceKernelGetThreadInfo 0x%08X (its priority and cores not known)\n",
                             (unsigned)t, (unsigned)r);
            else XLOG("DISPLAY QUEUE (gxm56): thread %.31s/%X priority %d (made at %d), cores mask %X (made with %X), last on core %d; "
                      "DISPLAY QUEUE CORE %d\n", info.name, (unsigned)t, (int)info.currentPriority, (int)info.initPriority,
                      (unsigned)info.currentCpuAffinityMask, (unsigned)info.initCpuAffinityMask, (int)info.lastExecutedCpuId,
                      __atomic_load_n(&xgl_dq_pin, __ATOMIC_RELAXED));
        }
    }
    static unsigned seen;
    static int m0told;
    const unsigned n = __atomic_load_n(&g_dq_seq, __ATOMIC_ACQUIRE);
    if (n == seen || (n & 1u)) return;         /* nothing new, or a change being written: the next swap */
    const int want = g_dq_want, step = g_dq_step, res = g_dq_res, mask = g_dq_mask, back = g_dq_back, cpu = g_dq_cpu;
    const int mask0 = g_dq_mask0, core0 = g_dq_core0, m0res = g_dq_m0res;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_dq_seq, __ATOMIC_RELAXED) != n) return;   /* a change landed while copying: the next swap */
    seen = n;
    const unsigned t = (unsigned)__atomic_load_n(&xgl_dq_thid, __ATOMIC_RELAXED);
    if (m0res < 0 && !m0told) {
        m0told = 1;
        XFAIL("DISPLAY QUEUE PIN (gxm56): thread %X: its own cores mask could not be read (0x%08X): OFF restores the default mask %X\n",
              t, (unsigned)m0res, (unsigned)mask0);
    }
    const char *const what = want == 1 ? "core 3" : want == 2 ? "core 2" : step == 1 ? "off, step 1 of 2" : step == 2 ? "off, step 2 of 2" : "off";
    int bad = 0;
    if (res < 0) {
        bad = 1;
        XFAIL("DISPLAY QUEUE PIN (gxm56) %s: sceKernelChangeThreadCpuAffinityMask(mask %X) 0x%08X; the thread stays where it was\n",
              what, (unsigned)mask, (unsigned)res);
    } else if (back != mask) {
        bad = 1;
        XFAIL("DISPLAY QUEUE PIN (gxm56) %s: mask %X asked, %X read back (0x%08X when below 0); where it runs is not known\n",
              what, (unsigned)mask, (unsigned)back, (unsigned)back);
    }
    if (step == 2 && cpu != core0) {
        bad = 1;
        XFAIL("DISPLAY QUEUE PIN (gxm56) off: the flip after step 1 ran on core %d, not its own core %d: it did not move back\n",
              cpu, core0);
    }
    if (!want && !step && !dq_one_core(mask0)) {
        bad = 1;
        XFAIL("DISPLAY QUEUE PIN (gxm56) off: the core it was on at the first pin is not known (%d): its own mask %X restored in one "
              "step, so it may stay on the pinned core\n", core0, (unsigned)mask0);
    }
    if (bad) return;
    if (want) XLOG("DISPLAY QUEUE PIN (gxm56): display queue thread %X pinned to %s (mask %X, read back %X; applied from core %d; "
                   "its own mask %X, on core %d at the first pin)\n", t, what, (unsigned)mask, (unsigned)back, cpu, (unsigned)mask0, core0);
    else if (step == 1) XLOG("DISPLAY QUEUE PIN (gxm56): display queue thread %X off, step 1 of 2: back to its own core %d (mask %X, read "
                             "back %X); its own mask %X at the next flip\n", t, core0, (unsigned)mask, (unsigned)back, (unsigned)mask0);
    else XLOG("DISPLAY QUEUE PIN (gxm56): display queue thread %X back to its own cores (mask %X, read back %X; this flip on core %d, "
              "its own core %d)%s\n", t, (unsigned)mask, (unsigned)back, cpu, core0, step == 2 ? " - off, step 2 of 2" : "");
}
static uint32_t g_fz_flips;                       /* FREEZE REPORT (port, 12-24): display_cb's calls */
static void display_cb(const void *data)
{
    __atomic_store_n(&g_fz_flips, __atomic_load_n(&g_fz_flips, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
    const disp_cb_t *d = (const disp_cb_t *)data;
    if (__atomic_load_n(&xgl_dq_thid, __ATOMIC_RELAXED) < 0) __atomic_store_n(&xgl_dq_thid, sceKernelGetThreadId(), __ATOMIC_RELAXED);
    {   int want = __atomic_load_n(&xgl_dq_pin, __ATOMIC_RELAXED);   /* gxm56 DISPLAY QUEUE PIN (state 3 = OFF's step 2 owed) */
        if (want < 0 || want > 2) want = 0;
        if (__builtin_expect(want != g_dq_applied, 0)) dq_pin_apply(want); }
    vis_complete(d->frame);                    /* gxm78: this frame's rendering is done, so is every test it holds */
    SceDisplayFrameBuf fb;
    memset(&fb, 0, sizeof fb);
    fb.size = sizeof fb; fb.base = d->addr; fb.pitch = DISP_STRIDE; fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = DISP_W; fb.height = DISP_H;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    if (d->vblanks) {                          /* gxm86: this frame's own wait (g_vsync, or 2 for a menu frame at MENU FRAME RATE 30) */
        sceDisplayWaitVblankStartMulti(d->vblanks);
        if (d->vblanks == 2u) __atomic_add_fetch(&g_mf_waits, 1u, __ATOMIC_RELAXED);
    }
}

/* vitaGL's vglDepthStencilSurfaceInit (gxm_utils.h): the surface words written directly - the background mask
 * bit (word 4, 0x100) left clear, so every pixel starts a scene masked off until the scissor pass (xgl_draw.c)
 * opens it; the background depth 1.0 (word 3) */
static int g_mask_bg;                        /* 1: surfaces start every pixel open (no mask programs: no scissor) */
void xgl_ds_init(SceGxmDepthStencilSurface *surface, int stencil, uint32_t w, uint32_t h, void **dmem, void **smem)
{
    uint32_t dw = XGL_ALIGN(w, SCE_GXM_TILE_SIZEX), dh = XGL_ALIGN(h, SCE_GXM_TILE_SIZEY), n = dw * dh;
    *dmem = gpu_alloc_any(SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, 4u * n);
    *smem = stencil ? gpu_alloc_any(SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT, n) : NULL;
    if (!*dmem || (stencil && !*smem)) XFAIL("depth-stencil %ux%u: no GPU memory\n", w, h);
    uint32_t *s = (uint32_t *)surface;
    const uint32_t fmt = stencil ? SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M_S8 : SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M;
    s[0] = (SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR & 0x11000u) | 0x100000u | (fmt & 0x7EEE000u) | ((8u * ((dw >> 5) - 1u)) & 0x7F8u);
    s[1] = (uint32_t)*dmem;
    s[2] = (uint32_t)*smem;
    s[3] = 0x3F800000u;
    s[4] = 0x200u | (g_mask_bg ? 0x100u : 0u);
}
int xgl_rt_make(SceGxmRenderTarget **rt, int w, int h)
{
    SceGxmRenderTargetParams p;
    memset(&p, 0, sizeof p);
    p.width = (uint16_t)(w ? w : 1); p.height = (uint16_t)(h ? h : 1);
    p.scenesPerFrame = 1; p.multisampleMode = SCE_GXM_MULTISAMPLE_NONE; p.driverMemBlock = -1;
    int r = sceGxmCreateRenderTarget(&p, rt);
    if (r < 0) XFAIL("render target %dx%d: 0x%08X\n", w, h, (unsigned)r);
    return r;
}

/* ---- scenes ---- */
static int g_scene_open, g_scene_fb;
#include "vis.inc"                           /* gxm78 FLARE TEST: the GXM visibility counts (research/gpu_flare_1214) */
int xgl_is_display(void) { return g_xfb == 0; }
int xgl_target_w(void) { return g_xfb ? g_xfbo[g_xfb - 1].w : DISP_W; }
int xgl_target_h(void) { return g_xfb ? g_xfbo[g_xfb - 1].h : DISP_H; }
/* gxm28 GPU TIME: each scene ends with a fragment notification (a slot of GXM's notification region the GPU writes when
 * the scene's fragment work is done). A helper thread, xgl_gputime (gt_thread), waits for them in order and reads the
 * clock: the scene's GPU time is its end less the later of its kick (sceGxmEndScene, when its fragment work may start)
 * and the scene before's end, so overlapping scenes are not counted twice. It is the fragment side (the vertex / tiling
 * side runs ahead of it); the wake-up adds ~0.1 ms at most WHILE NOTHING ABOVE THE THREAD HOLDS ITS CORE (gxm60, below).
 * xgl_gputime_take() hands the sums to the renderer's 5 s line.
 * The thread is made by dpl_cores_create as a helper (DPL_ROLE_HELPER: core 3, else 2; never core 0; named in the
 * [cores] line), above the helpers and the job's workers (gxm60; an accurate clock read is the point); without dpl_cores.c
 * on core 1.
 * Switch xgl_gputime (exported, = 1 ON, menu GPU TIME): 0 ends scenes without a notification. Cost: one semaphore
 * signal a scene on the render thread; the thread's own waits and run time are on the 5 s line. */
int xgl_gputime = 1;
#define GT_SLOTS 64u                         /* scenes in flight at most (more: not timed, counted) */
#define GT_BASE 448u                         /* notification slots 448..511 (Xita's runtime uses the first ones) */
static volatile unsigned int *g_gt_region;
static struct { uint32_t seq; uint32_t disp; uint64_t kick; uint32_t kind; } g_gt_q[GT_SLOTS];
static uint32_t g_gt_kus[4], g_gt_kn[4];     /* gxm106, log only: GPU us and scenes by kind: 0 the display, 1 the first framebuffer's first scene in a frame, 2 its later ones, 3 other targets */
static uint32_t g_gt_late;                   /* the open scene is a later one of its target in this frame (render thread) */
static uint32_t g_gt_head, g_gt_seq;         /* render thread: scenes queued (published with release), the last value */
static uint32_t g_gt_tail;                   /* gt_thread: scenes done (published with release) */
static SceUID g_gt_sema = -1, g_gt_tid = -1;
static int g_gt_state;                       /* 0 not tried, 1 running, -1 failed */
static uint64_t g_gt_busy, g_gt_disp, g_gt_max;   /* since the last take: GPU us, the display scenes' us, the longest scene */
uint64_t xgl_gputime_cum_us;                 /* gxm34: g_gt_busy never reset (gt_thread only writes; __atomic_load_n to read) */
static uint32_t g_gt_n, g_gt_dn, g_gt_skip;  /* scenes timed, display scenes timed, scenes not timed (ring full) */
static uint32_t g_gt_waits;                  /* the thread's waits (semaphore + notification), since the last take */
static uint64_t g_gt_last_end;               /* gt_thread only */
static uint64_t g_gt_run;                    /* the thread's run clocks at the last take (the taker's) */
static int gt_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        while (g_gt_tail == __atomic_load_n(&g_gt_head, __ATOMIC_ACQUIRE)) {
            sceKernelWaitSema(g_gt_sema, 1, NULL);
            __atomic_add_fetch(&g_gt_waits, 1u, __ATOMIC_RELAXED);
        }
        const uint32_t i = g_gt_tail % GT_SLOTS;
        const SceGxmNotification n = { &g_gt_region[GT_BASE + i], g_gt_q[i].seq };
        sceGxmNotificationWait(&n);
        const uint64_t end = sceKernelGetProcessTimeWide(), kick = g_gt_q[i].kick;
        const uint64_t start = kick > g_gt_last_end ? kick : g_gt_last_end, us = end > start ? end - start : 0u;
        g_gt_last_end = end;
        __atomic_add_fetch(&g_gt_waits, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_gt_busy, us, __ATOMIC_RELAXED);
        __atomic_store_n(&xgl_gputime_cum_us, __atomic_load_n(&xgl_gputime_cum_us, __ATOMIC_RELAXED) + us, __ATOMIC_RELAXED);   /* gxm34 */
        __atomic_add_fetch(&g_gt_n, 1u, __ATOMIC_RELAXED);
        if (g_gt_q[i].disp) { __atomic_add_fetch(&g_gt_disp, us, __ATOMIC_RELAXED); __atomic_add_fetch(&g_gt_dn, 1u, __ATOMIC_RELAXED); }
        __atomic_add_fetch(&g_gt_kus[g_gt_q[i].kind & 3u], (uint32_t)us, __ATOMIC_RELAXED); __atomic_add_fetch(&g_gt_kn[g_gt_q[i].kind & 3u], 1u, __ATOMIC_RELAXED);   /* gxm106 */
        if (us > __atomic_load_n(&g_gt_max, __ATOMIC_RELAXED)) __atomic_store_n(&g_gt_max, us, __ATOMIC_RELAXED);
        __atomic_store_n(&g_gt_tail, g_gt_tail + 1u, __ATOMIC_RELEASE);
    }
    return 0;
}
extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c */
void xgl_freeze_state(uint32_t out[6])            /* FREEZE REPORT (port, 12-24; dpl_freeze.inc), the log thread: counters only */
{
    const uint32_t h = __atomic_load_n(&g_gt_head, __ATOMIC_ACQUIRE), t = __atomic_load_n(&g_gt_tail, __ATOMIC_ACQUIRE), i = t % GT_SLOTS;
    out[0] = g_xframe; out[1] = __atomic_load_n(&g_fz_flips, __ATOMIC_RELAXED); out[2] = h; out[3] = t;
    out[4] = h != t ? g_gt_q[i].seq : 0u; out[5] = h != t && g_gt_region ? g_gt_region[GT_BASE + i] : 0u;
}
static int gt_start(void)
{
    g_gt_state = -1;
    g_gt_region = sceGxmGetNotificationRegion();
    if (!g_gt_region) { XFAIL("GPU TIME: no notification region (off)\n"); return 0; }
    for (unsigned i = 0; i < GT_SLOTS; ++i) g_gt_region[GT_BASE + i] = 0u;
    g_gt_sema = sceKernelCreateSema("xgl_gputime", 0, 0, 0x7FFFFFFF, NULL);
    if (g_gt_sema < 0) { XFAIL("GPU TIME: semaphore 0x%08X (off)\n", (unsigned)g_gt_sema); return 0; }
    /* gxm60 OBSERVER FIX: was 0x10000100 - 10 (150), the helpers'. The vehicle job's workers (dpl_par.c, dpl_jobs.c) run on the
     * same core at 0x10000100 - 15 (145), so the thread read a scene's end clock only when the job yielded: R458 L2 M10, same
     * spot and draws, GPU 36.95 ms a frame with the job off vs 73.60 on. 0x10000100 - 20 (140, inside 64..191) is above them:
     * the end is read at the wake. Cost: the same run time (0.26 ms a frame on R458 L2, ~6 waits a frame for 3 scenes), now
     * taken at once, preempting what runs below it on that core (the job's worker, the -10 helpers) a few us a wake. */
    const int prio = 0x10000100 - 20;
    SceUID t = dpl_cores_create ? dpl_cores_create("xgl_gputime", gt_thread, prio, 0x2000, 2 /* DPL_ROLE_HELPER */)
                                : sceKernelCreateThread("xgl_gputime", gt_thread, prio, 0x2000, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) { XFAIL("GPU TIME: thread 0x%08X (off)\n", (unsigned)t); return 0; }
    g_gt_tid = t;
    {   SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        g_gt_run = sceKernelGetThreadInfo(t, &info) >= 0 ? info.runClocks : 0u; }
    XLOG("GPU TIME: scenes timed by fragment notifications (slots %u..%u; thread xgl_gputime, %s)\n", GT_BASE, GT_BASE + GT_SLOTS - 1u,
         dpl_cores_create ? "a dpl_cores helper" : "core 1 (no dpl_cores)");
    g_gt_state = 1;
    return 1;
}
static void sc_report(void);                  /* gxm66 (below) */
/* the renderer's 5 s line: GPU ms (fragment side), scenes, display-scene ms, the longest scene, scenes not timed, the
 * thread's waits and its own run ms (sceKernelGetThreadInfo runClocks, as dpl_cores.c); zeroed */
void xgl_gputime_take(double *gpu_ms, unsigned *scenes, double *disp_ms, unsigned *disp_scenes, double *max_ms, unsigned *skipped,
                      unsigned *waits, double *own_ms)
{
    *gpu_ms = (double)__atomic_exchange_n(&g_gt_busy, 0u, __ATOMIC_RELAXED) / 1000.0;
    *scenes = __atomic_exchange_n(&g_gt_n, 0u, __ATOMIC_RELAXED);
    *disp_ms = (double)__atomic_exchange_n(&g_gt_disp, 0u, __ATOMIC_RELAXED) / 1000.0;
    *disp_scenes = __atomic_exchange_n(&g_gt_dn, 0u, __ATOMIC_RELAXED);
    *max_ms = (double)__atomic_exchange_n(&g_gt_max, 0u, __ATOMIC_RELAXED) / 1000.0;
    *skipped = __atomic_exchange_n(&g_gt_skip, 0u, __ATOMIC_RELAXED);
    *waits = __atomic_exchange_n(&g_gt_waits, 0u, __ATOMIC_RELAXED);
    *own_ms = 0.0;
    if (g_gt_tid >= 0) {
        SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        if (sceKernelGetThreadInfo(g_gt_tid, &info) >= 0) { *own_ms = (double)(info.runClocks - g_gt_run) / 1000.0; g_gt_run = info.runClocks; }
    }
    sc_report();                              /* gxm66 */
}
int xgl_gputime_on(void) { return xgl_gputime && g_gt_state == 1; }

/* gxm66 SCENES A TARGET (XVP-4 step 1; research/gpu_xvp_1211): log only. Every render target is made with scenesPerFrame 1
 * (xgl_rt_make); two other ports read a wait for it when a target gets a second scene. Counted: the scenes begun on each
 * target, the ones that are the target's second or later in one frame, and - 1 scene in SC_EVERY, odd so that two targets a
 * frame take turns - the time inside sceGxmBeginScene and sceGxmEndScene. BeginScene is split by whether the GPU had finished
 * the target's scene before (its notification, so GPU TIME on): if only the "in flight" ones are long, one slot also makes the
 * next FRAME's scene wait. The render thread only; printed with the 5 s line (xgl_gputime_take). */
#define SC_EVERY 5u
#define SC_N (XGL_FBOS + 1u)                  /* 0 the display, 1.. the framebuffers (g_xfb) */
static struct { uint32_t last_seq, last_slot, frame; unsigned n; } g_sc[SC_N];
static unsigned g_sc_seq, g_sc_again, g_sc_bn[2], g_sc_en, g_sc_all, g_sc_frame0;
static uint64_t g_sc_bus[2], g_sc_bmax[2], g_sc_eus, g_sc_emax;
static uint8_t g_sc_timed, g_sc_busy;
static uint64_t sc_begin(void)                /* right before sceGxmBeginScene; the clock when this scene is timed, else 0 */
{
    const unsigned t = g_xfb < SC_N ? g_xfb : 0u;
    g_sc_timed = !(g_sc_seq++ % SC_EVERY);
    if (!g_sc_timed) return 0u;
    g_sc_busy = g_sc[t].last_seq && g_gt_region && (int32_t)(g_gt_region[GT_BASE + g_sc[t].last_slot] - g_sc[t].last_seq) < 0;
    return sceKernelGetProcessTimeWide();
}
static void sc_begun(uint64_t t0, int r)      /* right after it */
{
    const uint64_t us = t0 ? sceKernelGetProcessTimeWide() - t0 : 0u;
    if (r < 0) { g_sc_timed = 0; return; }
    const unsigned t = g_xfb < SC_N ? g_xfb : 0u;
    g_sc[t].n++; g_sc_all++;
    g_gt_late = g_sc[t].frame == g_xframe + 1u;   /* gxm106 */
    if (g_gt_late) g_sc_again++;
    g_sc[t].frame = g_xframe + 1u;            /* 0: never */
    if (!t0) return;
    g_sc_bn[g_sc_busy]++; g_sc_bus[g_sc_busy] += us;
    if (us > g_sc_bmax[g_sc_busy]) g_sc_bmax[g_sc_busy] = us;
}
static void sc_ended(uint64_t t0, uint32_t seq, uint32_t slot)   /* right after sceGxmEndScene; seq 0: no notification */
{
    if (t0) {
        const uint64_t us = sceKernelGetProcessTimeWide() - t0;
        g_sc_en++; g_sc_eus += us;
        if (us > g_sc_emax) g_sc_emax = us;
    }
    const unsigned t = (unsigned)g_scene_fb < SC_N ? (unsigned)g_scene_fb : 0u;
    g_sc[t].last_seq = seq; g_sc[t].last_slot = slot;
}
static void sc_report(void)                   /* every 5 s */
{
    vis_report();                             /* gxm78: FLARE TEST's own line, only while tests come */
    const unsigned fr = g_xframe - g_sc_frame0;
    g_sc_frame0 = g_xframe;
    if (!fr || !g_sc_all) return;
    {   uint32_t ku[4], kn[4];                /* gxm106 */
        for (unsigned k = 0; k < 4u; ++k) { ku[k] = __atomic_exchange_n(&g_gt_kus[k], 0u, __ATOMIC_RELAXED); kn[k] = __atomic_exchange_n(&g_gt_kn[k], 0u, __ATOMIC_RELAXED); }
        if (kn[2] | kn[3])
            XLOG("GPU TIME BY SCENE (gxm106), ms a frame (scenes): display %.2f (%.1f), the game frame's first %.2f (%.1f), its later ones %.2f (%.1f), other targets %.2f (%.1f)\n", ku[0] / 1000.0 / fr, (double)kn[0] / fr,
                 ku[1] / 1000.0 / fr, (double)kn[1] / fr, ku[2] / 1000.0 / fr, (double)kn[2] / fr, ku[3] / 1000.0 / fr, (double)kn[3] / fr); }
    char b[160]; unsigned o = 0; b[0] = 0;
    for (unsigned t = 0; t < SC_N; ++t)
        if (g_sc[t].n && o < sizeof b - 24u) {
            const double n = (double)g_sc[t].n / fr;
            o += (unsigned)(t ? snprintf(b + o, sizeof b - o, "%sfb%u %.2f", o ? ", " : "", t, n) : snprintf(b + o, sizeof b - o, "display %.2f", n));
        }
    const unsigned bn = g_sc_bn[0] + g_sc_bn[1];
    const double av = (bn ? (double)(g_sc_bus[0] + g_sc_bus[1]) / bn : 0.0) + (g_sc_en ? (double)g_sc_eus / g_sc_en : 0.0);
    XLOG("SCENES A TARGET (gxm66, scenesPerFrame 1, %u frames): %s a frame; a target's second or later scene in one frame %.2f a frame; "
         "1 scene in %u timed: BeginScene %.3f ms (longest %.3f, %u) with the target's last scene finished, %.3f ms (longest %.3f, %u) "
         "with it in flight%s; EndScene %.3f ms (longest %.3f, %u); both ~%.2f ms a frame\n", fr, b, (double)g_sc_again / fr, SC_EVERY,
         g_sc_bn[0] ? g_sc_bus[0] / 1000.0 / g_sc_bn[0] : 0.0, g_sc_bmax[0] / 1000.0, g_sc_bn[0],
         g_sc_bn[1] ? g_sc_bus[1] / 1000.0 / g_sc_bn[1] : 0.0, g_sc_bmax[1] / 1000.0, g_sc_bn[1], xgl_gputime_on() ? "" : " (GPU TIME off: not known)",
         g_sc_en ? g_sc_eus / 1000.0 / g_sc_en : 0.0, g_sc_emax / 1000.0, g_sc_en, av * g_sc_all / fr / 1000.0);
    for (unsigned t = 0; t < SC_N; ++t) g_sc[t].n = 0;
    g_sc_again = g_sc_all = g_sc_en = 0; g_sc_eus = g_sc_emax = 0;
    memset(g_sc_bn, 0, sizeof g_sc_bn); memset(g_sc_bus, 0, sizeof g_sc_bus); memset(g_sc_bmax, 0, sizeof g_sc_bmax);
}

void xgl_scene_end(void)
{
    if (!g_scene_open) return;
    SceGxmNotification fn, *fp = NULL;
    uint32_t i = 0;
    if (xgl_gputime && (g_gt_state == 1 || (g_gt_state == 0 && gt_start()))) {
        if (g_gt_head - __atomic_load_n(&g_gt_tail, __ATOMIC_ACQUIRE) < GT_SLOTS) {
            i = g_gt_head % GT_SLOTS;
            if (++g_gt_seq == 0u) g_gt_seq = 1u;   /* never 0: the slots start at 0 */
            g_gt_q[i].seq = g_gt_seq; g_gt_q[i].disp = g_scene_fb == 0;
            g_gt_q[i].kind = g_scene_fb == 0 ? 0u : g_scene_fb == 1 ? 1u + g_gt_late : 3u;   /* gxm106 */
            fn.address = &g_gt_region[GT_BASE + i]; fn.value = g_gt_seq;
            fp = &fn;
        } else __atomic_add_fetch(&g_gt_skip, 1u, __ATOMIC_RELAXED);
    }
    if (fp) g_gt_q[i].kick = sceKernelGetProcessTimeWide();
    const uint64_t sc_t = !g_sc_timed ? 0u : fp ? g_gt_q[i].kick : sceKernelGetProcessTimeWide();   /* gxm66 */
    int r = sceGxmEndScene(gxm_context, NULL, fp);
    sc_ended(sc_t, r >= 0 && fp ? fn.value : 0u, i);   /* gxm66 */
    if (r < 0) XONCE("sceGxmEndScene 0x%08X\n", (unsigned)r);
    else if (fp) { __atomic_store_n(&g_gt_head, g_gt_head + 1u, __ATOMIC_RELEASE); sceKernelSignalSema(g_gt_sema, 1); }
    g_scene_open = 0;
}
/* gxm31: a framebuffer whose depth-stencil is kept across its scenes (stored at a scene's end, loaded at the next one's
 * start: SCE_GXM_DEPTH_STENCIL_FORCE_STORE / LOAD, as vitaGL sets on every surface). Off (xgl's surfaces are neither):
 * a scene starts from the background depth. The renderer sets it for the game frame while the glow chain's targets are
 * drawn (SPEED BLUR + GLOW REAL ends the game frame's scene in mid-frame). */
static uint8_t g_ds_force[XGL_FBOS], g_ds_forced[XGL_FBOS];
void xgl_fbo_force_ds(unsigned fb, int on) { if (fb && fb <= XGL_FBOS) g_ds_force[fb - 1u] = on != 0; }
void xgl_scene(void)
{
    if (g_scene_open && g_scene_fb == (int)g_xfb) return;
    xgl_scene_end();
    int r, loaded = 0;                        /* gxm32: the depth-stencil (and its mask bits) loaded from memory */
    uint64_t sc_t;                            /* gxm66 */
    if (!g_xfb) {
        vis_scene_begin();                    /* gxm78: the scene's visibility slice, outside the scene */
        sc_t = sc_begin();
        r = sceGxmBeginScene(gxm_context, 0, g_disp_rt, NULL, NULL, g_disp_sync[g_back], &g_disp_color[g_back], &g_disp_ds);
    } else {
        xgl_fbo_t *f = &g_xfbo[g_xfb - 1];
        if (!xgl_fbo_prepare(f)) { XONCE("framebuffer %u not complete: its draws are dropped\n", g_xfb); return; }
        const unsigned fi = g_xfb - 1u;
        if (f->wants_ds && (g_ds_force[fi] || g_ds_forced[fi])) {   /* gxm31 (above) */
            /* gxm31b: loaded only when the scene before stored it (forced then too): the first forced scene starts from the
             * background depth, as before, not from memory nothing wrote */
            loaded = g_ds_force[fi] && g_ds_forced[fi];
            sceGxmDepthStencilSurfaceSetForceLoadMode(&f->ds, loaded ? SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED : SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
            sceGxmDepthStencilSurfaceSetForceStoreMode(&f->ds, g_ds_force[fi] ? SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED : SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
            g_ds_forced[fi] = g_ds_force[fi];
        }
        vis_scene_begin();                    /* gxm78 */
        sc_t = sc_begin();
        r = sceGxmBeginScene(gxm_context, 0, f->rt, NULL, NULL, NULL, &f->color, f->wants_ds ? &f->ds : NULL);
    }
    sc_begun(sc_t, r);                        /* gxm66 */
    if (r < 0) { XFAIL("sceGxmBeginScene (framebuffer %u) 0x%08X\n", g_xfb, (unsigned)r); return; }
    {   static unsigned n;                    /* the first ones, for a first boot's log */
        if (n++ < 6) XLOG("scene %u begun on %s (frame %u)\n", n, g_xfb ? "the game's framebuffer" : "the display", g_xframe); }
    g_scene_open = 1; g_scene_fb = (int)g_xfb;
    xgl_draw_scene_started();
    vis_scene_started();                      /* gxm78: no test on at a scene's start */
    if (loaded) xgl_draw_scene_loaded();      /* gxm32: the mask is the stored one, not all closed */
}
int xgl_scene_is_open(void) { return g_scene_open; }

void vglSwapBuffers(GLboolean has_commondialog)
{
    (void)has_commondialog;
    xgl_scene_end();
    {   void xgl_draw_swapped(void);           /* gxm53 rev 3: the next frame's viewport halves (its scenes start dirty) */
        xgl_draw_swapped(); }
    vis_swap();                               /* gxm78: a test open across the swap; disarmed after VIS_IDLE frames without one */
    const int menu = xgl_swap_menu != 0, cap = menu && dpl_menu_fps == 30;   /* gxm86 */
    xgl_swap_menu = 0;
    __atomic_add_fetch(&g_mf_n[cap ? 2 : menu], 1u, __ATOMIC_RELAXED);
    disp_cb_t cb = { g_disp_addr[g_back], g_xframe, !g_vsync ? 0u : cap ? 2u : g_vsync };
    int r = sceGxmDisplayQueueAddEntry(g_disp_sync[g_front], g_disp_sync[g_back], &cb);
    if (r < 0) XONCE("sceGxmDisplayQueueAddEntry 0x%08X\n", (unsigned)r);
    g_front = g_back;
    g_back = (g_back + 1u) % XGL_DISPLAY_BUFFERS;
    g_xframe++;
    if (g_xframe <= 3) XLOG("frame %u shown (display buffer %u)\n", g_xframe, g_front);
    if (g_temp_used > xgl_temp_peak) xgl_temp_peak = g_temp_used;
    xgl_temp_limit = g_temp_size;
    g_temp_used = 0;
    later_due();
    dq_pin_report();                          /* gxm56: the thread once, a pin change once */
}

/* gxm108: the last shown picture into a texture of the display's size (the port's menu shows a frame again whose HUD was drawn onto the display). By the processor, after the GPU is done: ~2 MB, once a menu */
void xgl_shown_to(GLuint texture)
{
    xgl_scene_end();
    sceGxmFinish(gxm_context);
    if (texture >= XGL_TEXTURES || !g_xtex[texture].made || sceGxmTextureGetWidth(&g_xtex[texture].gxm) != DISP_W || sceGxmTextureGetHeight(&g_xtex[texture].gxm) != DISP_H) { XFAIL("the shown picture: texture %u is not one of %dx%d\n", texture, DISP_W, DISP_H); return; }
    uint8_t *d = (uint8_t *)sceGxmTextureGetData(&g_xtex[texture].gxm); const uint8_t *q = (const uint8_t *)g_disp_addr[g_front];
    for (int y = 0; y < DISP_H; ++y) memcpy(d + (size_t)y * (size_t)g_xtex[texture].stride * 4u, q + (size_t)y * DISP_STRIDE * 4u, DISP_W * 4u);   /* both row 0 at the top, R G B A bytes */
}

/* glReadPixels (the renderer's screenshots, debug only): the bound target after the GPU is done, GL rows
 * (bottom-up), RGBA bytes */
void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *data)
{
    if (format != GL_RGBA || type != GL_UNSIGNED_BYTE) { XONCE("glReadPixels: only RGBA bytes\n"); return; }
    xgl_scene_end();
    sceGxmFinish(gxm_context);
    const uint8_t *src; int stride, th = xgl_target_h(), tw = xgl_target_w();
    if (!g_xfb) { src = (const uint8_t *)g_disp_addr[g_back]; stride = DISP_STRIDE; }
    else {
        xgl_fbo_t *f = &g_xfbo[g_xfb - 1];
        if (!f->tex || !g_xtex[f->tex].made) return;
        src = (const uint8_t *)sceGxmTextureGetData(&g_xtex[f->tex].gxm); stride = g_xtex[f->tex].stride;
    }
    for (int j = 0; j < height; ++j) {
        int sy = th - 1 - (y + j);
        uint8_t *d = (uint8_t *)data + (size_t)j * (size_t)width * 4u;
        if (sy < 0 || sy >= th || x < 0 || x + width > tw) { memset(d, 0, (size_t)width * 4u); continue; }
        memcpy(d, src + ((size_t)sy * (size_t)stride + (size_t)x) * 4u, (size_t)width * 4u);
    }
}

/* ---- the shader compiler (vitaShaRK on SceShaccCg) ---- */
static char *g_shark_log;
static unsigned g_shark_log_n;
static void shark_log_cb(const char *msg, shark_log_level level, int line)
{
    (void)level;
    char b[320];
    int n = snprintf(b, sizeof b, "line %d: %s\n", line, msg ? msg : "");
    if (n <= 0) return;
    char *nl = (char *)realloc(g_shark_log, g_shark_log_n + (unsigned)n + 1u);
    if (!nl) return;
    memcpy(nl + g_shark_log_n, b, (size_t)n + 1u);
    g_shark_log = nl; g_shark_log_n += (unsigned)n;
}
char *xgl_shark_log_take(void) { char *l = g_shark_log; g_shark_log = NULL; g_shark_log_n = 0; return l; }

/* ---- start-up ---- */
static void *patcher_host_alloc(void *u, unsigned int size) { (void)u; return malloc(size); }
static void patcher_host_free(void *u, void *mem) { (void)u; free(mem); }
void xgl_tex_init(void);
void xgl_prog_init(void);

GLboolean vglInitExtended(int legacy_pool_size, int width, int height, int ram_threshold, SceGxmMultisampleMode msaa)
{
    (void)legacy_pool_size;
    if (width != DISP_W || height != DISP_H || msaa != SCE_GXM_MULTISAMPLE_NONE)
        XFAIL("vglInitExtended: only %dx%d without MSAA (asked %dx%d, msaa %d)\n", DISP_W, DISP_H, width, height, (int)msaa);
    if (sceKernelCreateLwMutex(&g_mlock, "xgl_heap", 0, 0, NULL) >= 0) g_mlock_ok = 1;

    /* the shader cache: vitaGL's directories and format (xgl_prog.c reads and writes the same files) */
    {   char title[12] = "DPLR00001", d[128];
        sceAppMgrAppParamGetString(0, 12, title, sizeof title);
        sceIoMkdir("ux0:data/shader_cache", 0777);
        snprintf(d, sizeof d, "ux0:data/shader_cache/%s", title); sceIoMkdir(d, 0777);
        snprintf(g_xgl_cache_dir, sizeof g_xgl_cache_dir, "ux0:data/shader_cache/%s/v2", title);
        sceIoMkdir(g_xgl_cache_dir, 0777);
        for (int k = 0; k < 2; ++k) {
            snprintf(d, sizeof d, "%s/%c", g_xgl_cache_dir, k ? 'f' : 'v'); sceIoMkdir(d, 0777);
            char sub[140]; snprintf(sub, sizeof sub, "%s/00", d);
            if (sceIoMkdir(sub, 0777) != 0) continue;                       /* made by an earlier boot */
            for (int i = 1; i <= 0xFF; ++i) { snprintf(sub, sizeof sub, "%s/%02X", d, i); sceIoMkdir(sub, 0777); }
        }
    }
    shark_set_allocators(malloc, free);
    if (shark_init(NULL) < 0 && shark_init("ur0:data/external/libshacccg.suprx") < 0) XFAIL("SceShaccCg not found: no shader can compile\n");
    shark_install_log_cb(shark_log_cb);
    shark_set_warnings_level(SHARK_WARN_HIGH);

    SceGxmInitializeParams ip;
    memset(&ip, 0, sizeof ip);
    ip.flags = SCE_GXM_INITIALIZE_FLAG_EXTENDED_FORMAT;
    ip.displayQueueMaxPendingCount = XGL_DISPLAY_BUFFERS - 1;
    ip.displayQueueCallback = display_cb;
    ip.displayQueueCallbackDataSize = sizeof(disp_cb_t);
    ip.parameterBufferSize = g_param_size;
    int r = sceGxmVshInitialize(&ip);
    if (r < 0) XFAIL("sceGxmVshInitialize 0x%08X\n", (unsigned)r);

    {   SceKernelFreeMemorySizeInfo fi;
        memset(&fi, 0, sizeof fi); fi.size = sizeof fi;
        sceKernelGetFreeMemorySize(&fi);
        uint32_t ram = fi.size_user > ram_threshold ? (uint32_t)(fi.size_user - ram_threshold) : 0u;
        if (ram > 0xC800000u) ram = 0xC800000u;                             /* the uncached mapping's limit */
        pool_make(0, "xgl_cdram", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, (uint32_t)fi.size_cdram & ~(256u * 1024u - 1u));
        pool_make(1, "xgl_ram", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, ram & ~4095u);
        XLOG("heaps: CDRAM %u KB, RAM %u KB (free user RAM was %u KB, %u KB left)\n", (unsigned)(g_mend[0] - g_mbase[0]) >> 10,
             (unsigned)(g_mend[1] - g_mbase[1]) >> 10, (unsigned)fi.size_user >> 10, (unsigned)ram_threshold >> 10);
    }

    {   SceGxmContextParams cp;
        memset(&cp, 0, sizeof cp);
        void *vdm = pool_alloc(1, 4096, g_vdm_size), *vert = pool_alloc(1, 4096, g_vert_size), *frag = pool_alloc(1, 4096, g_frag_size);
        unsigned usse_off = 0;
        void *usse = pool_alloc(1, 4096, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE);
        if (usse) sceGxmMapFragmentUsseMemory(usse, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, &usse_off);
        cp.hostMem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
        cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
        cp.vdmRingBufferMem = vdm; cp.vdmRingBufferMemSize = g_vdm_size;
        cp.vertexRingBufferMem = vert; cp.vertexRingBufferMemSize = g_vert_size;
        cp.fragmentRingBufferMem = frag; cp.fragmentRingBufferMemSize = g_frag_size;
        cp.fragmentUsseRingBufferMem = usse; cp.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
        cp.fragmentUsseRingBufferOffset = usse_off;
        if (!vdm || !vert || !frag || !usse) XFAIL("context rings: no GPU memory\n");
        r = sceGxmCreateContext(&cp, &gxm_context);
        if (r < 0) XFAIL("sceGxmCreateContext 0x%08X\n", (unsigned)r);
    }

    {   /* gxm58 D-WRATE (B2): the CPU's write rate into the uniform buffers' memory - pool 1, RAM USER_RW_UNCACHE, where the
         * vertex ring and so GXM's default uniform buffers are - vs cached RAM. Once, at boot, before play: 64 KB, the best of 8. */
        enum { WR = 64u << 10, WN = 8 };
        uint8_t *src = (uint8_t *)malloc(WR), *cac = (uint8_t *)malloc(WR), *unc = (uint8_t *)pool_alloc(1, 16, WR);
        if (src && cac && unc) {
            for (unsigned k = 0; k < WR; ++k) src[k] = (uint8_t)(k * 13u);
            uint32_t best[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
            for (int n = 0; n < WN; ++n) for (int w = 0; w < 2; ++w) {
                const uint64_t t0 = sceKernelGetProcessTimeWide();
                memcpy(w ? unc : cac, src, WR);
                const uint32_t dt = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
                if (dt < best[w]) best[w] = dt;
            }
            XLOG("UNIFORM WRITE RATE (gxm58 D-WRATE): 64 KB copied into uncached RAM (the uniform buffers' pool) %u us = %.0f MB/s; "
                 "into cached RAM %u us = %.0f MB/s (the best of %d)\n", (unsigned)best[1], best[1] ? 65536.0 / best[1] : 0.0,
                 (unsigned)best[0], best[0] ? 65536.0 / best[0] : 0.0, WN);
        } else XFAIL("UNIFORM WRITE RATE (gxm58 D-WRATE): no memory for the test\n");
        free(src); free(cac); vglFree(unc);
    }
    xgl_rt_make(&g_disp_rt, DISP_W, DISP_H);
    for (unsigned i = 0; i < XGL_DISPLAY_BUFFERS; ++i) {
        const uint32_t bytes = XGL_ALIGN(4u * DISP_STRIDE * DISP_H, 1u << 20);
        g_disp_addr[i] = gpu_alloc_any(4096, bytes);
        if (!g_disp_addr[i]) { XFAIL("display buffer %u: no GPU memory\n", i); continue; }
        memset(g_disp_addr[i], 0, 4u * DISP_STRIDE * DISP_H);
        sceGxmColorSurfaceInit(&g_disp_color[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, DISP_W, DISP_H, DISP_STRIDE, g_disp_addr[i]);
        r = sceGxmSyncObjectCreate(&g_disp_sync[i]);
        if (r < 0) XFAIL("sceGxmSyncObjectCreate 0x%08X\n", (unsigned)r);
    }
    {   void *dm, *sm; xgl_ds_init(&g_disp_ds, 1, DISP_W, DISP_H, &dm, &sm); }

    {   SceGxmShaderPatcherParams pp;
        memset(&pp, 0, sizeof pp);
        const uint32_t sz = 1u << 20;
        void *buf = pool_alloc(1, 4096, sz), *vu = pool_alloc(1, 4096, sz), *fu = pool_alloc(1, 4096, sz);
        unsigned voff = 0, foff = 0;
        if (vu) sceGxmMapVertexUsseMemory(vu, sz, &voff);
        if (fu) sceGxmMapFragmentUsseMemory(fu, sz, &foff);
        pp.hostAllocCallback = patcher_host_alloc; pp.hostFreeCallback = patcher_host_free;
        pp.bufferMem = buf; pp.bufferMemSize = sz;
        pp.vertexUsseMem = vu; pp.vertexUsseMemSize = sz; pp.vertexUsseOffset = voff;
        pp.fragmentUsseMem = fu; pp.fragmentUsseMemSize = sz; pp.fragmentUsseOffset = foff;
        r = sceGxmShaderPatcherCreate(&pp, &gxm_shader_patcher);
        if (r < 0) XFAIL("sceGxmShaderPatcherCreate 0x%08X\n", (unsigned)r);
    }

    g_temp_size = (XGL_TEMP_TOTAL / XGL_DISPLAY_BUFFERS) & ~4095u;
    for (unsigned i = 0; i < XGL_DISPLAY_BUFFERS; ++i)
        if (!(g_temp[i] = (uint8_t *)pool_alloc(1, 4096, g_temp_size))) XFAIL("frame scratch %u: no GPU memory\n", i);

    sceGxmSetTwoSidedEnable(gxm_context, SCE_GXM_TWO_SIDED_ENABLED);
    xgl_tex_init();
    xgl_prog_init();
    xgl_draw_init();
    {   int xgl_draw_ready(void);
        if (!xgl_draw_ready()) {               /* no mask pass can open a pixel: start them all open instead */
            g_mask_bg = 1;
            ((uint32_t *)&g_disp_ds)[4] |= 0x100u;
            XFAIL("no clear / mask programs: surfaces start unmasked (no scissor, no clears)\n");
        }
    }
    g_back = 0; g_front = 0;
    XLOG("GXM up without vitaGL: %dx%d, %u display buffers, rings VDM %u KB vertex %u KB fragment %u KB, parameter buffer %u MB\n",
         DISP_W, DISP_H, XGL_DISPLAY_BUFFERS, g_vdm_size >> 10, g_vert_size >> 10, g_frag_size >> 10, g_param_size >> 20);
    return GL_FALSE;
}
