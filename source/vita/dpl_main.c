/* dpl_main.c - PS Vita entry of the Xita-style Driver: Parallel Lines (retail) port.
 *
 * Boots the Xita-lifted game on Xita's kernel translator, as Xita's xv_boot.c does (same steps), with the
 * DPL paths: everything lives in ux0:data/DPLVita/ - game/ (the disc: driver4.img, driver4.L00..L08),
 * save/ (T:, U:, Z:), dpl.log, env.txt (NAME=VALUE lines become environment variables, read by the
 * runtime's getenv knobs). The game's program comes from game/default.xbe, the player's own (dpl_xbe.c, R479);
 * dpl_image.bin, the same laid out by xbe_image.py, only when that one is not usable (our own test installs).
 *
 * Threads: the guest (Xita's scheduler and every guest thread, cooperatively) on core 0; the audio mixer
 * on core 2 (xk_os_vita_dpl.c); core 1 is kept for the renderer. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/power.h>
#include "xv_x86rt.h"
#include "xk.h"
#include "dpl_log.h"
#include "dpl_safefile.h"   /* ideas_1129 SAFE SAVE: env.txt / options.txt read as the menu reads them (.bak / .tmp) */
#include "dpl_render.h"
#include "dpl_xbe.h"        /* R479: the program from the player's default.xbe */
#include "dpl_first.h"      /* port (12-26): a first start: folders, lists, known shaders, the loading screen */
#include "gxm/xgl_seen.h"   /* R457: COMPILE SHADERS, the GPU layer's seen list (dpl/gxm/xgl_prog.c) */
#include <kubridge.h>
#if __has_include("dpl_build_tag.h")
#include "dpl_build_tag.h"   /* r386: written by the build script: the revision */
#else
#define DPL_BUILD_TAG "R?"
#endif
#if defined(DPL_LAYOUT_INLINE)
#define DPL_BUILD_LABEL DPL_BUILD_TAG " INLINE"
#else
#define DPL_BUILD_LABEL DPL_BUILD_TAG
#endif
SceUID kuKernelMemReserve(void **addr, SceSize size, SceKernelMemBlockType type) __attribute__((weak));   /* the game boots without kubridge */
int kuKernelMemCommit(void *addr, SceSize len, SceUInt32 prot, KuKernelMemCommitOpt *opt) __attribute__((weak));

#define DPL_ROOT "ux0:data/DPLVita"

unsigned int _newlib_heap_size_user = 56 * 1024 * 1024;   /* page table, fiber bookkeeping, kernel objects, BIG READ CACHE, the shader compiler. R480: was 64, at most 33.1 taken in any log (BA381) */

uint8_t *g_xram;                                  /* guest memory: the one definition (xv_x86rt.h) */
extern const uint32_t xv_entry_point, xv_game_tls_dir;

/* Xita's runtime logs through xv_logf (trace stub, recompiler runtime) */
void xv_logf(const char *fmt, ...)
{
    char line[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) dpl_log_write(line, n < (int)sizeof line ? (unsigned)n : sizeof line - 1);
}
void xv_log_write(const char *text, unsigned length) { dpl_log_write(text, length); }

int g_dpl_env_loaded;                             /* dpl_log.c reads DPL_LOG_CONSOLE once this is set */

