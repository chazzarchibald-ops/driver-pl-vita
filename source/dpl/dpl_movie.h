/* dpl_movie.h - one Bink movie, decoded by FFmpeg and heard through the console's own sound output.
 *
 * The Xita build's version of ..\..\dpl_retail\src\dpl_movie.c: the movie is read through one of Xita's
 * open files (xk_os_read on the xk_file the game's handle stands for), at explicit offsets from where the
 * game had seeked it, so it comes straight out of the archive. The guest side (the game's seven Bink calls)
 * is dpl_bink_hle.c. */
#ifndef DPL_MOVIE_H
#define DPL_MOVIE_H
#include <stdint.h>

typedef struct xk_file xk_file;
typedef struct dpl_movie dpl_movie;

typedef struct dpl_movie_info {
    int width, height, frames;
    int fps_num, fps_den;
    int tracks;                     /* audio tracks in the file */
    uint32_t size;                  /* file bytes, header included */
} dpl_movie_info;

/* The movie starting at byte `base` of `f`; plays the audio track whose Bink ID is `track_id`
 * (-1: none). NULL when it can't be opened. */
dpl_movie *dpl_movie_open(xk_file *f, uint64_t base, int track_id, dpl_movie_info *info);
/* Decode up to frame n (1-based); going back rewinds. 0 when there. */
int  dpl_movie_goto(dpl_movie *m, int n);
/* 1 while frame n is not due yet (the clock is the sound, else the wall clock). */
int  dpl_movie_wait(dpl_movie *m, int n);
/* The decoded picture's size; 0 while nothing has been decoded. */
int  dpl_movie_picture(dpl_movie *m, int *width, int *height);
/* Row `row` of the current picture as 4:2:2 (YUY2, or UYVY), width & ~1 texels: 2 bytes a texel. */
void dpl_movie_row_422(dpl_movie *m, int row, uint8_t *dest, int uyvy);
/* The current picture as YUV 4:2:0 planes into a GXM YUV420P3 layout: rows lines of y_pitch bytes of Y at y,
 * then the half-size U and V planes at u and v (uv_pitch bytes a line). */
void dpl_movie_copy_planes(dpl_movie *m, uint8_t *y, int y_pitch, uint8_t *u, uint8_t *v, int uv_pitch, int rows);
/* 32768 is full volume. */
void dpl_movie_set_volume(dpl_movie *m, int volume);
/* r326, for the settings screen's player only: pause / resume where it is; jump to frame n (sound back in step) */
void dpl_movie_pause(dpl_movie *m, int on);
int  dpl_movie_seek(dpl_movie *m, int n);
int  dpl_movie_frame(dpl_movie *m);              /* the frame decoded now (1-based, 0 none) */
int  dpl_movie_paused(dpl_movie *m);
void dpl_movie_close(dpl_movie *m);

#endif
