/* xk_audio.c - software mixer behind the DirectSound HLE (see xk_audio.h). */
#include "xk.h"
#include "xk_audio.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>                         /* A9b FAST MIX: the clip stage's saturating narrow (clip_out_fast) */
#endif

static xa_voice g_v[XA_MAX_VOICES];
static int g_available;
static volatile uint64_t g_last_mix_us;
extern uint64_t xk_os_monotonic_us(void);
uint64_t xk_audio_last_mix_us(void) { return g_last_mix_us; }
static int g_master_pct = 50;                 /* -6 dB headroom: Xbox DirectSound mixes a dozen voices without clipping */
/* A9 (port, 11-17): AUDIO LOCK LW (the DPL Vita port's menu row; vita/xk_os_vita_dpl.c dpl_audio_lw, default 0). ON: after
 * each voice it mixed, the mixer lets a game thread waiting for the lock in (xk_os_audio_mutex_yield: nothing unless one
 * waits), so the wait lasts one voice's mix, not the grain's. Every step still runs under the lock. Other builds: no code. */
#if defined(XV_GAME_DPL) && defined(__vita__)
extern uint32_t dpl_audio_lw;
void xk_os_audio_mutex_yield(void);
#define XA_SPLIT() (__atomic_load_n(&dpl_audio_lw, __ATOMIC_RELAXED) != 0)
#define XA_YIELD() xk_os_audio_mutex_yield()
#else
#define XA_SPLIT() 0
#define XA_YIELD() ((void)0)
#endif

