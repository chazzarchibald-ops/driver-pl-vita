/* dpl_vehlate.h - VEHICLE JOB LATE JOIN's gates for the timed copies in dpl_vehlaterows_hle.c (dpl_vehloop_par_hle.c): the end
 * of slot 3's occluder clear left to the join; a chunk load or unload, the sector list's listener, a restart's masks and a prop's taking wait for the job's end. */
#ifndef DPL_VEHLATE_H
#define DPL_VEHLATE_H
int dpl_vl_occ_gate(xctx *restrict c);
int dpl_vl_chunk_gate(xctx *restrict c);
int dpl_vl_prop_gate(xctx *restrict c);
#endif
