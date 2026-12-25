/* dpl_movie.c - one Bink movie, played by FFmpeg (see dpl_movie.h and dpl_bink_hle.c).
 *
 * FFmpeg: the static Bink-only build in ..\..\third_party\ffmpeg (the bink demuxer, the binkvideo and
 * binkaudio_dct/rdft decoders; LGPL 2.1+). Every movie on the disc is Bink 1 revision 'i', 512x480 (two are
 * 512x416) at 25 fps, with 0, 1 or 5 audio tracks of 44.1 kHz stereo. The prototype port checked FFmpeg's
 * pictures against xemu's Bink library byte for byte, and measured 11.5 ms a frame on the Vita at 444 MHz.
 *
 * Why not the lifted RAD library: on the Vita it decodes at 35-55 % of real time, so its looping 0.6 s
 * DirectSound buffer runs dry and Bink pauses it - the sound that plays, goes silent and plays again.
 *
 * Backends:
 *   file:  xk_os_read on Xita's open file, at explicit offsets (the game's file pointer is left alone);
 *   audio: an sceAudioOut BGM port fed by a thread on the Vita (Xita's mixer has the main port);
 *          waveOut on the Windows host;
 *   clock: sceKernelGetProcessTimeWide / QueryPerformanceCounter. */
#include <math.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif
#ifdef __vita__
#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#endif

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>

#include "xk_os.h"
#include "dpl_movie.h"

#define MLOG(...) xk_os_log(__VA_ARGS__)
#define IO_BUF   (64 * 1024)

/* ---- Clock ------------------------------------------------------------------------------------- */

static double wall_now(void)
{
#if defined(__vita__)
    return (double)sceKernelGetProcessTimeWide() * 1e-6;
#elif defined(_WIN32)
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}

/* ---- Audio output ------------------------------------------------------------------------------ */
/* Interleaved s16 stereo, queued as decoded. The position (frames played) drives the movie clock while
 * there is something queued to play. The output opens with the first decoded sound, not with the movie:
 * the retail game opens every movie twice, the first time only to read its track count. */

typedef struct audio_out {
#ifdef _WIN32
    HWAVEOUT wo;
    WAVEHDR *head, *tail;           /* queued buffers, oldest first */
#endif
    int open, failed;
    int rate;
    uint64_t queued;                /* frames submitted */
} audio_out;

#ifdef _WIN32
/* dwUser links the queue (WAVEHDR has no next field of ours to use). */
static void audio_reap(audio_out *a, int all)
{
    while (a->head && (all || (a->head->dwFlags & WHDR_DONE))) {
        WAVEHDR *h = a->head;
        a->head = (WAVEHDR *)h->dwUser;
        if (!a->head) a->tail = NULL;
        waveOutUnprepareHeader(a->wo, h, sizeof *h);
        free(h);
    }
}