/* ---- Xbox ADPCM (IMA, 64 samples per block, 36 bytes per channel per block) ---------------------- */
static const int ima_index_tbl[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const int ima_step_tbl[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
    157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552,
    1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };

static inline int16_t ima_step(int *pred, int *idx, unsigned nib)
{
    int step = ima_step_tbl[*idx], diff = step >> 3;
    if (nib & 1) diff += step >> 2;
    if (nib & 2) diff += step >> 1;
    if (nib & 4) diff += step;
    if (nib & 8) diff = -diff;
    int s = *pred + diff; if (s > 32767) s = 32767; if (s < -32768) s = -32768; *pred = s;
    *idx += ima_index_tbl[nib & 15]; if (*idx < 0) *idx = 0; if (*idx > 88) *idx = 88;
    return (int16_t)s;
}

/* decode one Xbox ADPCM block (channels interleaved in 4-byte groups after the per-channel headers) into
 * 64 interleaved frames */
static void adpcm_block(const uint8_t *src, int channels, int16_t *out)
{
    int pred[2], idx[2];
    for (int ch = 0; ch < channels; ++ch) {
        pred[ch] = (int16_t)(src[ch * 4] | (src[ch * 4 + 1] << 8));
        idx[ch] = src[ch * 4 + 2]; if (idx[ch] > 88) idx[ch] = 88;
        out[ch] = (int16_t)pred[ch];
    }
    const uint8_t *p = src + 4 * channels;
    /* 8 groups x (4 bytes per channel) = 32 bytes per channel = 64 nibbles; header sample is frame 0's
     * predictor, the 64 decoded samples follow (the block is 64 samples: the first one is the header) */
    int frame = 1;
    for (int g = 0; g < 8; ++g) {
        for (int ch = 0; ch < channels; ++ch) {
            for (int b = 0; b < 4; ++b) {
                uint8_t byte = p[(g * channels + ch) * 4 + b];
                int f0 = frame + b * 2, f1 = f0 + 1;
                int16_t s0 = ima_step(&pred[ch], &idx[ch], byte & 0xF), s1 = ima_step(&pred[ch], &idx[ch], byte >> 4);
                if (f0 < 64) out[f0 * channels + ch] = s0;
                if (f1 < 64) out[f1 * channels + ch] = s1;
            }
        }
        frame += 8;
    }
}

/* ---- voice bookkeeping ------------------------------------------------------------------------ */
static void voice_parse_wfx(xa_voice *v, uint32_t wfx)
{
    v->adpcm = 0; v->channels = 2; v->rate = 48000; v->bits = 16; v->block_align = 4;
    if (!wfx) return;
    unsigned tag = X_M16(wfx), ch = X_M16(wfx + 2); uint32_t rate = X_M32(wfx + 4); unsigned ba = X_M16(wfx + 12), bits = X_M16(wfx + 14);
    if (ch == 1 || ch == 2) v->channels = (int)ch;
    if (rate >= 4000 && rate <= 96000) v->rate = (int)rate;
    if (tag == 0x69) { v->adpcm = 1; v->block_align = 36u * (uint32_t)v->channels; if (ba) v->block_align = ba; }
    else { v->bits = (bits == 8) ? 8 : 16; v->block_align = (uint32_t)v->channels * (uint32_t)(v->bits / 8); }
}

int xk_audio_init(void)
{
    memset(g_v, 0, sizeof g_v);
    { const char *e = getenv("XV_VOLUME"); if (e) g_master_pct = atoi(e); }
    g_available = xk_os_audio_open(XA_OUT_RATE, XA_GRAIN) >= 0;
    XK_LOG("[audio] mixer %s (%d Hz, grain %d, %d voices)\n", g_available ? "on" : "OFF (no device)", XA_OUT_RATE, XA_GRAIN, XA_MAX_VOICES);
    return g_available ? 0 : -1;
}
int  xk_audio_available(void) { return g_available; }
void xk_audio_lock(void)   { xk_os_audio_mutex_lock(); }
void xk_audio_unlock(void) { xk_os_audio_mutex_unlock(); }
uint32_t xk_audio_free_voices(void)
{
    uint32_t free_count = 0;
    xk_audio_lock();
    for (unsigned i = 0; i < XA_MAX_VOICES; ++i) free_count += !g_v[i].used;
    xk_audio_unlock();
    return free_count;
}

int xk_audio_voice_new(int kind, uint32_t wfx_guest)
{
    xk_audio_lock();
    int i; for (i = 0; i < XA_MAX_VOICES; ++i) if (!g_v[i].used) break;
    if (i == XA_MAX_VOICES) { xk_audio_unlock(); return -1; }
    xa_voice *v = &g_v[i]; memset(v, 0, sizeof *v); v->used = 1; v->kind = kind; v->volume = 1.0f;
    voice_parse_wfx(v, wfx_guest);
    xk_audio_unlock();
    { static unsigned n; if (n++ < 12) XK_LOG("[audio] voice %d: %s %s %d ch %d Hz%s\n", i, kind == 2 ? "stream" : "buffer", v->adpcm ? "XADPCM" : "PCM", v->channels, v->rate, v->adpcm ? "" : (v->bits == 8 ? " 8-bit" : " 16-bit")); }
    return i;
}
void xk_audio_voice_free(int i) { if (i < 0 || i >= XA_MAX_VOICES) return; xk_audio_lock(); g_v[i].used = 0; g_v[i].playing = 0; xk_audio_unlock(); }
void xk_audio_voice_set_format(int i, uint32_t wfx) { if (i < 0) return; xk_audio_lock(); voice_parse_wfx(&g_v[i], wfx); xk_audio_unlock(); }
void xk_audio_voice_set_data(int i, uint32_t guest, uint32_t size) { if (i < 0) return; xk_audio_lock(); g_v[i].data = guest; g_v[i].size = size; g_v[i].pos = 0; g_v[i].blk_frames = 0; xk_audio_unlock(); }
void xk_audio_voice_play(int i, int looping)
{
    if (i < 0) return; xk_audio_lock(); xa_voice *v = &g_v[i];
    v->looping = looping; v->playing = 1; v->blk_frames = v->blk_i = 0; v->frac = 0; v->frames_out = 0;
    if (v->kind == 1 && v->pos >= v->size) v->pos = 0;
    xk_audio_unlock();
}
void xk_audio_voice_stop(int i) { if (i < 0) return; xk_audio_lock(); g_v[i].playing = 0; xk_audio_unlock(); }
void xk_audio_voice_set_pos(int i, uint32_t p) { if (i < 0) return; xk_audio_lock(); xa_voice *v = &g_v[i]; if (v->block_align) p -= p % v->block_align; v->pos = p; v->blk_frames = 0; xk_audio_unlock(); }
uint32_t xk_audio_voice_pos(int i) { return i < 0 ? 0 : g_v[i].pos; }
int  xk_audio_voice_playing(int i) { return i < 0 ? 0 : g_v[i].playing; }
void xk_audio_voice_set_volume_db100(int i, int32_t db100)
{
    if (i < 0) return;
    if (db100 > 0) db100 = 0; if (db100 < -10000) db100 = -10000;
    g_v[i].volume = db100 <= -9600 ? 0.0f : powf(10.0f, (float)db100 / 2000.0f);
}
void xk_audio_voice_set_frequency(int i, uint32_t hz) { if (i >= 0) g_v[i].freq_override = (hz >= 100 && hz <= 192000) ? (int)hz : 0; }
void xk_audio_voice_set_loop(int i, uint32_t start, uint32_t len) { if (i < 0) return; xk_audio_lock(); g_v[i].loop_start = start; g_v[i].loop_len = len; xk_audio_unlock(); }

int xk_audio_stream_push(int i, uint32_t guest, uint32_t size)
{
    if (i < 0) return -1; xk_audio_lock(); xa_voice *v = &g_v[i];
    if (v->nq >= XA_MAX_PKTS) { xk_audio_unlock(); return -1; }
    xa_pkt *p = &v->q[(v->qhead + v->nq) % XA_MAX_PKTS]; p->guest = guest; p->size = size; p->consumed = 0; v->nq++;
    v->playing = 1;
    xk_audio_unlock(); return 0;
}
/* R443 (port, 11-15): FIXED DT: the DirectSound layer completed the oldest packet on V (game thread). The mixer lets it go, read
 * or not - the game may refill that buffer now; a packet half read is skipped from where it was. Never called while OFF. */
int xk_audio_stream_pop_head(int i)
{
    if (i < 0 || i >= XA_MAX_VOICES) return -1;
    xk_audio_lock();
    xa_voice *v = &g_v[i]; int r = -1;
    if (v->nq) {
        if (v->rd > 0) v->rd--;
        else { v->pkt_pos = 0; v->ncarry = 0; }
        v->qhead = (v->qhead + 1) % XA_MAX_PKTS; v->nq--; r = 0;
    }
    xk_audio_unlock(); return r;
}
int xk_audio_stream_pop_consumed(int i)
{
    if (i < 0) return 0; xk_audio_lock(); xa_voice *v = &g_v[i]; int r = 0;
    if (v->nq && v->q[v->qhead].consumed) { v->qhead = (v->qhead + 1) % XA_MAX_PKTS; v->nq--; if (v->rd > 0) v->rd--; r = 1; }
    xk_audio_unlock(); return r;
}
void xk_audio_stream_flush(int i) { if (i < 0) return; xk_audio_lock(); xa_voice *v = &g_v[i]; v->nq = 0; v->qhead = 0; v->rd = 0; v->pkt_pos = 0; v->ncarry = 0; v->blk_frames = 0; v->pull_credit = 0; xk_audio_unlock(); }
void xk_audio_stream_set_pull(int i, xk_audio_pull_fn fn, void *ctx)
{
    if (i < 0 || i >= XA_MAX_VOICES) return;
    xk_audio_lock(); xa_voice *v = &g_v[i]; v->pull = fn; v->pull_ctx = fn ? ctx : NULL; v->pull_credit = 0; v->blk_frames = v->blk_i = 0; xk_audio_unlock();
}
void xk_audio_stream_drop_pull_ctx(void *ctx)
{
    xk_audio_lock();
    for (int i = 0; i < XA_MAX_VOICES; ++i) if (g_v[i].pull && g_v[i].pull_ctx == ctx) { g_v[i].pull = NULL; g_v[i].pull_ctx = NULL; g_v[i].blk_frames = g_v[i].blk_i = 0; }
    xk_audio_unlock();
}

/* ---- mixing --------------------------------------------------------------------------------- */
/* Refill v->blk with the next decoded frames from the voice's source; 0 = no more data right now. */
static int voice_refill(xa_voice *v)
{
    const uint8_t *src; uint32_t avail;
    uint8_t page_block[64 * 2 * 2];
    if (v->kind == 1) {
        if (!v->data || !v->size) return 0;
        uint32_t end = v->size;
        if (v->looping && v->loop_len && v->loop_start + v->loop_len <= v->size) end = v->loop_start + v->loop_len;
        if (v->pos >= end) {
            if (!v->looping) { v->playing = 0; return 0; }
            v->pos = (v->loop_len && v->loop_start < v->size) ? v->loop_start : 0;
            if (v->pos >= end) return 0;
        }
        uint32_t address = v->data + v->pos;
        src = (const uint8_t *)X_G(address); avail = end - v->pos;
        /* A guest allocation may span separately backed pages. Decode directly
         * within a page; gather only the chunk that crosses a page boundary. */
        uint32_t bytes = v->adpcm ? 36u * (uint32_t)v->channels
            : 64u * (uint32_t)v->channels * (uint32_t)(v->bits / 8);
        if (bytes > avail) bytes = avail;
        if (bytes > 4096u - (address & 0xfffu)) {
            x_guest_read(page_block, address, bytes);
            src = page_block;
        }
    } else if (v->pull) {
        /* a host source (xk_audio_stream_set_pull): its frames play; the packets are only the game's
         * bookkeeping, completed in order as that many bytes have played. (uint32_t)-1: the source has
         * ended - complete everything queued so the game comes back for more and finds the end. */
        uint32_t n = v->pull(v->pull_ctx, v->blk, 64), fb = (uint32_t)v->channels * 2u;
        int ended = n == 0xFFFFFFFFu;
        if (ended) n = 0;
        v->pull_credit += n * fb;
        while (v->rd < v->nq) {
            xa_pkt *p = &v->q[(v->qhead + v->rd) % XA_MAX_PKTS];
            if (!ended && v->pull_credit < p->size) break;
            v->pull_credit = v->pull_credit > p->size ? v->pull_credit - p->size : 0;
            p->consumed = 1; v->rd++;
        }
        if (v->rd >= v->nq && v->pull_credit > 16u * 8192u) v->pull_credit = 16u * 8192u;   /* bank at most ~0.7 s */
        v->blk_frames = (int)n; v->blk_i = 0;
        return n > 0;
    } else {
        /* Streams: packets are arbitrary byte ranges of one continuous encoded stream - ADPCM blocks straddle
         * packet boundaries, so assemble whole blocks through a carry buffer instead of decoding per packet. */
        uint32_t need = v->adpcm ? v->block_align : (uint32_t)v->channels * (uint32_t)(v->bits / 8) * 64u;
        if (need > sizeof v->carry) need = sizeof v->carry;
        while (v->ncarry < need) {
            if (v->rd >= v->nq) return 0;                                   /* starved: keep the partial block */
            xa_pkt *p = &v->q[(v->qhead + v->rd) % XA_MAX_PKTS];
            if (v->pkt_pos >= p->size) { p->consumed = 1; v->rd++; v->pkt_pos = 0; continue; }
            uint32_t take = p->size - v->pkt_pos; if (take > need - v->ncarry) take = need - v->ncarry;
            x_guest_read(v->carry + v->ncarry, p->guest + v->pkt_pos, take);
            v->ncarry += take; v->pkt_pos += take;
        }
        src = v->carry; avail = v->ncarry;
    }
    uint32_t used;
    if (v->adpcm) {
        if (avail < v->block_align) { used = avail; v->blk_frames = 0; }
        else { adpcm_block(src, v->channels, v->blk); v->blk_frames = 64; used = v->block_align; }
    } else {
        uint32_t fb = (uint32_t)v->channels * (uint32_t)(v->bits / 8), n = avail / fb; if (n > 64) n = 64;
        if (v->bits == 16) { for (uint32_t k = 0; k < n * (uint32_t)v->channels; ++k) v->blk[k] = (int16_t)(src[2 * k] | (src[2 * k + 1] << 8)); }
        else { for (uint32_t k = 0; k < n * (uint32_t)v->channels; ++k) v->blk[k] = (int16_t)((src[k] - 128) * 256); }
        v->blk_frames = (int)n; used = n * fb;
        if (!n) { used = avail; }
    }
    v->blk_i = 0;
    if (v->kind == 1) v->pos += used;
    else { if (used >= v->ncarry) v->ncarry = 0; else { memmove(v->carry, v->carry + used, v->ncarry - used); v->ncarry -= used; } }
    return v->blk_frames > 0;
}

/* ---- A9b (port, 11-17): FAST MIX ---------------------------------------------------------------------------------
 * dpl_audio_fastmix (int, 1 in DPL on the Vita, else 0 = the old mix; menu row "fastmix" FAST AUDIO MIX, DEBUG page, JOBS AND
 * CALLS, below MIXER CORE): 1 mixes each grain with mix_grain_fast / voice_refill_fast / clip_out_fast below. EXACT: the
 * same output samples and the same voice state (every xa_voice byte) as the loop in xk_audio_mix for every input - the
 * host test research/r449_prep_1117/a9b/test/fastmix_test.c compares the two. Read once a grain, under the mixer lock, so a
 * flip takes effect at the next grain; the state between grains is the same in both forms, so either may follow the other.
 * What is cheaper (each change keeps the integer operations and their order per voice and sample; acc's sums are 32-bit
 * wrapping adds, -fwrapv, so the voices' order would not matter either):
 *  - the voice's mix state (frac, prev/last, the block cursor, frames_out) lives in registers for the grain; frac, prev,
 *    last and blk_i go back to *v before each refill and at the end, frames_out (read by nothing outside the mixer) once at
 *    the end; the old loop stored and reloaded it every output frame (acc's stores may alias *v under
 *    -fno-strict-aliasing), kept frames_out as a 64-bit add/store, and paired l/r through the stack into NEON;
 *  - (last - prev) is taken once per source frame instead of per output frame (the same int value);
 *  - one loop per form, chosen per voice and grain: STEREO; MONO when prev[1] == prev[0] and last[1] == last[0] (a mono
 *    voice copies channel 0 into channel 1 at each source frame, so that holds for the rest of the grain and r == l: one
 *    interpolation and one product feed both outputs); SILENT when vol == 0 ((l * 0) >> 8 == 0: the samples are not
 *    computed, the voice still advances, refills and ends exactly as before); GEN (the old form) otherwise;
 *  - step: (rate << 10) / 750 in 32 bits for 0 <= rate < 2^22 (65536 / 48000 == 1024 / 750: the same quotient) instead
 *    of the 64-bit __aeabi_uldivmod;
 *  - voice_refill_fast: voice_refill with 16-bit PCM copied (little-endian: the same bytes as the per-sample assembly),
 *    frames = bytes >> log2(frame bytes) for 1, 2 or 4 (the same unsigned quotient as the division), and Xbox ADPCM
 *    decoded per channel with the state in registers and two tables made from ima_step's own sums and clamps;
 *  - clip_out_fast: NEON's saturating narrow (VQMOVN.S32: > 32767 -> 32767, < -32768 -> -32768, the old clamp) 8 at a time. */
/* R457 (port, 11-24; the coordinator's B4 answer 2 + FM 1): DPL on the Vita starts with FAST: XV_GAME_DPL with __vita__,
 * as XA_SPLIT above, gives 1 = the DPL menu row's default (the row is unsaved: every boot ON). Every other build of this
 * file keeps 0, the mix as before: the Windows DPL host build (host/CMakeLists.txt; no menu there), Halo 2's tests and
 * audio bridge that #include it, xita/Makefile's system objects. */
#if defined(XV_GAME_DPL) && defined(__vita__)
int dpl_audio_fastmix = 1;
#else
int dpl_audio_fastmix = 0;
#endif

/* ima_step as tables: |diff| for (index, nibble & 7) (at most 61436), and the next index for (index, nibble) */
static uint16_t ima_mag_tbl[89][8];
static uint8_t  ima_next_tbl[89][16];
static int ima_tbl_ready;
static void ima_tables_make(void)
{
    for (int i = 0; i < 89; ++i) {
        const int step = ima_step_tbl[i];
        for (int n = 0; n < 8; ++n) {
            int diff = step >> 3;
            if (n & 1) diff += step >> 2;
            if (n & 2) diff += step >> 1;
            if (n & 4) diff += step;
            ima_mag_tbl[i][n] = (uint16_t)diff;
        }
        for (int n = 0; n < 16; ++n) { int x = i + ima_index_tbl[n]; if (x < 0) x = 0; if (x > 88) x = 88; ima_next_tbl[i][n] = (uint8_t)x; }
    }
    ima_tbl_ready = 1;
}
/* adpcm_block per channel: frames 1..63 from the first 63 nibbles, in their order (group g's 4 bytes, each byte's low
 * nibble first); the 64th nibble's sample is never stored and the predictor and index die with the block, so it is not
 * decoded. The clamp to int16 is SSAT #16 on ARM (the same saturation). The same values in the same places. */
#if defined(__ARM_FEATURE_SAT)
#include <arm_acle.h>
#define XA_SAT16(s) __ssat((s), 16)
#else
#define XA_SAT16(s) ((s) > 32767 ? 32767 : (s) < -32768 ? -32768 : (s))
#endif
#define XA_IMA_NIB(nibble)                                                                     \
    do {                                                                                       \
        const unsigned n_ = (nibble);                                                          \
        int df_ = ima_mag_tbl[idx][n_ & 7u]; if (n_ & 8u) df_ = -df_;                          \
        pred = XA_SAT16(pred + df_);                                                           \
        idx = ima_next_tbl[idx][n_];                                                           \
        *o = (int16_t)pred; o += channels;                                                     \
    } while (0)
static void adpcm_block_fast(const uint8_t *src, int channels, int16_t *out)
{
    if (!ima_tbl_ready) ima_tables_make();
    for (int ch = 0; ch < channels; ++ch) {
        int pred = (int16_t)(src[ch * 4] | (src[ch * 4 + 1] << 8));
        int idx = src[ch * 4 + 2]; if (idx > 88) idx = 88;
        out[ch] = (int16_t)pred;
        const uint8_t *p = src + 4 * channels + ch * 4;
        int16_t *o = out + channels + ch;
        for (int g = 0; g < 8; ++g, p += 4 * channels) {
            const uint32_t w = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
            XA_IMA_NIB(w & 15u);         XA_IMA_NIB((w >> 4) & 15u);  XA_IMA_NIB((w >> 8) & 15u);  XA_IMA_NIB((w >> 12) & 15u);
            XA_IMA_NIB((w >> 16) & 15u); XA_IMA_NIB((w >> 20) & 15u); XA_IMA_NIB((w >> 24) & 15u);
            if (g == 7) break;           /* the block's 64th nibble: not stored */
            XA_IMA_NIB(w >> 28);
        }
    }
}
/* voice_refill with the same state changes; only the PCM and ADPCM decoding are cheaper (see above) */
static __attribute__((noinline)) int voice_refill_fast(xa_voice *v)
{
    const uint8_t *src; uint32_t avail;
    uint8_t page_block[64 * 2 * 2];
    if (v->kind == 1) {
        if (!v->data || !v->size) return 0;
        uint32_t end = v->size;
        if (v->looping && v->loop_len && v->loop_start + v->loop_len <= v->size) end = v->loop_start + v->loop_len;
        if (v->pos >= end) {
            if (!v->looping) { v->playing = 0; return 0; }
            v->pos = (v->loop_len && v->loop_start < v->size) ? v->loop_start : 0;
            if (v->pos >= end) return 0;
        }
        uint32_t address = v->data + v->pos;
        src = (const uint8_t *)X_G(address); avail = end - v->pos;
        uint32_t bytes = v->adpcm ? 36u * (uint32_t)v->channels
            : 64u * (uint32_t)v->channels * (uint32_t)(v->bits / 8);
        if (bytes > avail) bytes = avail;
        if (bytes > 4096u - (address & 0xfffu)) {
            x_guest_read(page_block, address, bytes);
            src = page_block;
        }
    } else if (v->pull) {
        uint32_t n = v->pull(v->pull_ctx, v->blk, 64), fb = (uint32_t)v->channels * 2u;
        int ended = n == 0xFFFFFFFFu;
        if (ended) n = 0;
        v->pull_credit += n * fb;
        while (v->rd < v->nq) {
            xa_pkt *p = &v->q[(v->qhead + v->rd) % XA_MAX_PKTS];
            if (!ended && v->pull_credit < p->size) break;
            v->pull_credit = v->pull_credit > p->size ? v->pull_credit - p->size : 0;
            p->consumed = 1; v->rd++;
        }
        if (v->rd >= v->nq && v->pull_credit > 16u * 8192u) v->pull_credit = 16u * 8192u;
        v->blk_frames = (int)n; v->blk_i = 0;
        return n > 0;
    } else {
        uint32_t need = v->adpcm ? v->block_align : (uint32_t)v->channels * (uint32_t)(v->bits / 8) * 64u;
        if (need > sizeof v->carry) need = sizeof v->carry;
        while (v->ncarry < need) {
            if (v->rd >= v->nq) return 0;
            xa_pkt *p = &v->q[(v->qhead + v->rd) % XA_MAX_PKTS];
            if (v->pkt_pos >= p->size) { p->consumed = 1; v->rd++; v->pkt_pos = 0; continue; }
            uint32_t take = p->size - v->pkt_pos; if (take > need - v->ncarry) take = need - v->ncarry;
            x_guest_read(v->carry + v->ncarry, p->guest + v->pkt_pos, take);
            v->ncarry += take; v->pkt_pos += take;
        }
        src = v->carry; avail = v->ncarry;
    }
    uint32_t used;
    if (v->adpcm) {
        if (avail < v->block_align) { used = avail; v->blk_frames = 0; }
        else { adpcm_block_fast(src, v->channels, v->blk); v->blk_frames = 64; used = v->block_align; }
    } else {
        uint32_t fb = (uint32_t)v->channels * (uint32_t)(v->bits / 8), n;
        if (fb == 1u || fb == 2u || fb == 4u) n = avail >> (fb >> 1);    /* 1, 2, 4 -> >> 0, 1, 2 */
        else n = avail / fb;
        if (n > 64) n = 64;
        const uint32_t count = n * (uint32_t)v->channels;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        if (v->bits == 16) memcpy(v->blk, src, (size_t)count * 2u);
#else
        if (v->bits == 16) { for (uint32_t k = 0; k < count; ++k) v->blk[k] = (int16_t)(src[2 * k] | (src[2 * k + 1] << 8)); }
#endif
        else { for (uint32_t k = 0; k < count; ++k) v->blk[k] = (int16_t)((src[k] - 128) * 256); }
        v->blk_frames = (int)n; used = n * fb;
        if (!n) { used = avail; }
    }
    v->blk_i = 0;
    if (v->kind == 1) v->pos += used;
    else { if (used >= v->ncarry) v->ncarry = 0; else { memmove(v->carry, v->carry + used, v->ncarry - used); v->ncarry -= used; } }
    return v->blk_frames > 0;
}

/* One voice's grain in each form: the old loop's steps in the same order, its state in locals. Before a refill the
 * locals go back to *v (the refill finds what the old loop left there; it reads none of frac, prev, last or
 * frames_out, and frames_out has no reader outside the mixer, so that one is added once, at the end); after it they come
 * back from *v. A refill that fails ends the voice's grain as before: frac = 0, the rest silent. */
#define XMF_REFILL_OR_END(write_back, reload)                                                              \
    do {                                                                                                   \
        write_back;                                                                                        \
        if (!voice_refill_fast(v)) { v->frac = 0; v->frames_out += (uint64_t)((a - acc) >> 1); return; }   \
        reload;                                                                                            \
    } while (0)

/* mono, prev[1] == prev[0] and last[1] == last[0] at the start: each source frame sets prev[1] = last[1] (== last[0] ==
 * the new prev[0]) and last[1] = the new last[0], so channel 1 equals channel 0 for the whole grain and r == l.
 * Kept: p = prev and d = last - prev (last = p + d: one register fewer); a source frame is p += d (= the old last),
 * then d = the new last - p - the same ints as the old loop's prev / last - prev. */
static __attribute__((noinline)) void mix_voice_mono(xa_voice *v, int32_t *acc, int frames, uint32_t step, int vol)
{
    uint32_t frac = v->frac;
    int p = v->prev[0], d = v->last[0] - p;
    const int16_t *s = v->blk + v->blk_i, *se = v->blk + v->blk_frames;
    int32_t *a = acc, *const ae = acc + 2 * frames;
    for (; a != ae; a += 2) {
        frac += step;
        if (frac >= 0x10000u) {
            do {
                if (s >= se)
                    XMF_REFILL_OR_END((v->blk_i = (int)(s - v->blk), v->frac = frac, v->prev[0] = v->prev[1] = (int16_t)p,
                                       v->last[0] = v->last[1] = (int16_t)(p + d)),
                                      (s = v->blk + v->blk_i, se = v->blk + v->blk_frames, frac = v->frac,
                                       p = v->prev[0], d = v->last[0] - p));
                p += d; d = *s++ - p; frac -= 0x10000u;
            } while (frac >= 0x10000u);
        }
        const int y = ((p + ((d * (int)(frac >> 8)) >> 8)) * vol) >> 8;
        a[0] += y; a[1] += y;
    }
    v->frac = frac; v->blk_i = (int)(s - v->blk); v->frames_out += (uint64_t)frames;
    v->prev[0] = v->prev[1] = (int16_t)p; v->last[0] = v->last[1] = (int16_t)(p + d);
}
static __attribute__((noinline)) void mix_voice_stereo(xa_voice *v, int32_t *acc, int frames, uint32_t step, int vol)
{
    uint32_t frac = v->frac;
    int p0 = v->prev[0], p1 = v->prev[1], d0 = v->last[0] - p0, d1 = v->last[1] - p1;
    const int16_t *s = v->blk + 2 * v->blk_i, *se = v->blk + 2 * v->blk_frames;
    int32_t *a = acc, *const ae = acc + 2 * frames;
    for (; a != ae; a += 2) {
        frac += step;
        if (frac >= 0x10000u) {
            do {
                if (s >= se)
                    XMF_REFILL_OR_END((v->blk_i = (int)((s - v->blk) >> 1), v->frac = frac, v->prev[0] = (int16_t)p0, v->prev[1] = (int16_t)p1,
                                       v->last[0] = (int16_t)(p0 + d0), v->last[1] = (int16_t)(p1 + d1)),
                                      (s = v->blk + 2 * v->blk_i, se = v->blk + 2 * v->blk_frames, frac = v->frac,
                                       p0 = v->prev[0], p1 = v->prev[1], d0 = v->last[0] - p0, d1 = v->last[1] - p1));
                p0 += d0; p1 += d1; d0 = s[0] - p0; d1 = s[1] - p1; s += 2; frac -= 0x10000u;
            } while (frac >= 0x10000u);
        }
        const int t = (int)(frac >> 8);
        a[0] += ((p0 + ((d0 * t) >> 8)) * vol) >> 8;
        a[1] += ((p1 + ((d1 * t) >> 8)) * vol) >> 8;
    }
    v->frac = frac; v->blk_i = (int)((s - v->blk) >> 1); v->frames_out += (uint64_t)frames;
    v->prev[0] = (int16_t)p0; v->prev[1] = (int16_t)p1; v->last[0] = (int16_t)(p0 + d0); v->last[1] = (int16_t)(p1 + d1);
}
/* any channel count, both channels kept (a mono voice whose channel 1 still differs, e.g. stale prev/last after Play), and
 * vol == 0 (silent: (l * 0) >> 8 == 0 adds nothing, so only the voice's advance is done) */
static inline __attribute__((always_inline)) void mix_voice_any(xa_voice *v, int32_t *acc, int frames, uint32_t step, int vol, const int silent)
{
    const int ch = v->channels;
    uint32_t frac = v->frac;
    int p0 = v->prev[0], p1 = v->prev[1], l0 = v->last[0], l1 = v->last[1], d0 = l0 - p0, d1 = l1 - p1;
    int bi = v->blk_i, bf = v->blk_frames;
    int32_t *a = acc, *const ae = acc + 2 * frames;
    for (; a != ae; a += 2) {
        frac += step;
        if (frac >= 0x10000u) {
            do {
                if (bi >= bf)
                    XMF_REFILL_OR_END((v->blk_i = bi, v->frac = frac, v->prev[0] = (int16_t)p0, v->prev[1] = (int16_t)p1,
                                       v->last[0] = (int16_t)l0, v->last[1] = (int16_t)l1),
                                      (bi = v->blk_i, bf = v->blk_frames, frac = v->frac, l0 = v->last[0], l1 = v->last[1]));
                p0 = l0; p1 = l1;
                l0 = v->blk[bi * ch]; l1 = ch == 2 ? v->blk[bi * ch + 1] : l0;
                bi++; frac -= 0x10000u;
            } while (frac >= 0x10000u);
            d0 = l0 - p0; d1 = l1 - p1;
        }
        if (!silent) {
            const int t = (int)(frac >> 8);
            a[0] += ((p0 + ((d0 * t) >> 8)) * vol) >> 8;
            a[1] += ((p1 + ((d1 * t) >> 8)) * vol) >> 8;
        }
    }
    v->frac = frac; v->blk_i = bi; v->frames_out += (uint64_t)frames;
    v->prev[0] = (int16_t)p0; v->prev[1] = (int16_t)p1; v->last[0] = (int16_t)l0; v->last[1] = (int16_t)l1;
}
static __attribute__((noinline)) void mix_voice_gen(xa_voice *v, int32_t *acc, int frames, uint32_t step, int vol) { mix_voice_any(v, acc, frames, step, vol, 0); }
static __attribute__((noinline)) void mix_voice_silent(xa_voice *v, int32_t *acc, int frames, uint32_t step) { mix_voice_any(v, acc, frames, step, 0, 1); }

/* review merge (11-17): A9's hand-over between two voices here too (split = XA_SPLIT(), read once a grain). Each mix_voice_*
 * has written the voice's whole state back to *v before it returns, so a game thread let in by XA_YIELD sees, and the next
 * voice reads, the same memory as after the old loop's voice; the yield comes after every used + playing voice, as there. */
static void mix_grain_fast(int32_t *acc, int frames, int split)
{
    for (int vi = 0; vi < XA_MAX_VOICES; ++vi) {
        xa_voice *v = &g_v[vi];
        if (!v->used || !v->playing) continue;
        int rate = v->freq_override ? v->freq_override : v->rate;
        uint32_t step = (rate >= 0 && rate < (1 << 22)) ? ((uint32_t)rate << 10) / 750u
                                                       : (uint32_t)(((uint64_t)rate << 16) / XA_OUT_RATE);
        int vol = (int)(v->volume * 256.0f * g_master_pct / 100.0f);
        if (frames > 0) {
            if (vol == 0) mix_voice_silent(v, acc, frames, step);
            else if (v->channels == 2) mix_voice_stereo(v, acc, frames, step, vol);
            else if (v->channels == 1 && v->prev[1] == v->prev[0] && v->last[1] == v->last[0]) mix_voice_mono(v, acc, frames, step, vol);
            else mix_voice_gen(v, acc, frames, step, vol);
        }
        if (split) XA_YIELD();                       /* A9: AUDIO LOCK LW - a waiting game thread in, between two voices */
    }
}
static void clip_out_fast(int16_t *out, const int32_t *acc, int frames)
{
    int k = 0;
    const int n = frames * 2;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; k + 8 <= n; k += 8)
        vst1q_s16(out + k, vcombine_s16(vqmovn_s32(vld1q_s32(acc + k)), vqmovn_s32(vld1q_s32(acc + k + 4))));
#endif
    for (; k < n; ++k) { int32_t s = acc[k]; out[k] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s); }
}

