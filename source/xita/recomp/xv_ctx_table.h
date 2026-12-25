/* xv_ctx_table.h - per-context page tables (r284; the coordinator's API, 2026-10-22) for code that runs guest code on a
 * context of its own with some pages private: dpl_par's typed parts (recchain's ordered loops: the real stack's pages
 * and the loop's statics as private copies at the same guest addresses) and the M3 experiment's copy-on-first-write.
 * Implemented in kernel/xk_mem.c, beside g_xpt and its writers.
 *
 * A table is a host copy of g_xpt (1M entries, arena offsets) that the page-table writers keep in step - every
 * mapping change of g_xpt reaches every live table - except at its private pages, which stay where the owner put
 * them. Contexts use one through xctx.xpt (builds with XV_CTX_XPT; elsewhere the generated code reads g_xpt).
 *
 * Thread rules: new / free / private / shared on the owning thread or before dispatch; the writers' update runs on
 * whichever thread maps and only touches non-private entries (both under the memory module's lock).
 * Private pages live in the arena (tables hold arena offsets): xv_ctx_pages_alloc takes them from the snapshot pool
 * (xk_mem_snap_pool: arena pages past the trash page; DPL_SNAP_POOL_MB), which TICK THREAD ON's snapshot also uses -
 * don't run both at once. The caller copies page contents itself (it knows when). */
#pragma once
#include <stdint.h>

uint32_t *xv_ctx_table_new(void);              /* a copy of g_xpt, kept in step (except private pages); NULL: no room */
void      xv_ctx_table_free(uint32_t *t);
uint32_t  xv_ctx_pages_alloc(uint32_t n);       /* n contiguous arena pages for private copies: the arena offset, 0 none */
void      xv_ctx_pages_free(uint32_t off, uint32_t n);
uint32_t  xv_ctx_pool_base(void);               /* the pool's first arena offset (every private page is at or above it) */
void      xv_ctx_table_private(uint32_t *t, uint32_t vpage, uint32_t n, uint32_t arena_off);  /* t[vpage+i] = arena_off + i*4096 */
void      xv_ctx_table_shared(uint32_t *t, uint32_t vpage, uint32_t n);                        /* back to g_xpt's entries */

/* r284: more than one page-table write hook (the old single xk_map_hook stays, called first): fn(vpage, arena_off)
 * after g_xpt[vpage] changed; up to 4; 0 = registered */
int  xk_map_hook_add(void (*fn)(uint32_t vpage, uint32_t arena_off));
void xk_map_hook_remove(void (*fn)(uint32_t vpage, uint32_t arena_off));
