/* dpl_freecam_hle.c - the port's free camera: see src/dpl_freecam.h. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_freecam.h"

uint32_t dpl_offload_port_galloc(uint32_t bytes, uint32_t align);   /* the port's guest allocation (once) */

int dpl_freecam = 0;
int dpl_freecam_view = 3;
float dpl_freecam_m[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
uint32_t dpl_freecam_uses;          /* statistics: setter calls given the free camera */
static uint32_t g_freecam_buf;      /* guest copy of dpl_freecam_m (allocated at the first use) */

uint32_t dpl_freecam_arg(xctx *c, uint32_t live)
{
    DPL_LOCAL_BASES(c);
    if (dpl_freecam_view < 0 || dpl_freecam_view > 15) return live;
    const uint32_t view = X_M32(0x0039FC34u + 0x44u + 4u * (uint32_t)dpl_freecam_view);
    if (!view || c->r[1] != view - 0x80u) return live;               /* another view: its own camera */
    if (!g_freecam_buf) g_freecam_buf = dpl_offload_port_galloc(64u, 16u);
    if (!g_freecam_buf) return live;
    for (uint32_t i = 0; i < 16u; ++i) { uint32_t u; memcpy(&u, &dpl_freecam_m[i], 4); X_W32(g_freecam_buf + 4u * i) = u; }
    ++dpl_freecam_uses;
    return g_freecam_buf;
}
