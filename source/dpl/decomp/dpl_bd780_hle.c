/* dpl_bd780_hle.c - M4 (STAGED in experiments/m4_pipeline/b9/staged_timer; see dpl_bd780.h): the world update
 * timer's hooks - the port's pre / post around the tick, and the 5 s report of the timed copy's sums. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_bd780.h"

/* the timed copy's sums (src/dpl_bd780split_hle.c) */
extern uint64_t dpl_tbd780_us[29];
extern uint32_t dpl_tbd780_n[29];
extern uint64_t dpl_tbd780_total_us;
extern uint32_t dpl_tbd780_calls;

void (*dpl_bd780_hook_pre)(void);
void (*dpl_bd780_hook_post)(void);

/* 0xBD8D5 (esp at its return address 0xBD8D8, the tick's two arguments above it) */
void dpl_vc_bd780_tick(xctx *c, uint32_t target)
{
    if (dpl_bd780_hook_pre) dpl_bd780_hook_pre();
    xv_call(c, target);
    if (dpl_bd780_hook_post) dpl_bd780_hook_post();
}

/* the call sites the line names (dpl_tbd780_names[k]); the rest are summed as "other" */
static const struct { unsigned k; const char *name; } g_sites[] = {
    { 22, "tick" },           
    { 7, "B9390" },          /* 0xBD7DB: per-tick object update (+B7EE0 -> D2F00) */
    { 25, "B9580" },
    { 4, "11DAB0" },         /* 0xBD7C3: the effects step */
    { 24, "1C7780" },        /* 0xBD8DF: the camera update */
    { 23, "1C6420" },
    { 12, "BD832" },          
    { 21, "BD210" },
    { 3, "B75A0" },
};

static double ms(uint64_t us, uint32_t frames) { return (double)us / 1000.0 / (double)frames; }

int dpl_bd780_report(char *buf, size_t size, uint32_t frames)
{
    if (!buf || !size) return 0;
    buf[0] = 0;
    if (!dpl_tbd780_calls || !frames) return 0;
    uint64_t named = 0;
    int n = snprintf(buf, size, "[bd780] world update %.2f ms/frame (%.1f calls/frame):",
                     ms(dpl_tbd780_total_us, frames), (double)dpl_tbd780_calls / (double)frames);
    for (unsigned i = 0; i < sizeof g_sites / sizeof g_sites[0]; ++i) {
        named += dpl_tbd780_us[g_sites[i].k];
        if (n >= 0 && (size_t)n < size)
            n += snprintf(buf + n, size - (size_t)n, " %s %.2f", g_sites[i].name, ms(dpl_tbd780_us[g_sites[i].k], frames));
    }
    uint64_t sites = 0;
    for (unsigned k = 0; k < 29u; ++k) sites += dpl_tbd780_us[k];
    if (n >= 0 && (size_t)n < size)   /* other call sites; own = 0xBD780's code between its calls (plus timer cost) */
        n += snprintf(buf + n, size - (size_t)n, " other %.2f own %.2f", ms(sites - named, frames),
                      ms(dpl_tbd780_total_us > sites ? dpl_tbd780_total_us - sites : 0u, frames));
    memset(dpl_tbd780_us, 0, sizeof dpl_tbd780_us);
    memset(dpl_tbd780_n, 0, sizeof dpl_tbd780_n);
    dpl_tbd780_total_us = 0;
    dpl_tbd780_calls = 0;
    return n < 0 ? 0 : (size_t)n < size ? n : (int)size - 1;
}
