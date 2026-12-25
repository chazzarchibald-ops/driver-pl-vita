/* dpl_wma.c - the game's music: ASF files with WMA v2 (44.1 kHz stereo, 128 kbit/s; 47 in DRIVER4.L02, 434
 * in DRIVER4.L03), decoded by FFmpeg (the asf demuxer, the wmav2 decoder; LGPL 2.1+, the build in
 * ..\..\third_party\ffmpeg) on a worker thread into a ring of 16-bit PCM that the game's packets are
 * filled from (dpl_wma_hle.c).
 *
 * Why not the lifted XDK decoder: it ran on the guest's core at about 90 % of a mission frame, and on the
 * Vita it never delivered a sample - every track "ended" at once and the game moved on to the next.
 *
 * Where it runs: on the Vita, CPU 3 when CoreUnlocker lets an application use it (the fourth core is the
 * system's otherwise), else CPU 1 - the guest owns CPU 0 and the sound mixer and movie sound CPU 2. The
 * file is read with xk_os_read at explicit offsets on a handle of its own, so the guest's file pointer
 * and its I/O are untouched. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#elif defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/error.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>

#include "xk_os.h"
#include "xk_audio.h"
#include "dpl_wma.h"

#define WLOG(...) xk_os_log("[wma] " __VA_ARGS__)
#define IO_BUF   (32 * 1024)
#define RING     (1024 * 1024)       /* about 6 s of 44.1 kHz stereo; a power of two */
#define ROOM     (256 * 1024)        /* free space the worker wants before it decodes another frame: a WMA v2
                                      * superframe is up to 64 KB of PCM (it was 32 KB: the ring overran, the
                                      * fill passed its size, the full test underflowed and the decoder ran away
                                      * over the unplayed sound - garbled music, over in seconds) */

struct dpl_wma {
    xk_file *f;
    int64_t base, size, pos;        /* the ASF file's place in the archive, the demuxer's position in it */
    AVIOContext *io;
    AVFormatContext *fc;
    AVCodecContext *ac;
    AVPacket *pkt;
    AVFrame *af;
    int as, channels, draining;

    uint8_t *ring;
    uint32_t head, tail;            /* bytes written (worker), bytes read (game); free-running */
    int eof;                        /* worker: no more PCM will come */
    int quit;                       /* game: stop the worker */
    int rewind;                     /* 1 asked, 2 the worker is parked at the start of the track */
    int running;
#ifdef _WIN32
    HANDLE thread;
#elif defined(__vita__)
    SceUID thread;
#else
    pthread_t thread;
#endif
    uint64_t decoded_frames, decode_us;
};

static void nap_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#elif defined(__vita__)
    sceKernelDelayThread(ms * 1000);
#else
    usleep(ms * 1000);
#endif
}

