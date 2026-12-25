/* dpl_hitch.h - R443 (port, 11-15): HITCH LOG (dpl_hitch.c): what each frame's time went to, for the slow frames.
 *
 * dpl_hitch.c keeps a record a frame in a RAM ring and prints the [hitch] lines every 5 s while the menu's HITCH LOG
 * (key "hitch", int dpl_hitch_log, default 0) is on. The counters it reads are running totals, never reset, kept by the
 * files that own them; the functions below are theirs, and dpl_hitch.c calls each through a weak reference (a build
 * without one prints n/a for its fields). All of them are called on core 0's game thread, at the frame start. */
#ifndef DPL_HITCH_H
#define DPL_HITCH_H
#include <stdint.h>

/* dpl_hitch.c */
void dpl_hitch_frame(void);          /* dpl_menu_frame_start (core 0, once a frame, first): the frame's record; off: one load */
void dpl_hitch_menu_ran(void);       /* dpl_menu_frame: the options menu held the game in this frame (its record is left out) */

/* dpl_offload.c: the draw passes' waits and copies on core 0 and the region's time on its own thread, us since boot */
typedef struct {
    uint64_t fs_join_us;             /* region N-1 joined at the frame start (join_at(0), core 0) */
    uint64_t join_us;                /* every region join (join_at 0..4: frame start, early, tick batch, tick guard, order test) */
    uint64_t handoff_wait_us;        /* the hand-off's wait for the region before, and SYNC TEST's wait (core 0) */
    uint64_t prep_us;                /* the hand-off's publish + prepare (the staging copies, core 0) */
    uint64_t rgj_us;                 /* the region guard's waits (dpl_offload_rg_join: the game or the tick thread) */
    uint32_t region_us;              /* the regions' time on the thread that ran them (core 2 / the render thread; wraps) */
    uint32_t mode;                   /* DRAW PASSES: 0 game core, 1 sync test, 2 render thread, 3 own core */
} dpl_hitch_offload_t;
void dpl_offload_hitch_totals(dpl_hitch_offload_t *out);

/* vita/xk_os_vita_dpl.c: the game thread's file time, us since boot (reads always; opens, stats and writes only while
 * the log is on), and the slowest open since the last call (taken: the next call starts again) */
typedef struct {
    uint64_t read_us, open_us, stat_us, write_us;
    uint32_t reads, opens;
    uint32_t slow_us;                /* the slowest open since the last call, 0 none */
    char slow_name[24];              /* its file name (the path's last part, cut to fit) */
} dpl_hitch_io_t;
void xk_os_hitch_io(dpl_hitch_io_t *out);
uint32_t xk_os_audio_lock_wait_us(void);   /* vita/xk_os_vita_dpl.c: the game thread's dpl_audio lock waits, us (wraps) */

/* dpl_asyncrd.c: the game thread's waits for ASYNC ARCHIVE READS in flight (a close, a row that blocks them), us */
uint64_t dpl_asyncrd_wait_us(void);

#endif
