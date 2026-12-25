/* dpl_boxes.h - PH-33 piece 2: the prop pairs' natives (dpl_boxes_hle.c). A row's first line is BX_TRY(18450): it returns from the row when the native did the
 * work; otherwise the typed body runs as before. Core 0's own code only: in a worker's copy of these files the macro is empty. */
#ifndef DPL_BOXES_H
#define DPL_BOXES_H
enum { BX_18450, BX_WALK, BX_BROAD, BX_N_ROOTS };
extern int dpl_boxes_native;
extern uint32_t dpl_boxes_n[BX_N_ROOTS], dpl_boxes_back[BX_N_ROOTS];
int bx_18450(xctx *c); int bx_WALK(xctx *c); int bx_BROAD(xctx *c);
#if defined(XH_HARNESS)
extern int (*dpl_boxes_check)(xctx *c, int k);       /* (tests/t_lod_boxes.c) */
#define BX_RUN(k) (dpl_boxes_check ? dpl_boxes_check(c, BX_##k) : bx_##k(c))
#else
#define BX_RUN(k) bx_##k(c)
#endif
#if defined(DPL_WORKER) || defined(DPL_WORKER_COPY) || defined(DPL_PART_MARKS) || defined(XV_ICALL_OFF)
#define BX_TRY(k) ((void)0)
#else
#define BX_TRY(k) do { if (__builtin_expect(dpl_boxes_native != 0, 0) && BX_RUN(k)) return; } while (0)
#endif
#endif