static void load_env_file(void)
{
    static char buf[4096];
    if (dpl_safe_read(DPL_ROOT "/env.txt", buf, sizeof buf, NULL, NULL) <= 0) return;   /* ideas_1129 SAFE SAVE: 0 bytes = no env; unreadable: .bak; missing: .tmp */
    for (char *line = strtok(buf, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        if (line[0] == '#' || !strchr(line, '=')) continue;
        char *eq = strchr(line, '=');
        *eq = 0;
        setenv(line, eq + 1, 1);
        dpl_logf("[dpl] env %s=%s\n", line, eq + 1);
    }
}
static void load_env(void) { load_env_file(); g_dpl_env_loaded = 1; }

/* dpl_xbe.c's reads: up to max bytes of path from off (sceIoRead can return short on the card) */
static int prog_read(const char *path, void *to, uint32_t off, uint32_t max)
{
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return -1;
    if (off && sceIoLseek32(fd, (int)off, SCE_SEEK_SET) != (int)off) { sceIoClose(fd); return -1; }
    unsigned got = 0, tries = 0;
    int bad = 0;
    while (got < max) {
        const int r = sceIoRead(fd, (uint8_t *)to + got, max - got);
        if (r < 0) { bad = r; break; }
        if (r == 0) { if (++tries > 2) break; sceKernelDelayThread(5000); continue; }   /* the end of the file */
        got += (unsigned)r;
    }
    sceIoClose(fd);
    if (bad) dpl_logf("[dpl] [fail] %s: read error 0x%08X after %u bytes\n", path, (unsigned)bad, got);
    return (int)got;
}
#define PROG_XBE DPL_ROOT "/game/default.xbe"

/* R479: the game's program into the arena; 0: none usable - said in the log and on the screen, until a button */
static int load_program(uint8_t *dst)
{
    static const char *const image[] = { DPL_ROOT "/dpl_image.bin", "app0:dpl_image.bin" };
    dpl_xbe_res r;
    const int v = dpl_xbe_load(prog_read, PROG_XBE, image, 2, g_xram + 0x2000000u /* the guest's RAM: nothing runs yet */, dst, &r);
    if (v == DPL_XBE_OK && r.from == 0) { dpl_logf("[dpl] image: " PROG_XBE " (%d bytes, the version this port is made for)\n", r.bytes); return 1; }
    dpl_logf("[dpl] [fail] " PROG_XBE ": %s (%d bytes; needed %u)\n", dpl_xbe_why(r.xbe), r.bytes, (unsigned)DPL_XBE_FILE);
    if (v == DPL_XBE_OK) { dpl_logf("[dpl] image: %s (an own test install)\n", image[r.from - 1]); return 1; }
    char yours[64];
    snprintf(yours, sizeof yours, "Yours has %d bytes, it should have %u.", r.bytes, (unsigned)DPL_XBE_FILE);
    const char *const missing[] = { "This port plays your own copy of the game.", "", "Copy the game's files to this folder on the Vita:",
                                    "    ux0:data/DPLVita/game", "", "The folder is there, but default.xbe is not in it." };
    const char *const other[] = { "default.xbe is there, but this port cannot use it.", "", "It needs the file of the Xbox version for",
                                  "USA and Europe, not changed in any way.", "",
                                  r.xbe == DPL_XBE_SIZE || r.xbe == DPL_XBE_NOT_XBE ? yours : "Yours has the right size but other contents.",
                                  "If the copy was cut off, copy it again." };
    extern void dpl_settings_message(const char *title, const char *const *line, int n);
    dpl_log_flush();
    if (r.xbe == DPL_XBE_MISSING) dpl_settings_message("THE GAME'S FILES ARE MISSING", missing, 6);
    else dpl_settings_message("ANOTHER VERSION OF THE GAME", other, 7);
    return 0;
}

/* Keep the screen on and the console awake through long loads (the prototype's power tick). */
static int power_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        dpl_log_flush();
        sceKernelDelayThread(2 * 1000 * 1000);
    }
    return 0;
}

/* Debug (menu ARENA IN 1 MB BLOCKS, read here at boot; m3, 2026-11-02): the arena as consecutive fixed-address 1 MB
 * kuKernelMemReserve + Commit blocks, the only memory kubridge can protect, so dpl_mmu_debug.c's WRITE WATCH and IMAGE
 * GUARD work. One block a MB bounds kubridge's page-list walk: 5-6 us a protect against 57-245 on one 75 MB block
 * (membench v2.1e, vita/runs/membench_v21). Not GPU-mapped (dpl_render_vgl.c): no default path has the GPU read guest RAM,
 * so the DPL_IDX_DIRECT / DPL_VTX_DIRECT debug paths refuse it. Any failure: the plain arena, and a [fail] line. */
