/* COUNTDOWN AT FULL RATE (coordinator 2026-12-24, ADD96 BA427; replaces staged_tick60m's timed copy). NOT EXACT AGAINST THE LIFT when on
 * at 60 Hz: it puts back the time the original has at 120 Hz. Exact when 60 HZ GAME TICKS is off.
 *
 * 0xE8D40 is the step of the mission node MNTYPE_COUNTDOWN_INTRO (vtable 0x2EF938, +0x40): lamps 3, 2, 1, GO, off. All its returns give
 * eax = 0x78, which the periodic list 0xD2F00 takes as the wait before the next step IN TICKS: 1 s at 120 Hz, 2 s at 60 Hz. With 60 Hz on the
 * wait is 0x3C ticks = 1 s. The node enters the list with a wait of 1 tick (0xD3020), so nothing else in it is a tick count.
 *
 * The lift is reached only through the function table (xv_fn_table.c), so the linker's --wrap=f_000E8D40 catches every call: no regen.
 * `int dpl_tick60_count = 1;` (menu COUNTDOWN AT FULL RATE, key count60, default 1 = this initializer; read at each step, five a race). */
#include <stdint.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"

void xk_os_log(const char *fmt, ...) __attribute__((weak));
extern int dpl_tick60;                  /* 60 HZ GAME TICKS at the last boot (dpl_tick60_hle.c) */
int dpl_tick60_count = 1;

void __real_f_000E8D40(xctx *restrict c);
void __wrap_f_000E8D40(xctx *restrict c);
void __wrap_f_000E8D40(xctx *restrict c)
{
    const uint32_t step = X_M32(c->r[1] + 0x4Cu);    /* before the step: 0..4 = lamps 3, 2, 1, GO, off */
    __real_f_000E8D40(c);
    if (dpl_tick60 && dpl_tick60_count && c->r[0] == 0x78u) c->r[0] = 0x3Cu;
    if (xk_os_log) xk_os_log("[count60] race countdown step %u (0-2 lamps, 3 GO, 4 off), the next in %u ticks (60 HZ %d, COUNTDOWN AT FULL RATE %d)\n",
                             (unsigned)step, (unsigned)c->r[0], dpl_tick60, dpl_tick60_count);
}
