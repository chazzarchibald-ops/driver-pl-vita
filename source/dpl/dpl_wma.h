/* dpl_wma.h - the game's music, decoded by FFmpeg on a core of its own (see dpl_wma.c, dpl_wma_hle.c). */
#ifndef DPL_WMA_H
#define DPL_WMA_H
#include <stdint.h>

typedef struct dpl_wma dpl_wma;

typedef struct {
    uint32_t version;           /* WMA version (2 for every track on the disc) */
    uint32_t rate, channels;    /* the decoded PCM: 16-bit, interleaved */
    uint32_t duration_ms;
    uint32_t bitrate;           /* bits a second of the compressed stream */
} dpl_wma_info;

/* An ASF file at byte `offset` of the host file `path` (the music sits inside the DRIVER4.L0x archives).
 * Reads the header at once, then decodes ahead on a worker thread. NULL when it isn't WMA. */
dpl_wma *dpl_wma_open(const char *path, uint64_t offset, dpl_wma_info *info);
/* Up to `bytes` of PCM (a multiple of the frame size), waiting up to `wait_ms` for the decoder to have
 * that much; fewer only at the end of the track (0: the track has ended). */
uint32_t dpl_wma_read(dpl_wma *w, void *dst, uint32_t bytes, unsigned wait_ms);
/* The mixer's pull (xk_audio_stream_set_pull): up to `frames` frames, without waiting; (uint32_t)-1 once
 * the track has ended and everything decoded has been taken. */
uint32_t dpl_wma_pull(void *w, int16_t *dst, uint32_t frames);
/* bytes of PCM decoded ahead and whether the track's end has been decoded */
void dpl_wma_stats(dpl_wma *w, uint32_t *buffered, int *eof);
/* 1 once the track has ended and all of it has been taken */
int dpl_wma_finished(dpl_wma *w);
/* Start again from the beginning of the track (Flush, Seek to 0). */
void dpl_wma_rewind(dpl_wma *w);
void dpl_wma_close(dpl_wma *w);

#endif
