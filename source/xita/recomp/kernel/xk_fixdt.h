/* R443 (port, 11-15): FIXED DT. The one place the port reads the replay's virtual clock V (Recchain's
 * dpl/decomp/dpl_fixeddt_hle.c, staged_fixdt). Weak references until that package is linked: absent, or dpl_fixdt_hz == 0,
 * = OFF = today's clocks. V is in guest ticks (733,333,333 a second: us = V * 3 / 2200, 100 ns = V * 3 / 220) and only the
 * game thread moves it. A value the guest sees is computed from V on the game thread, inside the guest's own call; a host
 * thread (the mixer) may read V to pace itself only. Users: xk_thread.c (kernel clocks), xd3d.c / xd3d_dpl.inc (DirectSound),
 * dpl_wma_hle.c (music end), dpl_bink_hle.c (movies), dpl_menu.c (refused rows), xk_file.c (file times), xk_mem.c (kalloc
 * off core 0's fibers: evidence). The Windows host build has no package and defines `weak` away (host/CMakeLists.txt), so
 * there it is always OFF and references nothing. */
#ifndef XK_FIXDT_H
#define XK_FIXDT_H
#include <stdint.h>

#if !defined(XV_HOST_WIN32)
extern int dpl_fixdt_hz __attribute__((weak));
extern uint64_t dpl_fixdt_now(void) __attribute__((weak));
extern uint64_t dpl_fixdt_frame_now(void) __attribute__((weak));
/* on: off costs the link-time address test, one load and one predictable branch */
static inline int xk_fixdt_on(void) { return &dpl_fixdt_hz && __builtin_expect(dpl_fixdt_hz != 0, 0) && dpl_fixdt_now; }
static inline int xk_fixdt_hz(void) { return &dpl_fixdt_hz ? dpl_fixdt_hz : 0; }
static inline uint64_t xk_fixdt_now(void) { return dpl_fixdt_now ? dpl_fixdt_now() : 0; }   /* V (call when on) */
/* R443 (port, 11-15): Vloop, V at the main loop's last advance (0x1DBBE8): one fixed step more each timed iteration, so a
 * change marks a new main-loop iteration (dpl_bink_hle.c's 4-poll rule). 0 before the loop's first call, and without
 * dpl_fixdt_frame_now (call when on). */
static inline uint64_t xk_fixdt_frame_now(void) { return dpl_fixdt_frame_now ? dpl_fixdt_frame_now() : 0; }
#else
static inline int xk_fixdt_on(void) { return 0; }
static inline int xk_fixdt_hz(void) { return 0; }
static inline uint64_t xk_fixdt_now(void) { return 0; }
static inline uint64_t xk_fixdt_frame_now(void) { return 0; }
#endif

/* R443 (port, 11-15): the guest's date while FIXED DT is on: 2026-01-01 00:00:00 UTC, 100 ns since 1601 (116444736000000000
 * + 1767225600 x 10^7). KeQuerySystemTime (xk_thread.c: this + V * 3 / 220) and every file time (xk_file.c: this) read the
 * one value, so they agree. Both builds (the host's xk_thread.c / xk_file.c use it too). */
#define XK_FIXDT_DATE 134116992000000000ull

#endif