void xk_audio_mix(int16_t *out, int frames)
{
    static int32_t acc[XA_GRAIN * 2];
    if (frames > XA_GRAIN) frames = XA_GRAIN;
    memset(acc, 0, (size_t)frames * 2 * sizeof acc[0]);
    const int split = XA_SPLIT();                /* A9: AUDIO LOCK LW, read once a grain */
    xk_audio_lock();
    const int fast = dpl_audio_fastmix;          /* A9b: once a grain, under the lock */
    if (fast) mix_grain_fast(acc, frames, split);
    else
    for (int vi = 0; vi < XA_MAX_VOICES; ++vi) {
        xa_voice *v = &g_v[vi];
        if (!v->used || !v->playing) continue;
        int rate = v->freq_override ? v->freq_override : v->rate;
        uint32_t step = (uint32_t)(((uint64_t)rate << 16) / XA_OUT_RATE);      /* source frames per output frame, 16.16 */
        int vol = (int)(v->volume * 256.0f * g_master_pct / 100.0f);
        for (int f = 0; f < frames; ++f) {
            /* advance the source position by step; fetch frames as needed; linear interpolation between the
             * previous and current source frame (sample-and-hold imaged the 22 kHz sources as a hiss) */
            v->frac += step;
            while (v->frac >= 0x10000u) {
                if (v->blk_i >= v->blk_frames && !voice_refill(v)) { v->frac = 0; goto next_voice_or_silence; }
                v->prev[0] = v->last[0]; v->prev[1] = v->last[1];
                v->last[0] = v->blk[v->blk_i * v->channels];
                v->last[1] = v->channels == 2 ? v->blk[v->blk_i * v->channels + 1] : v->last[0];
                v->blk_i++; v->frac -= 0x10000u;
            }
            int t = (int)(v->frac >> 8);                                   /* 0..255 */
            int l = v->prev[0] + (((v->last[0] - v->prev[0]) * t) >> 8);
            int r = v->prev[1] + (((v->last[1] - v->prev[1]) * t) >> 8);
            acc[f * 2] += (l * vol) >> 8;
            acc[f * 2 + 1] += (r * vol) >> 8;
            v->frames_out++;
            continue;
        next_voice_or_silence:
            break;                                   /* starved (stream) or finished (buffer): rest of this grain silent */
        }
        if (split) XA_YIELD();                       /* A9: AUDIO LOCK LW - a waiting game thread in, between two voices */
    }
    /* Optional title-specific gain stage on unsaturated sums, under the mixer
     * lock. The default build has no additional call or altered sample path. */
#ifdef XK_AUDIO_OUTPUT_FILTER
    extern void XK_AUDIO_OUTPUT_FILTER(int32_t *, int);
    XK_AUDIO_OUTPUT_FILTER(acc, frames);
#endif
    xk_audio_unlock();
    g_last_mix_us = xk_os_monotonic_us();
    if (fast) { clip_out_fast(out, acc, frames); return; }
    for (int k = 0; k < frames * 2; ++k) { int32_t s = acc[k]; out[k] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s); }
}