int dpl_arena_1mb = 0;      /* menu row; takes effect at the next boot */
int dpl_arena_blocks = 0;   /* this boot's arena is made of the blocks */
static int opt_saved(const char *key, int dflt)   /* PO-21 (12-14): a saved 0 / 1 row before the menu exists; the file is read once a boot */
{
    static char buf[8192];
    static int got;
    if (!got) got = dpl_safe_read(DPL_ROOT "/options.txt", buf, sizeof buf, NULL, NULL) > 0 ? 1 : -1;   /* ideas_1129 SAFE SAVE: as options_load */
    if (got < 0) return dflt;
    const size_t n = strlen(key);
    for (const char *p = buf; (p = strstr(p, key)); p += n)
        if ((p == buf || p[-1] == '\n') && p[n] == '=') return p[n + 1] == '1';
    return dflt;
}
static int arena_1mb_saved(void) { return opt_saved("arena1mb", 0); }
static int env_on(const char *name) { const char *e = getenv(name); return e && atoi(e); }
static int arena_blocks_make(uint32_t bytes)
{   /* the block list stays local: the blocks live until the process ends */
    enum { MB = 1u << 20, MAX_BLOCKS = 256 };
    if (!kuKernelMemReserve || !kuKernelMemCommit) { dpl_logf("[dpl] [fail] ARENA IN 1 MB BLOCKS: no kubridge stubs: the plain arena\n"); return 0; }
    if (env_on("DPL_IDX_DIRECT") || env_on("DPL_VTX_DIRECT")) { dpl_logf("[dpl] [fail] ARENA IN 1 MB BLOCKS: the DPL_*_DIRECT paths need the GPU map: the plain arena\n"); return 0; }
    const uint32_t n = (bytes + MB - 1u) >> 20;
    if (n > MAX_BLOCKS) { dpl_logf("[dpl] [fail] ARENA IN 1 MB BLOCKS: %u blocks: the plain arena\n", n); return 0; }
    void *probe = NULL;                                   /* a free range: reserved once, freed, reserved again block by block */
    int r = kuKernelMemReserve(&probe, (n + 1u) * MB, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW);
    if (r <= 0 || !probe) { dpl_logf("[dpl] [fail] ARENA IN 1 MB BLOCKS: reserve %u MB 0x%08X (no plugin?): the plain arena\n", n + 1u, (unsigned)r); return 0; }
    sceKernelFreeMemBlock(r);
    const uintptr_t base = ((uintptr_t)probe + MB - 1u) & ~(uintptr_t)(MB - 1u);
    SceUID uid[MAX_BLOCKS];
    uint32_t k = 0;
    for (; k < n; ++k) {
        void *a = (void *)(base + (uintptr_t)k * MB);
        uid[k] = r = kuKernelMemReserve(&a, MB, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW);
        if (r <= 0) break;
        if ((uintptr_t)a != base + (uintptr_t)k * MB) { r = -1; ++k; break; }
        if ((r = kuKernelMemCommit(a, MB, KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE, NULL)) < 0) { ++k; break; }
    }
    if (k < n || r < 0) {
        dpl_logf("[dpl] [fail] ARENA IN 1 MB BLOCKS: block %u of %u at %p: 0x%08X: the plain arena\n", k, n, (void *)base, (unsigned)r);
        while (k) sceKernelFreeMemBlock(uid[--k]);
        return 0;
    }
    g_xram = (uint8_t *)base;
    dpl_logf("[dpl] ARENA IN 1 MB BLOCKS: %u blocks at %p, not GPU-mapped (debug: timings not comparable)\n", n, (void *)base);
    return 1;
}

