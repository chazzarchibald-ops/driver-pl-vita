/* dpl_m6_occ.h - OCCLUSION SHAPES NATIVE (M6, ADD96 BA371): dpl_m6_occ_hle.c. First line of xv_hle_DplOcc1E1970: DPL_OCC_TRY(c); */
#ifndef DPL_M6_OCC_H
#define DPL_M6_OCC_H
extern int dpl_occ_nat;            /* 0 (default) = the typed body, on = the native */
extern uint32_t dpl_occ_n[8];
int dpl_occ_row(xctx *restrict c); /* 1 = done, 0 = given back, nothing written */
#define DPL_OCC_TRY(c) do { if (dpl_occ_nat && dpl_occ_row(c)) return; } while (0)
#endif