/* r413 (port, MIXER CORE): the sink's grains, the microseconds spent mixing them, and the grains whose mixing took longer
 * than a grain lasts (XA_GRAIN frames at XA_OUT_RATE, ~21.3 ms: the sink would starve) - read by the port's 5 s [audio] line */
volatile uint32_t xk_audio_grains, xk_audio_late;
volatile uint64_t xk_audio_mix_us;
/* the sink thread: mix a grain, hand it to the OS, repeat */
static void mixer_thread(void *arg)
{
    (void)arg;
    const uint64_t grain_us = (uint64_t)XA_GRAIN * 1000000u / XA_OUT_RATE;
    /* The sink can retain the submitted grain until the next write. Keep it
     * immutable while preparing the next one; each DMA buffer is 64-byte aligned. */
    _Alignas(64) static int16_t buf[2][XA_GRAIN * 2];
    unsigned slot = 0;
    for (;;) {
        const uint64_t t0 = xk_os_monotonic_us();
        xk_audio_mix(buf[slot], XA_GRAIN);
        const uint64_t d = xk_os_monotonic_us() - t0;
        xk_audio_mix_us += d; ++xk_audio_grains; if (d > grain_us) ++xk_audio_late;
        xk_os_audio_write(buf[slot], XA_GRAIN);
        slot ^= 1;
    }
}
/* r413 (port): the mixer's entry, so the Vita's thread helper can tell the mixer from other threads it starts (the sampling profiler) */
void (*const xk_audio_mixer_entry)(void *) = mixer_thread;
int xk_audio_start(void) { return xk_os_audio_thread_start(mixer_thread, NULL); }
