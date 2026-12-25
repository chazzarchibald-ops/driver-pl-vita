/* dpl_cores.h - where the port's threads run (the core layout) and how busy each core is (dpl_cores.c). */
#ifndef DPL_CORES_H
#define DPL_CORES_H

enum {
    DPL_ROLE_GAME,      /* the guest's threads (fibers): core 0, never moved */
    DPL_ROLE_RENDER,    /* the render thread (vitaGL, the draw passes) */
    DPL_ROLE_HELPER,    /* logger, power monitor, movie audio: background work no frame waits for */
    DPL_ROLE_MUSIC,     /* the WMA music decoder */
    DPL_ROLE_WORKER,    /* the decomp's parallel worker (dpl_par) */
    DPL_ROLE_TICK,      /* the game's tick (planned) */
    DPL_ROLE_REGION,    /* the draw passes' own thread (dpl_offload.c, DRAW PASSES 'ON (OWN CORE)'): guest code recording the ring */
    DPL_ROLE_WORKER2,   /* r287: dpl_par's second worker (typed parts): another core than the first's */
    DPL_ROLES
};
enum { DPL_LAYOUT_CLASSIC, DPL_LAYOUT_HALO };

#include <psp2/kernel/threadmgr.h>
int dpl_cores_create(const char *name, SceKernelThreadEntry entry, int priority, int stack, int role);   /* made on its core */
int dpl_cores_mask(int role);                                  /* the affinity mask a role's thread is made with */
void dpl_cores_watch(const char *name, int thid, int role);   /* a thread to place and to time */
void dpl_cores_set_layout(int layout);                         /* the menu's CORE LAYOUT */
int dpl_cores_layout(void);
int dpl_cores_role_core(int role);                             /* the core a role's thread is on now; -1 not known */
int dpl_cores_cpu3(void);                                      /* CPU 3 (CapUnlocker): 1 given, 0 refused, -1 not asked */
void dpl_cores_report(double frames);                          /* the renderer's 5 s stats */

#endif
