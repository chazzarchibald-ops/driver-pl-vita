/* dpl_props_piece.h - PIECES TEST FIRST (material, 2026-11-11): the entry gate of the smash pieces' draw copy
 * src/dpl_props_piece_hle.c (xv_hle_DplT0019E500Timed, timed_copy.py --entry-gate 19E500=DPL_PIECE_GATE:8). The gate is
 * src/dpl_props_piecegate.c: 1 = run the copy (the lift, verbatim), 0 = the piece is culled, return as its ret 8 would. */
#ifndef DPL_PROPS_PIECE_H
#define DPL_PROPS_PIECE_H
#include <stdint.h>
int dpl_piece_gate(xctx *c);
#define DPL_PIECE_GATE(c) dpl_piece_gate(c)
extern int dpl_piece_first;                       /* menu "piecefirst": 0 the lift as ever (default), 1 test first */
extern uint32_t dpl_piece_calls, dpl_piece_culled;   /* the 5 s log line's counters (cumulative) */
#endif
