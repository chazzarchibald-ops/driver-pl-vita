/* dpl_member_rows.h - MEMBER ROWS (material 12-14, MA-22): src/dpl_member_rows_hle.c, called by src/dpl_drawrun_hle.c */
#ifndef DPL_MEMBER_ROWS_H
#define DPL_MEMBER_ROWS_H
enum { MR_HANDLES = 22 };
enum { MR_N_TAKEN, MR_N_REFUSED, MR_N_RUNS, MR_N_UNKNOWN, MR_N_CHECKED, MR_N_DIFFER, MR_N_NOTCOMP };   /* dpl_member_n[]: draws taken, refused; runs resolved, with an object it does not know; VERIFY checked, different, not compared (no pass) */
typedef struct { uint32_t *v; uint32_t g; uint8_t slot, n, id; } mr_entry;              /* an effect value's words (host, guest), the registers they go to, the first handle with this value */
typedef struct {                                                                          /* one run of the draw loop, on its stack; st = 0 at the start */
    int st, light; uint32_t proj, fx, t, gw[5], psl, sent; mr_entry e[MR_HANDLES]; uint32_t sh[MR_HANDLES][16];   /* (gw, sh: VERIFY's copies) */
} mr_run;                                                                                 /* (proj: 266290 only, the projected light [rec+84h] of the draw before; the run loop sets it after each draw; psl, sent: 266DD0 only, the light's pixel constant handle, the light whose rows this run has sent) */
extern int dpl_member_rows;            /* 0 OFF, 1 ON, 2 VERIFY */
extern int dpl_member_rows_proj;       /* routine 266290 too (the city at night): 0 OFF, 1 on, as dpl_member_rows says */
extern int dpl_member_rows_inst;       /* routine 266DD0 too (the lit instances with a colour of their own): 0 OFF, 1 on, as dpl_member_rows says */
enum { MR_K_265750 = 0, MR_K_265ED0, MR_K_266290, MR_K_266DD0 };                                       /* `own`: the routine's wrapper */
int dpl_member_rows_do(xctx *restrict c, mr_run *o, uint32_t S, uint32_t rec, int own);       /* 1 params and commit are done; 0 nothing happened */
int dpl_member_rows_predict(xctx *restrict c, mr_run *o, uint32_t S, uint32_t rec, int own);
void dpl_member_rows_check(xctx *restrict c, mr_run *o);
#endif