static uint32_t load_acq(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void store_rel(uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int load_i(const int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void store_i(int *p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

/* ---- the ASF file, through xk_os_read ------------------------------------------------------------ */

static int io_read(void *opaque, uint8_t *buf, int n)
{
    dpl_wma *w = (dpl_wma *)opaque;
    if (w->pos >= w->size) return AVERROR_EOF;
    if ((int64_t)n > w->size - w->pos) n = (int)(w->size - w->pos);
    int64_t got = xk_os_read(w->f, (uint64_t)(w->base + w->pos), buf, (uint32_t)n);
    if (got <= 0) return AVERROR_EOF;
    w->pos += got;
    return (int)got;
}

static int64_t io_seek(void *opaque, int64_t offset, int whence)
{
    dpl_wma *w = (dpl_wma *)opaque;
    int64_t np;
    if (whence & AVSEEK_SIZE) return w->size;
    switch (whence & ~AVSEEK_FORCE) {
    case SEEK_SET: np = offset; break;
    case SEEK_CUR: np = w->pos + offset; break;
    case SEEK_END: np = w->size + offset; break;
    default: return -1;
    }
    if (np < 0 || np > w->size) return -1;
    w->pos = np;
    return np;
}

static uint64_t le64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = v << 8 | p[i]; return v; }

/* The ASF file's length: its header object, then the data object (an index object may follow; the
 * demuxer doesn't need it). The archive gives no size of its own. Also the play time, from the header's
 * File Properties object (play duration in 100 ns units, less the preroll in ms): FFmpeg's demuxer leaves
 * the duration unset on this custom I/O, and a track of length 0 is one the game finishes at once - it
 * reopened the same track a few frames in, over and over (no music). */
static int64_t asf_size(xk_file *f, uint64_t base, uint32_t *duration_ms)
{
    static const uint8_t header_guid[16] = { 0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C };
    static const uint8_t fileprop_guid[16] = { 0xA1, 0xDC, 0xAB, 0x8C, 0x47, 0xA9, 0xCF, 0x11, 0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65 };
    uint8_t h[30], d[24];
    *duration_ms = 0;
    if (xk_os_read(f, base, h, 30) != 30 || memcmp(h, header_guid, 16)) return -1;
    uint64_t hs = le64(h + 16);
    if (hs < 30 || hs > (64u << 20) || xk_os_read(f, base + hs, d, 24) != 24) return -1;
    uint64_t ds = le64(d + 16);
    if (ds < 50 || ds > (256u << 20)) return -1;
    uint32_t objects = (uint32_t)(h[24] | h[25] << 8 | h[26] << 16 | (uint32_t)h[27] << 24);
    uint64_t at = 30;
    for (uint32_t i = 0; i < objects && i < 64 && at + 24 <= hs; ++i) {   /* the header's objects */
        uint8_t o[88];
        if (xk_os_read(f, base + at, o, 24) != 24) break;
        uint64_t os = le64(o + 16);
        if (os < 24 || at + os > hs) break;
        if (!memcmp(o, fileprop_guid, 16) && os >= 88 && xk_os_read(f, base + at, o, 88) == 88) {
            uint64_t play = le64(o + 64), preroll = le64(o + 80);
            uint64_t ms = play / 10000u;
            *duration_ms = (uint32_t)(ms > preroll ? ms - preroll : ms);
            break;
        }
        at += os;
    }
    return (int64_t)(hs + ds);
}

/* ---- the worker ---------------------------------------------------------------------------------- */

/* One decoded frame (float, planar or not) into the ring as interleaved s16. The caller made room. */
static void push_frame(dpl_wma *w, const AVFrame *fr)
{
    int ch = w->channels, n = fr->nb_samples, planar = av_sample_fmt_is_planar((enum AVSampleFormat)fr->format);
    if (n <= 0 || (fr->format != AV_SAMPLE_FMT_FLT && fr->format != AV_SAMPLE_FMT_FLTP)) return;
    uint32_t need = (uint32_t)n * (uint32_t)ch * 2u;
    if (need > RING / 2) { static unsigned k; if (k++ < 3) WLOG("frame of %u bytes is too big for the ring\n", need); return; }
    while (RING - (w->head - load_acq(&w->tail)) < need && !load_i(&w->quit) && load_i(&w->rewind) != 1) nap_ms(2);   /* never overrun */
    if (load_i(&w->quit) || load_i(&w->rewind) == 1) return;
    uint32_t head = w->head;
    for (int i = 0; i < n; ++i)
        for (int c = 0; c < ch; ++c) {
            int sc = c < fr->ch_layout.nb_channels ? c : 0;
            float v = planar ? ((const float *)fr->extended_data[sc])[i] : ((const float *)fr->data[0])[i * fr->ch_layout.nb_channels + sc];
            v *= 32767.0f;
            int16_t s = (int16_t)(v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v);
            memcpy(w->ring + (head & (RING - 1)), &s, 2);
            head += 2;
        }
    store_rel(&w->head, head);
}

static void worker(dpl_wma *w)
{
    while (!load_i(&w->quit)) {
        if (load_i(&w->rewind) == 1) {
            av_seek_frame(w->fc, w->as, 0, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(w->ac);
            w->draining = 0;
            store_i(&w->eof, 0);
            store_i(&w->rewind, 2);                 /* parked: the game resets the ring, then clears this */
            continue;
        }
        {
            uint32_t tail = load_acq(&w->tail), fill = w->head - tail;
            if (fill > RING) { static unsigned n; if (n++ < 6) WLOG("ring overrun: head %u tail %u (fill %u > %u)\n", w->head, tail, fill, (unsigned)RING); }
            if (load_i(&w->rewind) == 2 || load_i(&w->eof) || RING - fill < ROOM) { nap_ms(2); continue; }
        }
        int r = avcodec_receive_frame(w->ac, w->af);
        if (r == 0) {
            push_frame(w, w->af);
            w->decoded_frames++;
            continue;
        }
        if (r == AVERROR_EOF) { store_i(&w->eof, 1); continue; }
        if (r != AVERROR(EAGAIN)) { WLOG("decode error %d: track ends here\n", r); store_i(&w->eof, 1); continue; }
        if (w->draining) { store_i(&w->eof, 1); continue; }
        if (av_read_frame(w->fc, w->pkt) < 0) {
            avcodec_send_packet(w->ac, NULL);       /* the end of the file: drain the decoder */
            w->draining = 1;
            continue;
        }
        if (w->pkt->stream_index == w->as) avcodec_send_packet(w->ac, w->pkt);
        av_packet_unref(w->pkt);
    }
}

#ifdef _WIN32
static DWORD WINAPI worker_entry(LPVOID p) { worker((dpl_wma *)p); return 0; }
#elif defined(__vita__)
static int worker_entry(SceSize args, void *argp) { (void)args; worker(*(dpl_wma **)argp); return 0; }
#define CPU_MASK_USER_3 0x80000          /* CPU 3: refused unless CoreUnlocker is loaded */
#else
static void *worker_entry(void *p) { worker((dpl_wma *)p); return NULL; }
#endif

static int start_worker(dpl_wma *w)
{
#ifdef _WIN32
    w->thread = CreateThread(NULL, 0, worker_entry, w, 0, NULL);
    return w->thread ? 0 : -1;
#elif defined(__vita__)
    /* the core: the port's layout (dpl_cores.c: CPU 3 with CapUnlocker, made there at creation), unless
     * DPL_WMA_CORE=1/2/3 asks for one */
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));
    static int env = -2;
    if (env == -2) { const char *e = getenv("DPL_WMA_CORE"); env = e ? atoi(e) : -1; }
    if (env < 0 && dpl_cores_create) {
        w->thread = dpl_cores_create("dpl_wma", worker_entry, 0x10000100 - 10, 256 * 1024, 3 /* DPL_ROLE_MUSIC */);   /* r288: above the default-priority threads (no underruns) */
    } else {
        int core = env == 3 ? 3 : env == 2 ? 2 : 1;
        int mask = core == 1 ? SCE_KERNEL_CPU_MASK_USER_1 : core == 2 ? SCE_KERNEL_CPU_MASK_USER_2 : CPU_MASK_USER_3;
        w->thread = sceKernelCreateThread("dpl_wma", worker_entry, 0x10000100 - 10, 256 * 1024, 0, mask, NULL);
        if (w->thread < 0 && mask == CPU_MASK_USER_3) {
            WLOG("CPU 3 refused (%08X; CoreUnlocker not loaded?): decoding on CPU 1\n", (unsigned)w->thread);
            w->thread = sceKernelCreateThread("dpl_wma", worker_entry, 0x10000100 - 10, 256 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
        }
    }
    if (w->thread < 0) { WLOG("worker thread: %08X\n", (unsigned)w->thread); return -1; }
    {   static int said;
        if (!said) { said = 1; int m = sceKernelGetThreadCpuAffinityMask(w->thread);
            WLOG("decoding on CPU %d\n", m == CPU_MASK_USER_3 ? 3 : m == SCE_KERNEL_CPU_MASK_USER_2 ? 2 : m == SCE_KERNEL_CPU_MASK_USER_1 ? 1 : 0); } }
    if (sceKernelStartThread(w->thread, sizeof w, &w) < 0) { sceKernelDeleteThread(w->thread); return -1; }
    return 0;
#else
    return pthread_create(&w->thread, NULL, worker_entry, w) ? -1 : 0;
#endif
}

static void stop_worker(dpl_wma *w)
{
    store_i(&w->quit, 1);
#ifdef _WIN32
    WaitForSingleObject(w->thread, INFINITE);
    CloseHandle(w->thread);
#elif defined(__vita__)
    sceKernelWaitThreadEnd(w->thread, NULL, NULL);
    sceKernelDeleteThread(w->thread);
#else
    pthread_join(w->thread, NULL);
#endif
}

/* ---- the interface --------------------------------------------------------------------------------- */

void dpl_wma_close(dpl_wma *w)
{
    if (!w) return;
    if (w->running) stop_worker(w);
    if (w->decoded_frames) WLOG("track closed: %llu frames decoded\n", (unsigned long long)w->decoded_frames);
    av_frame_free(&w->af);
    av_packet_free(&w->pkt);
    avcodec_free_context(&w->ac);
    if (w->fc) avformat_close_input(&w->fc);
    if (w->io) { av_freep(&w->io->buffer); avio_context_free(&w->io); }
    if (w->f) xk_os_close(w->f);
    free(w->ring);
    free(w);
}

dpl_wma *dpl_wma_open(const char *path, uint64_t offset, dpl_wma_info *info)
{
    memset(info, 0, sizeof *info);
    static int quiet;
    if (!quiet) { quiet = 1; av_log_set_level(AV_LOG_ERROR); }
    dpl_wma *w = (dpl_wma *)calloc(1, sizeof *w);
    if (!w) return NULL;
    w->as = -1;
    int missing = 0;
    w->f = xk_os_open(path, 0, 0, 0, &missing);
    if (!w->f) { WLOG("%s: can't open\n", path); goto fail; }
    w->base = (int64_t)offset;
    uint32_t asf_ms = 0;
    if ((w->size = asf_size(w->f, offset, &asf_ms)) < 0) { WLOG("%s @%llu: no ASF file there\n", path, (unsigned long long)offset); goto fail; }
    unsigned char *iobuf = (unsigned char *)av_malloc(IO_BUF);
    w->io = iobuf ? avio_alloc_context(iobuf, IO_BUF, 0, w, io_read, NULL, io_seek) : NULL;
    w->fc = avformat_alloc_context();
    if (!w->io || !w->fc) { if (!w->io) av_free(iobuf); goto fail; }
    w->fc->pb = w->io;
    w->fc->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_open_input(&w->fc, NULL, av_find_input_format("asf"), NULL) < 0) { WLOG("ASF header unreadable\n"); goto fail; }
    for (unsigned i = 0; i < w->fc->nb_streams; ++i)
        if (w->fc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) { w->as = (int)i; break; }
    if (w->as < 0) { WLOG("no audio stream\n"); goto fail; }
    AVCodecParameters *cp = w->fc->streams[w->as]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(cp->codec_id);
    if (!codec || !(w->ac = avcodec_alloc_context3(codec))) { WLOG("no decoder for codec %d\n", (int)cp->codec_id); goto fail; }
    avcodec_parameters_to_context(w->ac, cp);
    w->ac->thread_count = 1;
    if (avcodec_open2(w->ac, codec, NULL) < 0) { WLOG("decoder didn't open\n"); goto fail; }
    w->channels = cp->ch_layout.nb_channels >= 2 ? 2 : 1;
    w->pkt = av_packet_alloc();
    w->af = av_frame_alloc();
    w->ring = (uint8_t *)malloc(RING);
    if (!w->pkt || !w->af || !w->ring) goto fail;
    info->version = cp->codec_id == AV_CODEC_ID_WMAV1 ? 1 : 2;
    info->rate = (uint32_t)cp->sample_rate;
    info->channels = (uint32_t)w->channels;
    info->duration_ms = asf_ms ? asf_ms : w->fc->duration > 0 ? (uint32_t)(w->fc->duration / 1000) : 0;
    info->bitrate = (uint32_t)cp->bit_rate;
    if (start_worker(w) < 0) goto fail;
    w->running = 1;
    return w;
fail:
    dpl_wma_close(w);
    return NULL;
}

uint32_t dpl_wma_read(dpl_wma *w, void *dst, uint32_t bytes, unsigned wait_ms)
{
    uint32_t frame = (uint32_t)w->channels * 2, take = 0, pad = 0;
    bytes -= bytes % frame;
    for (unsigned waited = 0;; ++waited) {
        uint32_t have = load_acq(&w->head) - w->tail;
        if (have >= bytes) { take = bytes; break; }
        if (load_i(&w->eof)) { have = load_acq(&w->head) - w->tail; take = have - have % frame; break; }   /* the track's last */
        if (waited >= wait_ms) {
            /* the decoder fell behind (it shouldn't: it runs several times faster than real time): pad with
             * silence - a short packet would end the track, as the game reads it */
            take = have - have % frame; pad = bytes - take;
            static unsigned n; if (n++ < 8) WLOG("decoder behind: %u bytes of silence\n", pad);
            break;
        }
        nap_ms(1);
    }
    uint32_t tail = w->tail, off = tail & (RING - 1), first = RING - off < take ? RING - off : take;
    memcpy(dst, w->ring + off, first);
    memcpy((uint8_t *)dst + first, w->ring, take - first);
    if (pad) memset((uint8_t *)dst + take, 0, pad);
    store_rel(&w->tail, tail + take);
    return take + pad;
}

#if defined(__vita__)
/* A9 (port, 11-17): AUDIO LOCK LW (vita/xk_os_vita_dpl.c dpl_audio_lw, the menu's, default 0). dpl_wma_pull runs on the mixer
 * under the audio lock; while the switch is on its 5 s line is only noted there (pull_noted: no log write, so no dpl_log
 * mutex, under the audio lock) and dpl_wma_pull_report prints it, same text, from dpl_mix_poll (the game thread, no audio
 * lock). One note at a time: the mixer notes again only once the last one has been printed. */
extern uint32_t dpl_audio_lw;
static struct { unsigned calls, s, have, frames; int ready; } g_pull_note;
static int pull_noted(unsigned calls, unsigned s, unsigned have, unsigned frames)
{
    if (!__atomic_load_n(&dpl_audio_lw, __ATOMIC_RELAXED)) return 0;
    if (!load_i(&g_pull_note.ready)) {
        g_pull_note.calls = calls; g_pull_note.s = s; g_pull_note.have = have; g_pull_note.frames = frames;
        store_i(&g_pull_note.ready, 1);
    }
    return 1;
}
#else
#define pull_noted(calls, s, have, frames) 0
#endif

uint32_t dpl_wma_pull(void *ctx, int16_t *dst, uint32_t frames)
{
    dpl_wma *w = (dpl_wma *)ctx;
    uint32_t fb = (uint32_t)w->channels * 2u, have = load_acq(&w->head) - w->tail;
    if (!have && load_i(&w->eof) && load_acq(&w->head) == w->tail) return 0xFFFFFFFFu;
    uint32_t take = have / fb < frames ? have / fb : frames, bytes = take * fb;
    { static unsigned calls, last_s; static uint64_t last; uint64_t now = xk_os_monotonic_us(); calls++;
      if (now - last > 5000000u) {
          if (!pull_noted(calls, (unsigned)((now - last) / 1000000u), have, frames))   /* A9: AUDIO LOCK LW on: noted, printed out of the lock */
              WLOG("pull: %u calls in %u s, have %u, frames %u\n", calls, (unsigned)((now - last) / 1000000u), have, frames);
          last = now; calls = 0; } }
    if (!bytes) return 0;
    uint32_t tail = w->tail, off = tail & (RING - 1), first = RING - off < bytes ? RING - off : bytes;
    memcpy(dst, w->ring + off, first);
    memcpy((uint8_t *)dst + first, w->ring, bytes - first);
    store_rel(&w->tail, tail + bytes);
    return take;
}

#if defined(__vita__)
/* A9 (port, 11-17): AUDIO LOCK LW - the pull's noted 5 s line (pull_noted), printed by dpl_mix_poll (vita/xk_os_vita_dpl.c: the
 * game thread, each frame once the switch has been on) out of the audio lock; nothing when no note waits */
void dpl_wma_pull_report(void)
{
    if (!load_i(&g_pull_note.ready)) return;
    const unsigned calls = g_pull_note.calls, s = g_pull_note.s, have = g_pull_note.have, frames = g_pull_note.frames;
    store_i(&g_pull_note.ready, 0);
    WLOG("pull: %u calls in %u s, have %u, frames %u\n", calls, s, have, frames);
}
#endif

void dpl_wma_stats(dpl_wma *w, uint32_t *buffered, int *eof)
{
    *buffered = load_acq(&w->head) - w->tail;
    *eof = load_i(&w->eof);
}

int dpl_wma_finished(dpl_wma *w)
{
    return load_i(&w->eof) && load_acq(&w->head) == w->tail;
}

void dpl_wma_rewind(dpl_wma *w)
{
    store_i(&w->rewind, 1);
    for (unsigned i = 0; i < 1000 && load_i(&w->rewind) != 2; ++i) nap_ms(1);
    if (load_i(&w->rewind) != 2) { WLOG("rewind: the worker didn't answer\n"); store_i(&w->rewind, 0); return; }
    xk_audio_lock();                            /* the mixer may be pulling from the ring (dpl_wma_pull) */
    store_rel(&w->tail, 0);
    store_rel(&w->head, 0);
    xk_audio_unlock();
    store_i(&w->rewind, 0);
}
