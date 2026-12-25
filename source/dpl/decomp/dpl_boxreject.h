/* BOX REJECT (P2, A11, 2026-11-12): the conservative face-axes reject in front of 0x18450's sub-box box tests.
 * dpl_boxreject_hle.c has the description; the typed 0x18450 (xv_hle_DplNp18450, dpl_narrow_hle.c) calls dpl_box_reject at its
 * call 0x186E7, and its own copy of 0x2EC50 (xv_hle_DplNp2EC50) skips 0x2F0E0's test while dpl_boxrej_skip is set (hashed
 * post-edits made by mk_narrow.py). */
#ifndef DPL_BOXREJECT_H
#define DPL_BOXREJECT_H
#include <stdint.h>
#include "xv_x86rt.h"

extern int dpl_boxreject;                                  /* menu "boxreject": 0 off, 1 on (default since 11-13) */
extern uint32_t dpl_boxreject_calls, dpl_boxreject_rejected;
extern int dpl_boxrej_skip;                                /* set around a rejected pair's call (dpl_narrow_hle.c's post-edits) */
extern int dpl_boxrej_skipcall;                            /* menu "boxskip": 0 off, 1 REJECT SKIPS THE CALL (default since 11-16) */
extern uint32_t dpl_boxrej_skipped;
/* REJECT SKIPS THE CALL (dpl_boxreject_hle.c): esp = the esp of 0x18450's sub-box call at 0x186E7 */
int dpl_boxrej_next(xctx *restrict c, uint32_t esp);       /* the next sub-box call in loop order: 0 none, 1 box-box, 2 other */
int dpl_boxrej_skip_ok(xctx *restrict c, uint32_t esp);    /* 1: not the last, and the next call box-box */
void dpl_boxrej_skip_call(xctx *restrict c, uint32_t esp, uint32_t ebx, uint32_t bbox, int rejected);
/* 1: the face test separates the pair (the call then runs with dpl_boxrej_skip); 0: the call as ever. Writes nothing. */
int dpl_box_reject(xctx *restrict c, uint32_t abox, uint32_t amat, uint32_t bbox, uint32_t bmat, uint32_t buf);
/* the post-edit's guard: on the device the switch first (no call when off); in the harness always the call, so the gate's
 * input hook (the fuzz) runs in both of its runs */
#if defined(XH_HARNESS)
#define DPL_BOXREJ_TRY 1
extern int dpl_boxreject_mut;                              /* the gate's mutants (dpl_boxreject_hle.c) */
extern void (*dpl_boxreject_post_hook)(xctx *c, uint32_t after);   /* after a rejected pair's call; after = esp then */
extern void (*dpl_boxreject_after_hook)(xctx *c);          /* after every other sub-box call (the gate's write set) */
extern int dpl_boxrej_skip_mut;                            /* the skip gate's mutants */
extern void (*dpl_boxrej_skip_pre_hook)(xctx *c, uint32_t esp, int rejected);
extern void (*dpl_boxrej_skip_post_hook)(xctx *c, uint32_t esp);
#else
#define DPL_BOXREJ_TRY dpl_boxreject
#endif
#endif
