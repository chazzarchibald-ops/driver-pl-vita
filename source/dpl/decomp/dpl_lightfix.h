/* dpl_lightfix.h - the light-set fix's exports (src/dpl_lightfix_hle.c, INTEGRATION.md sections 37-39). */
#pragma once
#include <stdint.h>
#include "xv_x86rt.h"

/* (the game's instructions are left out here)
 * or 0x0024D13E / 0x0024D0AF for a component defined at allocation. The port sets dpl_lightfill_frame. */
typedef struct { uint32_t L, frame, ret; } dpl_lightfill_ent;
extern dpl_lightfill_ent dpl_lightfill_ring[64];
extern uint32_t dpl_lightfill_ring_pos, dpl_lightfill_frame;

/* owned light components defined at allocation (1 in the port; the harness clears it per case) */
extern int dpl_light_init;
void dpl_light_init_owned(xctx *restrict c, uint32_t L, uint32_t tag);
/* after a record allocation (0x24D13E) or clone (0x24D0AF): rec = the new record, table = its per-bit size table */
void dpl_light_init_rec(xctx *restrict c, uint32_t rec, uint32_t table, uint32_t tag);
