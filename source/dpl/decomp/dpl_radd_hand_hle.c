/* VEHICLE JOB BY HAND (recchain RC-29 step 1, 2026-12-23): the vehicle job's record builder, the SPAN BUILD (dpl_radd_span_hle.c), compiled once more with
 * RN_HAND. `int dpl_vehjob_hand` (dpl_radd_native_hle.c; menu VEHICLE JOB BY HAND; 1 on the Vita, 0 in the PC tests) picks this copy once a job.
 *   - the allocation 0x24D13E, the clone 0x24D0AF and the light set's first values: through the record's own host pointer;
 *   - copies straight from page to page;
 *   - the functions written by hand test a component ONCE (RN_COMP: all its bytes in the part's own records below its last allocation, else the job is refused and
 *     runs for real, as before) and then store without a check; the machine-made component copies keep their check at every store.
 * The records, their order, the serials, the queue appends and the operation log are the span build's, byte for byte. Touch this file whenever dpl_radd_native_hle.c or
 * dpl_radd_span_hle.c changes. */
#define RN_HAND 1
#if defined(XH_HARNESS)
#include <stdlib.h>
extern int dpl_vehjob_hand;
/* planted faults (XH_VJ_HDMUT): 1 every 16th component 3 starts 20h before the end of the last block (must be refused), 2 the same with the component check off, 3 a clone's
 * components 4 bytes on, 4 the +48h count not counted, 5 a clone's serial not listed, 7 the light set's last 10h bytes not cleared */
int dpl_radd_hand_slip;
static __attribute__((constructor)) void rn_hand_env(void) { const char *e = getenv("XH_VJ_HAND"); if (e) dpl_vehjob_hand = atoi(e); e = getenv("XH_VJ_HDMUT"); if (e) dpl_radd_hand_slip = atoi(e); }
#endif
#include "dpl_radd_span_hle.c"