static int guest_main(SceSize args, void *argp)
{
    (void)args; (void)argp;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    const uint32_t base = DPL_XBE_BASE, size = DPL_XBE_IMAGE;   /* (R479) the one version the recompiled code is made from */

    xk_mem_setup(base, size);
    /* the tick snapshot pool (TICK THREAD ON, dpl_tick.c dpl_snap_pool): arena pages past the guest's, reserved only when
     * the build asks for them (DPL_SNAP_POOL_MB, 0 = none); without room for them the arena is made without the pool */
#ifndef DPL_SNAP_POOL_MB
#define DPL_SNAP_POOL_MB 0
#endif
    xk_mem_set_snap_pool((uint32_t)DPL_SNAP_POOL_MB << 20);
    uint32_t arena = (xk_mem_arena_size() + 0xFFFu) & ~0xFFFu;
    dpl_arena_blocks = arena_1mb_saved() && arena_blocks_make(arena);
    SceUID blk = dpl_arena_blocks ? 0 : sceKernelAllocMemBlock("dpl_arena", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, arena, NULL);
    if (blk < 0 && DPL_SNAP_POOL_MB) {
        dpl_logf("[dpl] [fail] arena with the %u MB tick snapshot pool (%u MB) does not fit (0x%08X): made without the pool\n",
                 (unsigned)DPL_SNAP_POOL_MB, arena >> 20, blk);
        xk_mem_set_snap_pool(0);
        arena = (xk_mem_arena_size() + 0xFFFu) & ~0xFFFu;
        blk = sceKernelAllocMemBlock("dpl_arena", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, arena, NULL);
    }
    if (blk < 0) { dpl_logf("[dpl] arena alloc (%u MB) failed: 0x%08X\n", arena >> 20, blk); return -1; }
    if (!dpl_arena_blocks) sceKernelGetMemBlockBase(blk, (void **)&g_xram);
    xk_mem_bind_arena();
    if (xk_mem_image_lo() != (base & ~0xFFFu) || xk_mem_image_hi() != ((base + size + 0xFFFu) & ~0xFFFu)) {
        dpl_logf("[dpl] FATAL image bounds disagree with base %08X size %X\n", base, size);
        return -1;
    }
    memset(g_xram, 0, arena);
    dpl_render_init(g_xram, arena);                     /* vitaGL, and guest RAM mapped for the GPU */
    {   /* R457 (port, 11-22): COMPILE SHADERS' seen list (the GPU layer, dpl/gxm/xgl_seen.h), loaded once at every boot right
         * after dpl_render_init (vglInitExtended made ux0:data/shader_cache/<title>/), button or not: before the render's first
         * program (program_for's xgl_seen_add) and before SPECIAL CONFIGURATIONS' COMPILE SHADERS (dpl_settings.c). The key
         * version is the render's PROG_KEY_VERSION (dpl_prog_key_version, dpl_render_vgl.c). < 0: no list this boot (the
         * render's adds are dropped, COMPILE SHADERS says so); a version change starts an empty list (logged by the GPU layer). */
        extern const uint32_t dpl_prog_key_version;
        const int seen = xgl_seen_load(dpl_prog_key_version);
        if (seen < 0) dpl_logf("[dpl] [fail] COMPILE SHADERS: xgl_seen_load(key version %u) returned %d: no seen list this boot\n",
                               (unsigned)dpl_prog_key_version, seen);
        else dpl_logf("[dpl] COMPILE SHADERS: seen list loaded, %d programs (key version %u)\n", seen,
                      (unsigned)dpl_prog_key_version);
        if (seen >= 0) dpl_first_seeds(); }                /* port (12-26): and the programs that come with the port */
    dpl_loading(5);
    dpl_first_files();                                  /* port (12-26): folders and the prototype's lists, also when the game's files are not there yet */
    dpl_loading(10);
    { extern void dpl_settings_prepare(void); dpl_settings_prepare(); }   /* r324: L + R watched while the image loads */
    uint8_t *dst = g_xram + xk_mem_image_arena_offset();
    if (!load_program(dst)) return -1;
    dpl_logf("[dpl] arena %u MB at %p, image %u KB at %08X, %u ms\n", arena >> 20, g_xram, size >> 10, base,
             (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000));

    dpl_loading(35);
    if (!dpl_settings_boot()) return -1;                /* the font, the shaders of a first start, r321: SPECIAL CONFIGURATIONS (LiveArea button or L + R) */
    {   /* R443 (port, 11-15): PAD RECORD / PAD REPLAY's BOOT START (the rows' AT NEXT BOOT, vita/xk_os_vita_dpl.c dpl_pad_boot):
         * pad_boot.txt read once and renamed pad_boot.done, FIXED DT's rate set (dpl_fixdt_hz) and the run armed at frame 0, the
         * first frame started after boot. Here, before the guest's first instruction (xk_init / the entry thread below): its CRT
         * cookie (0x27723F) reads QPC before main, where FIXED DT's clock starts. No pad_boot.txt: one failed open, no line. */
        extern void dpl_pad_boot(void) __attribute__((weak));
        if (dpl_pad_boot) dpl_pad_boot(); }
    sceIoMkdir(DPL_ROOT "/save", 0777);
    extern void xv_trace_init(void) __attribute__((weak));
    if (xv_trace_init) xv_trace_init();
    xk_init(base, size, xv_game_tls_dir, DPL_ROOT "/game", DPL_ROOT "/save");
    if (!xk_thread_create(0x10000, 0, xv_entry_point, 0, 0, 0)) { dpl_logf("[dpl] entry thread create failed\n"); return -1; }
    dpl_logf("[dpl] running the recompiled game (entry %08X)\n", xv_entry_point);
    xk_run_until_idle();
    dpl_logf("[dpl] the game returned\n");
    dpl_log_flush();
    return 0;
}

