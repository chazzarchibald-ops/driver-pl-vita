/* dpl_fastcopy.h - r338: force-included (vita/CMakeLists.txt, -include) into the job runtimes' sources (the physics
 * job, group G, M7's AI job, the tick snapshot) so their 4096-byte memcpy / memcmp go to dpl_page_copy / dpl_page_cmp
 * (dpl_jobs.c: NEON under FAST PAGE COPIES, else the C library's) with no change to the decomp's files. Only calls
 * whose size is the constant 4096 are routed; everything else is the C library's call as written. */
#ifndef DPL_FASTCOPY_H
#define DPL_FASTCOPY_H
#include <string.h>
void *dpl_page_copy(void *dst, const void *src);
int dpl_page_cmp(const void *a, const void *b);
#define memcpy(d, s, n) (__builtin_constant_p(n) && (n) == 4096u ? dpl_page_copy((d), (s)) : memcpy((d), (s), (n)))
#define memcmp(a, b, n) (__builtin_constant_p(n) && (n) == 4096u ? dpl_page_cmp((a), (b)) : memcmp((a), (b), (n)))
#endif
