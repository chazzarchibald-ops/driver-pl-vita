/* dpl_nearjob.h (M4, BA416 / BA423): NEAR CARS IN THE CAR JOB - what dpl_vehloop_par_hle.c calls (dpl/nearjob/dpl_nearjob_hle.c) */
#pragma once
#include <stdint.h>
#include "xv_x86rt.h"
#if defined(XH_HARNESS)                                /* (the PC harness has no copies: never forked) */
static inline void dpl_nearjob_open(int late) { (void)late; }
static inline void dpl_nearjob_job(void) { }
static inline void dpl_nearjob_join(xctx *c, uint32_t waited) { (void)c; (void)waited; }
static inline int  dpl_nearjob_pending(void) { return 0; }
#else
extern int dpl_nearjob;                                /* 0 off, 1 on, 2 check */
void dpl_nearjob_open(int late);                       /* core 0: the vehicle job forks */
void dpl_nearjob_job(void);                            /* the vehicle job's thread, its own work done */
void dpl_nearjob_join(xctx *c, uint32_t waited);       /* core 0: the vehicle job is joined */
int  dpl_nearjob_pending(void);                        /* core 0: a fork waits for its join */
int  dpl_nearjob_line(char *buf, unsigned cap);        /* the 5 s line */
#endif