int main(void)
{
    sceIoMkdir(DPL_ROOT, 0777);
    /* R442: keep the last 2 launches' logs - dpl_log_open truncates dpl.log, and a relaunch away from FTP lost it.
       dpl.log -> dpl_prev.log -> dpl_prev2.log, only when dpl.log holds something; the result goes in after the build line.
       ideas_1129 RESTART NOW (Port, rev 2; the coordinator's Q19): -> dpl_prev3.log too, the last 3 launches' logs kept, so a
       sitting's RESTART NOW boots (SR1 makes 3) lose no log before the Port's pull. */
    SceIoStat keep_st;
    int keep_rm = 1, keep_r3 = 1, keep_r2 = 1, keep_r1 = 1;   /* 1 = not tried */
    if (sceIoGetstat(DPL_ROOT "/dpl.log", &keep_st) >= 0 && keep_st.st_size > 0) {
        keep_rm = sceIoRemove(DPL_ROOT "/dpl_prev3.log");
        keep_r3 = sceIoRename(DPL_ROOT "/dpl_prev2.log", DPL_ROOT "/dpl_prev3.log");
        keep_r2 = sceIoRename(DPL_ROOT "/dpl_prev.log", DPL_ROOT "/dpl_prev2.log");
        keep_r1 = sceIoRename(DPL_ROOT "/dpl.log", DPL_ROOT "/dpl_prev.log");
    }
    dpl_log_open(DPL_ROOT "/dpl.log");
    atexit(dpl_log_sync);
    {   /* r374 K5d: the last run's crash record into the log, then the kubridge data-abort handler (dpl_crash.c) */
        extern void dpl_crash_report_last(void); extern int dpl_crash_init(void); extern int dpl_crash_handler;
        dpl_crash_report_last(); if (dpl_crash_handler) dpl_crash_init(); }
    {   /* r379: libperf's modules when the saved PMU COUNTERS row is on - before any port thread (dpl_pmu.c) */
        extern void dpl_pmu_boot(void) __attribute__((weak));
        if (dpl_pmu_boot) dpl_pmu_boot(); }
    scePowerSetArmClockFrequency(444); scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222); scePowerSetGpuXbarClockFrequency(166);
#ifdef DPL_FASTMEM_BUILD   /* R441: CMake DPL_GEN_FASTMEM=ON appends it to this file only */
    dpl_logf("[dpl] build " DPL_BUILD_LABEL " (FASTMEM on)\n");
#else
    dpl_logf("[dpl] build " DPL_BUILD_LABEL "\n");
#endif
    if (keep_r1 == 1) dpl_logf("[dpl] last logs: dpl.log was missing or empty, nothing to keep\n");
    else if (keep_r1 < 0) dpl_logf("[fail] last logs: dpl.log -> dpl_prev.log rename %08X - the last log was lost\n", (unsigned)keep_r1);
    else dpl_logf("[dpl] last logs kept: dpl_prev.log, dpl_prev2.log %s, dpl_prev3.log %s (remove %08X, rename %08X, %08X)\n",
                  keep_r2 >= 0 ? "too" : "none (no older log)", keep_r3 >= 0 ? "too" : "none", (unsigned)keep_rm, (unsigned)keep_r2,
                  (unsigned)keep_r3);   /* ideas_1129 RESTART NOW (rev 2, Q19): the third log */
    dpl_logf("[dpl] Driver: Parallel Lines (Xbox retail) - Xita-style port; CPU %d MHz, bus %d, GPU %d\n",
             scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency());
    load_env();
    dpl_log_syscensus();   /* QC0 (11-29): the taiHEN config this launch ran with, the time since the Vita started */
    dpl_log_space_ahead(opt_saved("logahead", dpl_log_ahead) && opt_saved("logfile", 0));   /* PO-21 (12-14): LOG SPACE AHEAD; not when LOG FILE is OFF */

    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c */
    SceUID pt = dpl_cores_create ? dpl_cores_create("dpl_power", power_thread, 0x10000100, 0x4000, 2 /* DPL_ROLE_HELPER */)
                                 : sceKernelCreateThread("dpl_power", power_thread, 0x10000100, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (pt >= 0) sceKernelStartThread(pt, 0, NULL);
    /* r290: the VM attribute (dpl_vmprof.c: the guest thread can be sampled), a plain retry when refused */
    extern int dpl_vmprof_attr(void) __attribute__((weak));
    extern void dpl_vmprof_attr_failed(const char *, int) __attribute__((weak));
    const int vm_attr = dpl_vmprof_attr ? dpl_vmprof_attr() : 0;
    SceUID gt = sceKernelCreateThread("dpl_guest", guest_main, 0x10000100, 2 * 1024 * 1024, vm_attr, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    if (gt < 0 && vm_attr) {
        if (dpl_vmprof_attr_failed) dpl_vmprof_attr_failed("dpl_guest", gt);
        gt = sceKernelCreateThread("dpl_guest", guest_main, 0x10000100, 2 * 1024 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    }
    if (gt < 0) { dpl_logf("[dpl] guest thread create failed 0x%08X\n", gt); dpl_log_flush(); sceKernelExitProcess(0); }
    {   extern void dpl_cores_watch(const char *, int, int) __attribute__((weak));   /* dpl_cores.c: timed with the game */
        if (dpl_cores_watch) dpl_cores_watch("guest", gt, 0 /* DPL_ROLE_GAME */); }
    sceKernelStartThread(gt, 0, NULL);
    sceKernelWaitThreadEnd(gt, NULL, NULL);
    dpl_log_sync();
    sceKernelExitProcess(0);
    return 0;
}