static int audio_open(audio_out *a, int rate)
{
    WAVEFORMATEX f;
    memset(&f, 0, sizeof f);
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = (DWORD)rate;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = (DWORD)rate * 4;
    if (waveOutOpen(&a->wo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) return -1;
    a->open = 1;
    a->rate = rate;
    return 0;
}

static void audio_submit(audio_out *a, const int16_t *pcm, int frames)
{
    size_t bytes = (size_t)frames * 4;
    if (!a->open || frames <= 0) return;
    audio_reap(a, 0);
    WAVEHDR *h = (WAVEHDR *)malloc(sizeof *h + bytes);
    if (!h) return;
    memset(h, 0, sizeof *h);
    h->lpData = (LPSTR)(h + 1);
    h->dwBufferLength = (DWORD)bytes;
    memcpy(h->lpData, pcm, bytes);
    if (waveOutPrepareHeader(a->wo, h, sizeof *h) != MMSYSERR_NOERROR) { free(h); return; }
    if (a->tail) a->tail->dwUser = (DWORD_PTR)h; else a->head = h;
    a->tail = h;
    waveOutWrite(a->wo, h, sizeof *h);
    a->queued += (uint64_t)frames;
}

static uint64_t audio_played(audio_out *a)
{
    MMTIME t;
    if (!a->open) return 0;
    t.wType = TIME_SAMPLES;
    if (waveOutGetPosition(a->wo, &t, sizeof t) != MMSYSERR_NOERROR) return 0;
    if (t.wType == TIME_BYTES) return t.u.cb / 4;
    return t.wType == TIME_SAMPLES ? t.u.sample : 0;
}

static uint64_t audio_flush(audio_out *a) { (void)a; return 0; }   /* r326: the Vita player's (unused here) */
static void audio_pause(audio_out *a, int on) { if (a->open) { if (on) waveOutPause(a->wo); else waveOutRestart(a->wo); } }
static void audio_close(audio_out *a)
{
    if (!a->open) return;
    waveOutReset(a->wo);
    audio_reap(a, 1);
    waveOutClose(a->wo);
    a->open = 0;
}
#elif defined(__vita__)
/* An sceAudioOut BGM port (it takes 44.1 kHz directly; Xita's mixer holds a main port at 48 kHz) fed by a
 * thread from a ring of decoded frames. Each sceAudioOutOutput blocks until the port can take another
 * grain, so the frames handed to it, less the grain queued behind the one playing, are the frames played:
 * the movie clock. When the ring runs dry the thread outputs silence, which is not counted, so the clock
 * stops with the sound, and media_now's stall check moves to the wall clock if it stays stopped. There is
 * one BGM port, so one movie at a time has sound. */
#define VITA_GRAIN 1024                         /* frames per output call */
#define VITA_RING  (4 * 44100)                  /* frames: 4 s of decoded sound */

static struct {
    int16_t ring[VITA_RING * 2];
    int head, count;                            /* frames, under lock */
    SceUID lock, thread;
    int port, busy;
    volatile int run;
    volatile int paused;                        /* r326 (the settings screen's player): silence, ring kept, not counted */
    volatile uint64_t out;                      /* real frames handed to the port */
} s_vao;

static int vita_audio_thread(SceSize args, void *argp)
{
    static int16_t grain[VITA_GRAIN * 2] __attribute__((aligned(64)));
    (void)args; (void)argp;
    while (s_vao.run) {
        int n = 0, i, r;
        sceKernelLockMutex(s_vao.lock, 1, NULL);
        while (!s_vao.paused && n < VITA_GRAIN && s_vao.count > 0) {
            int take = VITA_GRAIN - n, tail = VITA_RING - s_vao.head;
            if (take > s_vao.count) take = s_vao.count;
            if (take > tail) take = tail;
            memcpy(grain + n * 2, s_vao.ring + s_vao.head * 2, (size_t)take * 4);
            s_vao.head = (s_vao.head + take) % VITA_RING;
            s_vao.count -= take;
            n += take;
        }
        sceKernelUnlockMutex(s_vao.lock, 1);
        for (i = n * 2; i < VITA_GRAIN * 2; i++) grain[i] = 0;
        r = sceAudioOutOutput(s_vao.port, grain);
        if (r < 0) {
            /* a failing port returns at once: without this the thread would spin, count the sound as
             * played and keep the movie clock running with nothing heard */
            static int told;
            if (told++ < 5) MLOG("[bink] sceAudioOutOutput 0x%08X\n", (unsigned)r);
            sceKernelDelayThread(VITA_GRAIN * 1000000 / 44100);
            continue;
        }
        s_vao.out += (uint64_t)n;
    }
    return 0;
}

static int audio_open(audio_out *a, int rate)
{
    if (s_vao.busy) { MLOG("[bink] no sound: another movie has the port\n"); return -1; }
    s_vao.port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, VITA_GRAIN, rate, SCE_AUDIO_OUT_MODE_STEREO);
    if (s_vao.port < 0) { MLOG("[bink] no sound: sceAudioOutOpenPort 0x%08X\n", (unsigned)s_vao.port); return -1; }
    int vol[2] = { SCE_AUDIO_OUT_MAX_VOL, SCE_AUDIO_OUT_MAX_VOL };
    sceAudioOutSetVolume(s_vao.port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    s_vao.lock = sceKernelCreateMutex("dpl_movie_audio", 0, 0, NULL);
    s_vao.head = s_vao.count = 0;
    s_vao.out = 0;
    s_vao.run = 1;
    /* core 2, with Xita's mixer: the guest has core 0, the renderer will have core 1 */
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c: a helper */
    s_vao.thread = dpl_cores_create ? dpl_cores_create("dpl_movie_audio", vita_audio_thread, 0x10000100 - 10, 0x4000, 2 /* DPL_ROLE_HELPER */)
                                    : sceKernelCreateThread("dpl_movie_audio", vita_audio_thread, 0x10000100 - 10, 0x4000, 0,
                                                            SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (s_vao.thread < 0 || sceKernelStartThread(s_vao.thread, 0, NULL) < 0) {
        sceAudioOutReleasePort(s_vao.port);
        sceKernelDeleteMutex(s_vao.lock);
        return -1;
    }
    s_vao.busy = 1;
    a->open = 1;
    a->rate = rate;
    MLOG("[bink] sound: BGM port %d at %d Hz, %d frames a grain\n", s_vao.port, rate, VITA_GRAIN);
    return 0;
}

static void audio_submit(audio_out *a, const int16_t *pcm, int frames)
{
    if (!a->open || frames <= 0) return;
    sceKernelLockMutex(s_vao.lock, 1, NULL);
    while (frames > 0 && s_vao.count < VITA_RING) {
        int tailpos = (s_vao.head + s_vao.count) % VITA_RING;
        int take = VITA_RING - s_vao.count;
        if (take > VITA_RING - tailpos) take = VITA_RING - tailpos;
        if (take > frames) take = frames;
        memcpy(s_vao.ring + tailpos * 2, pcm, (size_t)take * 4);
        s_vao.count += take;
        a->queued += (uint64_t)take;
        pcm += take * 2;
        frames -= take;
    }
    sceKernelUnlockMutex(s_vao.lock, 1);
    if (frames > 0) {
        static int told;
        if (!told++) MLOG("[bink] sound ring full: %d frames dropped (decoding more than 4 s ahead)\n", frames);
    }
}

/* r326: the decoded sound not played yet thrown away (a seek); returns how many frames that was */
static uint64_t audio_flush(audio_out *a)
{
    if (!a->open) return 0;
    sceKernelLockMutex(s_vao.lock, 1, NULL);
    const int n = s_vao.count;
    s_vao.head = s_vao.count = 0;
    sceKernelUnlockMutex(s_vao.lock, 1);
    return (uint64_t)n;
}
static void audio_pause(audio_out *a, int on) { if (a->open) s_vao.paused = on; }
/* Frames played so far: handed to the port, less the grain waiting there. */
static uint64_t audio_played(audio_out *a)
{
    uint64_t out = s_vao.out;
    if (!a->open) return 0;
    return out > VITA_GRAIN ? out - VITA_GRAIN : 0;
}

static void audio_close(audio_out *a)
{
    if (!a->open) return;
    s_vao.run = 0;
    sceKernelWaitThreadEnd(s_vao.thread, NULL, NULL);
    sceKernelDeleteThread(s_vao.thread);
    sceAudioOutReleasePort(s_vao.port);
    sceKernelDeleteMutex(s_vao.lock);
    s_vao.busy = 0;
    a->open = 0;
}
#else
static uint64_t audio_flush(audio_out *a) { (void)a; return 0; }
static void audio_pause(audio_out *a, int on) { (void)a; (void)on; }
static int audio_open(audio_out *a, int rate) { (void)a; (void)rate; return -1; }
static void audio_submit(audio_out *a, const int16_t *pcm, int frames) { (void)a; (void)pcm; (void)frames; }
static uint64_t audio_played(audio_out *a) { (void)a; return 0; }
static void audio_close(audio_out *a) { (void)a; }
#endif

/* ---- The movie --------------------------------------------------------------------------------- */

struct dpl_movie {
    xk_file *f;                     /* the file: [base, base + size) of it */
    int64_t base, size, pos;

    AVFormatContext *fc;
    AVIOContext *io;
    AVCodecContext *vc, *ac;
    AVPacket *pkt;
    AVFrame *vf, *af;
    int vs, as;                     /* stream indexes; as = -1 without sound */

    int frames, cur;                /* cur: frame in vf (1-based), 0 = none yet */
    double period;                  /* seconds per frame */
    double pass_base;               /* media time of frame 1 of this pass */

    audio_out ao;
    float gain;
    float peak;                     /* loudest decoded sample, before gain: 0 = silence */
    int16_t *pcm;
    int pcm_cap;

    /* media clock: last point where the audio position was known */
    double sync_media, sync_wall;
    /* sound progress, to stop trusting a device that doesn't advance */
    uint64_t last_played;
    double last_played_wall, first_submit_wall, sound_delay;

    int paused, drop_audio;         /* r326: the settings screen's player (dpl_movie_pause / dpl_movie_seek) */

    /* statistics, printed on close */
    int decoded;
    double dec_total, dec_max;
    double first_wall, last_wall;   /* when the first and the latest frame were decoded */
};

static int io_read(void *opaque, uint8_t *buf, int n)
{
    dpl_movie *m = (dpl_movie *)opaque;
    if (m->pos >= m->size) return AVERROR_EOF;
    if ((int64_t)n > m->size - m->pos) n = (int)(m->size - m->pos);
    int64_t got = xk_os_read(m->f, (uint64_t)(m->base + m->pos), buf, (uint32_t)n);
    if (got <= 0) return AVERROR_EOF;
    m->pos += got;
    return (int)got;
}

static int64_t io_seek(void *opaque, int64_t offset, int whence)
{
    dpl_movie *m = (dpl_movie *)opaque;
    int64_t np;
    if (whence & AVSEEK_SIZE) return m->size;
    switch (whence & ~AVSEEK_FORCE) {
    case SEEK_SET: np = offset; break;
    case SEEK_CUR: np = m->pos + offset; break;
    case SEEK_END: np = m->size + offset; break;
    default: return -1;
    }
    if (np < 0 || np > m->size) return -1;
    m->pos = np;
    return np;
}

static AVCodecContext *open_decoder(const AVStream *s)
{
    const AVCodec *c = avcodec_find_decoder(s->codecpar->codec_id);
    AVCodecContext *cc;
    if (!c || !(cc = avcodec_alloc_context3(c))) return NULL;
    avcodec_parameters_to_context(cc, s->codecpar);
    cc->thread_count = 1;           /* each Bink frame builds on the last */
    if (avcodec_open2(cc, c, NULL) < 0) { avcodec_free_context(&cc); return NULL; }
    return cc;
}

/* Movie time now, in seconds from the start of the first pass.
 *
 * While sound is queued, its position is the clock, so the pictures wait for a device that starts late. A
 * device that doesn't advance at all (none played 2 s after the first buffer, or stuck for 0.5 s) would
 * hold the movie forever, so then the wall clock carries on from the last known point. */
static double media_now(dpl_movie *m)
{
    if (m->paused) return m->sync_media;          /* r326: the clock stands still */
    double w = wall_now();
    if (m->ao.open && m->ao.queued) {
        uint64_t played = audio_played(&m->ao);
        if (played != m->last_played) {
            if (!m->last_played) m->sound_delay = w - m->first_submit_wall;
            m->last_played = played;
            m->last_played_wall = w;
        }
        int stalled = played ? w - m->last_played_wall > 0.5 : w - m->first_submit_wall > 2.0;
        if (played < m->ao.queued && !stalled) {    /* sound is playing: it rules */
            m->sync_media = (double)played / m->ao.rate;
            m->sync_wall = w;
            return m->sync_media;
        }
    }
    return m->sync_media + (w - m->sync_wall);   /* silence: carry on by the wall clock */
}

static void push_audio(dpl_movie *m, const AVFrame *f)
{
    int ch = f->ch_layout.nb_channels, n = f->nb_samples, i;
    int planar = av_sample_fmt_is_planar((enum AVSampleFormat)f->format);
    const float *l, *r;
    int lstep, rstep;

    if (ch < 1 || n <= 0 || (f->format != AV_SAMPLE_FMT_FLT && f->format != AV_SAMPLE_FMT_FLTP)) return;
    if (m->drop_audio) return;                    /* r326: a seek decodes past this sound */
    if (!m->ao.open) {
        if (m->ao.failed || audio_open(&m->ao, f->sample_rate ? f->sample_rate : m->ac->sample_rate) != 0) {
            m->ao.failed = 1;
            return;
        }
    }
    if (n > m->pcm_cap) {
        int16_t *p = (int16_t *)realloc(m->pcm, (size_t)n * 4);
        if (!p) return;
        m->pcm = p;
        m->pcm_cap = n;
    }
    if (planar) {
        l = (const float *)f->extended_data[0];
        r = (const float *)f->extended_data[ch > 1 ? 1 : 0];
        lstep = rstep = 1;
    } else {
        l = (const float *)f->data[0];
        r = l + (ch > 1 ? 1 : 0);
        lstep = rstep = ch;
    }
    for (i = 0; i < n; i++) {
        float la = fabsf(l[i * lstep]), lb = fabsf(r[i * rstep]);
        float a = l[i * lstep] * m->gain * 32767.0f;
        float b = r[i * rstep] * m->gain * 32767.0f;
        if (la > m->peak) m->peak = la;
        if (lb > m->peak) m->peak = lb;
        a = a > 32767.0f ? 32767.0f : a < -32768.0f ? -32768.0f : a;
        b = b > 32767.0f ? 32767.0f : b < -32768.0f ? -32768.0f : b;
        m->pcm[2 * i] = (int16_t)a;
        m->pcm[2 * i + 1] = (int16_t)b;
    }
    if (!m->ao.queued) m->first_submit_wall = wall_now();
    audio_submit(&m->ao, m->pcm, n);
}

/* Decode up to the next picture; sound met on the way goes to the output. */
static int decode_next(dpl_movie *m)
{
    for (;;) {
        int r = avcodec_receive_frame(m->vc, m->vf);
        if (r == 0) return 0;
        if (r != AVERROR(EAGAIN)) return -1;
        if (av_read_frame(m->fc, m->pkt) < 0) return -1;
        if (m->pkt->stream_index == m->vs) {
            avcodec_send_packet(m->vc, m->pkt);
        } else if (m->pkt->stream_index == m->as && m->ac) {
            if (avcodec_send_packet(m->ac, m->pkt) == 0)
                while (avcodec_receive_frame(m->ac, m->af) == 0) push_audio(m, m->af);
        }
        av_packet_unref(m->pkt);
    }
}

static int rewind_movie(dpl_movie *m)
{
    if (av_seek_frame(m->fc, m->vs, 0, AVSEEK_FLAG_BACKWARD) < 0) return -1;
    avcodec_flush_buffers(m->vc);
    if (m->ac) avcodec_flush_buffers(m->ac);
    m->cur = 0;
    return 0;
}

dpl_movie *dpl_movie_open(xk_file *f, uint64_t base, int track_id, dpl_movie_info *info)
{
    uint8_t hdr[8];
    unsigned i;

    memset(info, 0, sizeof *info);
    dpl_movie *m = (dpl_movie *)calloc(1, sizeof *m);
    if (!m) return NULL;
    m->vs = m->as = -1;
    m->gain = 1.0f;
    m->f = f;
    m->base = (int64_t)base;

    /* "BIKi", then the size of the rest */
    if (!f || xk_os_read(f, base, hdr, 8) != 8 || memcmp(hdr, "BIK", 3) != 0) goto fail;
    m->size = 8 + (int64_t)(hdr[4] | hdr[5] << 8 | hdr[6] << 16 | (uint32_t)hdr[7] << 24);

    unsigned char *iobuf = (unsigned char *)av_malloc(IO_BUF);
    m->io = iobuf ? avio_alloc_context(iobuf, IO_BUF, 0, m, io_read, NULL, io_seek) : NULL;
    m->fc = avformat_alloc_context();
    if (!m->io || !m->fc) {
        if (!m->io) av_free(iobuf);
        goto fail;
    }
    m->fc->pb = m->io;
    m->fc->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_open_input(&m->fc, NULL, av_find_input_format("bink"), NULL) < 0) goto fail;   /* frees fc */

    for (i = 0; i < m->fc->nb_streams; i++) {
        AVStream *s = m->fc->streams[i];
        if (s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && m->vs < 0)
            m->vs = (int)i;
        else if (s->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            info->tracks++;
            if (track_id >= 0 && s->id == track_id && m->as < 0) m->as = (int)i;
        }
    }
    if (m->vs < 0 || !(m->vc = open_decoder(m->fc->streams[m->vs]))) goto fail;
    if (m->as >= 0 && !getenv("DPL_BINK_MUTE") && (m->ac = open_decoder(m->fc->streams[m->as]))) {
        /* the output opens with the first decoded sound (push_audio) */
    } else {
        m->as = -1;
    }
    m->pkt = av_packet_alloc();
    m->vf = av_frame_alloc();
    m->af = av_frame_alloc();
    if (!m->pkt || !m->vf || !m->af) goto fail;

    AVStream *vst = m->fc->streams[m->vs];
    info->width = m->vc->width;
    info->height = m->vc->height;
    info->frames = (int)vst->duration;          /* the demuxer stores the frame count here */
    info->fps_num = vst->avg_frame_rate.num ? vst->avg_frame_rate.num : 25;
    info->fps_den = vst->avg_frame_rate.den ? vst->avg_frame_rate.den : 1;
    info->size = (uint32_t)m->size;
    m->frames = info->frames;
    m->period = (double)info->fps_den / info->fps_num;
    m->sync_wall = wall_now();

    MLOG("[bink] open: %dx%d, %d frames at %d/%d fps, %d audio track(s), track id %d: %s; %lld bytes at 0x%llX\n",
         info->width, info->height, info->frames, info->fps_num, info->fps_den, info->tracks, track_id,
         m->as >= 0 ? "playing it" : "no sound", (long long)m->size, (unsigned long long)m->base);
    return m;

fail:
    MLOG("[bink] open failed (file offset 0x%llX)\n", (unsigned long long)base);
    dpl_movie_close(m);
    return NULL;
}

int dpl_movie_goto(dpl_movie *m, int n)
{
    if (n == m->cur) return 0;
    if (n < 1 || n > m->frames) return -1;
    if (n <= m->cur) {
        /* a loop: the next pass starts where this one's sound ends, or one frame after its last picture
         * when there is no sound */
        if (m->cur == m->frames && n == 1)
            m->pass_base = m->ao.open ? (double)m->ao.queued / m->ao.rate : m->pass_base + m->frames * m->period;
        if (rewind_movie(m)) return -1;
    }
    while (m->cur < n) {
        double t0 = wall_now(), dt;
        if (!m->decoded) m->first_wall = t0;
        if (decode_next(m)) { MLOG("[bink] decode failed at frame %d\n", m->cur + 1); return -1; }
        m->cur++;
        m->last_wall = wall_now();
        dt = m->last_wall - t0;
        m->decoded++;
        m->dec_total += dt;
        if (dt > m->dec_max) m->dec_max = dt;
    }
    return 0;
}

/* r326 (the settings screen's player; the game's movies never call these):
 * dpl_movie_pause - the picture and the sound stop where they are, and go on from there.
 * dpl_movie_seek  - frame n decoded now (backwards: from the start), the sound decoded on the way and any not played
 *                   yet thrown away, and the clock set so frame n is due now: the sound from n on plays in step. */
void dpl_movie_pause(dpl_movie *m, int on)
{
    if (!m || !!on == m->paused) return;
    if (on) { m->sync_media = media_now(m); m->paused = 1; audio_pause(&m->ao, 1); return; }
    const double w = wall_now();
    m->paused = 0;
    audio_pause(&m->ao, 0);
    m->sync_wall = w;                             /* the wall clock carries on from the frozen point */
    m->last_played_wall = w;                      /* (not a stalled device: it was paused) */
}
int dpl_movie_seek(dpl_movie *m, int n)
{
    if (!m) return -1;
    if (n < 1) n = 1;
    if (n > m->frames) n = m->frames;
    const uint64_t dropped = audio_flush(&m->ao);
    m->ao.queued = m->ao.queued > dropped ? m->ao.queued - dropped : 0;
    m->drop_audio = 1;
    if (n <= m->cur && rewind_movie(m)) { m->drop_audio = 0; return -1; }
    while (m->cur < n) {
        if (decode_next(m)) { m->drop_audio = 0; return -1; }
        m->cur++;
    }
    m->drop_audio = 0;
    {   /* the clock from the sound's real position now (the seek's decoding time not counted), frame n due now */
        const double w = wall_now();
        if (m->ao.open && m->ao.rate) m->sync_media = (double)audio_played(&m->ao) / m->ao.rate;
        m->sync_wall = w;
        m->last_played_wall = w;
    }
    m->pass_base = m->sync_media - (n - 1) * m->period;
    return 0;
}
int dpl_movie_frame(dpl_movie *m) { return m ? m->cur : 0; }
int dpl_movie_paused(dpl_movie *m) { return m ? m->paused : 0; }
int dpl_movie_wait(dpl_movie *m, int n)
{
    return media_now(m) < m->pass_base + (n - 1) * m->period;
}

int dpl_movie_picture(dpl_movie *m, int *width, int *height)
{
    if (!m->cur || !m->vf->data[0]) return 0;
    *width = m->vf->width & ~1;
    *height = m->vf->height;
    return 1;
}

void dpl_movie_row_422(dpl_movie *m, int row, uint8_t *d, int uyvy)
{
    const AVFrame *f = m->vf;
    int w = f->width & ~1, i = 0;
    const uint8_t *py = f->data[0] + (size_t)row * f->linesize[0];
    const uint8_t *pu = f->data[1] + (size_t)(row >> 1) * f->linesize[1];
    const uint8_t *pv = f->data[2] + (size_t)(row >> 1) * f->linesize[2];
#if defined(__ARM_NEON)
    /* 16 texels at a time: the Y row split into even and odd texels, one load each of U and V, one
     * interleaving store (the prototype measured the byte loop at a third of the Vita's main thread
     * during a movie). The loops below finish what is left. */
    for (; i + 8 <= w / 2; i += 8) {
        uint8x8x2_t yy = vld2_u8(py + 2 * i);
        uint8x8_t u8 = vld1_u8(pu + i), v8 = vld1_u8(pv + i);
        uint8x8x4_t o;
        if (uyvy) { o.val[0] = u8; o.val[1] = yy.val[0]; o.val[2] = v8; o.val[3] = yy.val[1]; }
        else      { o.val[0] = yy.val[0]; o.val[1] = u8; o.val[2] = yy.val[1]; o.val[3] = v8; }
        vst4_u8(d + 4 * i, o);
    }
#endif
    if (uyvy) {
        for (; i < w / 2; i++) { d[4 * i] = pu[i]; d[4 * i + 1] = py[2 * i]; d[4 * i + 2] = pv[i]; d[4 * i + 3] = py[2 * i + 1]; }
    } else {
        for (; i < w / 2; i++) { d[4 * i] = py[2 * i]; d[4 * i + 1] = pu[i]; d[4 * i + 2] = py[2 * i + 1]; d[4 * i + 3] = pv[i]; }
    }
}

void dpl_movie_copy_planes(dpl_movie *m, uint8_t *y, int y_pitch, uint8_t *u, uint8_t *v, int uv_pitch, int rows)
{
    const AVFrame *f = m->vf;
    if (!m->cur || !f->data[0]) return;
    int w = f->width, h = f->height < rows ? f->height : rows;
    for (int r = 0; r < h; ++r) memcpy(y + (size_t)r * y_pitch, f->data[0] + (size_t)r * f->linesize[0], (size_t)w);
    for (int r = 0; r < (h + 1) / 2; ++r) {
        memcpy(u + (size_t)r * uv_pitch, f->data[1] + (size_t)r * f->linesize[1], (size_t)(w + 1) / 2);
        memcpy(v + (size_t)r * uv_pitch, f->data[2] + (size_t)r * f->linesize[2], (size_t)(w + 1) / 2);
    }
}

void dpl_movie_set_volume(dpl_movie *m, int volume)
{
    static int told;
    m->gain = volume <= 0 ? 0.0f : (float)volume / 32768.0f;
    if (told++ < 8) MLOG("[bink] volume %d (gain %.2f)\n", volume, (double)m->gain);
}

void dpl_movie_close(dpl_movie *m)
{
    if (!m) return;
    if (m->decoded)
        /* first to last picture: (decoded - 1) frame periods when on time; a picture held after the last
         * one (a briefing over it) doesn't count */
        MLOG("[bink] close: %d frames, first to last %.2f s (%.2f s of movie), %.2f ms each on average, "
             "%.2f ms at worst; sound %llu frames, started %.0f ms after its first buffer, peak %.3f before "
             "the volume (%.2f)\n",
             m->decoded, m->last_wall - m->first_wall, (m->decoded - 1) * m->period,
             1000.0 * m->dec_total / m->decoded, 1000.0 * m->dec_max, (unsigned long long)m->ao.queued,
             1000.0 * m->sound_delay, (double)m->peak, (double)m->gain);
    audio_close(&m->ao);
    avcodec_free_context(&m->vc);
    avcodec_free_context(&m->ac);
    av_packet_free(&m->pkt);
    av_frame_free(&m->vf);
    av_frame_free(&m->af);
    if (m->fc) avformat_close_input(&m->fc);
    if (m->io) {
        av_freep(&m->io->buffer);
        avio_context_free(&m->io);
    }
    free(m->pcm);
    free(m);
}
