/* dpl_wma_hle.c - the XDK WMA decoder DPL plays its music through, answered by dpl_wma.c (FFmpeg on its own
 * core) instead of the lifted library (profile function_overrides).
 *
 * The game (0x001CEFC0) opens a track as WmaCreate(&params, &[0x375620]) at 0x002B542D, params =
 * { pszFileName (0), hFile (DRIVER4.L03, [0x310CA4]), dwFileOffset ([0x37561C], where the ASF file
 * starts in the archive), dwLookaheadBufferSize (64 KB) }. It reads the format through GetFileHeader,
 * creates a DirectSound stream for it, and its packet fill (0x001CFB20) asks Process(NULL, packet) for 8 KB
 * of PCM at a time; a packet that comes back empty is the end of the track - it flushes the stream,
 * releases the decoder and opens the next. The lifted decoder never produced a sample here (its reads are
 * overlapped ReadFile + GetOverlappedResult, completed in DoWork), so the game went through a track every
 * 1.3 s, reopening the archive each time, and spent most of each frame in WMADEC doing it.
 *
 * The object keeps the original's shape (0x94 bytes, vtable 0x002F83FC at +0, reference count at +4) so
 * the game's virtual calls land on these, by the vtable's entries:
 *   +00 AddRef 2B5285   +04 Release 2B53F7   +08 GetInfo 2B4FDF   +0C GetStatus 2B5021   +10 Process 2B5307
 *   +14 Discontinuity 2B501C   +18 Flush 2B52A3   +1C Seek 2B50DA   +20 GetLength 2B5140   +24 DoWork 2B4F0F
 *   +28 GetFileHeader 2B50A0   +2C GetFileContentDescription 2B5056
 * WMAXMOFILEHEADER { dwVersion, dwSampleRate, dwNumChannels, dwDuration (ms), dwBitrate };
 * XMEDIAPACKET { pvBuffer, dwMaxSize, pdwCompletedSize, pdwStatus, hCompletionEvent, prtTimestamp };
 * XMEDIAINFO { dwFlags, dwInputSize, dwOutputSize, dwMaxLookahead }. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xk.h"
#include "xk_fixdt.h"   /* R443 (port, 11-15): FIXED DT: the replay clock V (weak until the package is linked) */
#include "dpl_wma.h"

#define WMA_VTBL        0x002F83FCu
#define WMA_OBJ_SIZE    0x94u
#define E_FAIL_         0x80004005u
#define E_OUTOFMEMORY_  0x8007000Eu
#define XMO_STATUSF_ACCEPT_OUTPUT_DATA 0x2u

typedef struct { uint32_t obj; dpl_wma *w; dpl_wma_info info; uint64_t bytes_out; int bound, voice, cut; unsigned calls; uint32_t bufs[32];
                 uint64_t v_base; int v_end; } wma_slot;   /* cut: r331 the cut-track slot + 1; v_base, v_end: R443 (port, 11-15): FIXED DT (below) */
static wma_slot g_wma[8];

/* R443 (port, 11-15): FIXED DT (Recchain's switch dpl_fixdt_hz, xk_fixdt.h). ON, a track's end follows the guest's
 * virtual clock V, never the mixer or the decoder's pace: a track played through a mixer voice (bound) ends once its stream has
 * completed the track's length (the header's, as GetLength) on V - xd3d.c counts the bytes it completes on V inside the guest's
 * DirectSound calls (v_base: the count at the bind or the rewind); a track the packets carry (not bound) ends where its decoded
 * PCM ends (v_end), the game thread waiting for the decoder instead of padding with silence, so every packet holds the same
 * bytes each run. All on the game thread, inside the guest's call. OFF: the mixer's and the decoder's, as before. */
int xd3d_ds_voice_played(int voice, uint64_t *bytes);    /* xd3d.c: 0 = no stream on that voice */
#define WMA_FIXDT() xk_fixdt_on()
static uint64_t wma_total(const wma_slot *s)             /* the track's PCM bytes, as GetLength reports them */
{
    return (uint32_t)((uint64_t)s->info.duration_ms * s->info.rate / 1000u) * s->info.channels * 2u;
}
static int wma_end_v(const wma_slot *s)
{
    const uint64_t total = wma_total(s);
    if (!total) {
        static int said;
        if (!said) { said = 1; XK_LOG("[wma] [fail] [fixdt] %08X: the track's header gives no length: with FIXED DT its end still follows the mixer (wall time)\n", s->obj); }
        return dpl_wma_finished(s->w);
    }
    if (!s->bound) return s->v_end;
    uint64_t done;
    if (!xd3d_ds_voice_played(s->voice, &done)) return 1;  /* its stream is gone: the track is over */
    return done - s->v_base >= total;
}
static uint32_t wma_read_v(const wma_slot *s, uint8_t *tmp, uint32_t max)
{
    const uint32_t frame = s->info.channels * 2u, want = frame ? max - max % frame : max;
    for (unsigned ms = 0;; ++ms) {
        uint32_t have; int eof;
        dpl_wma_stats(s->w, &have, &eof);
        if (have >= want || eof) break;
        if (ms >= 5000) {
            static unsigned n;
            if (n++ < 4) XK_LOG("[wma] [fail] [fixdt] %08X: the decoder is 5 s behind: this packet is padded with silence (FIXED DT runs differ from here)\n", s->obj);
            break;
        }
        xk_os_sleep_us(1000);
    }
    return dpl_wma_read(s->w, tmp, max, 0);
}

/* The music plays from the decoder, not from the game's packets: the game refills its 10 packets (0.46 s)
 * once a frame, and at a few frames a second they ran dry between refills - music in bursts. So the
 * DirectSound layer, seeing the game queue one of the packet buffers this decoder filled
 * (CDirectSoundStream_Process), binds that stream's mixer voice to the decoder's ring (dpl_wma_bind) and
 * the mixer thread pulls the music itself. The packets the game gets back hold silence; they still pace
 * its logic (completed as that much music has played), and an empty one still ends the track. */
#include "xk_audio.h"
int dpl_wma_bind(uint32_t buf, int voice)
{
    for (unsigned i = 0; i < 8; ++i) {
        wma_slot *s = &g_wma[i];
        if (!s->obj || !s->w || s->bound) continue;
        for (unsigned k = 0; k < 32; ++k)
            if (s->bufs[k] == buf) {
                xk_audio_stream_set_pull(voice, dpl_wma_pull, s->w);
                s->bound = 1; s->voice = voice;
                if (WMA_FIXDT()) xd3d_ds_voice_played(voice, &s->v_base);   /* R443 (port, 11-15): FIXED DT: this track's start on its stream */
                { static unsigned n; if (n++ < 8) XK_LOG("[wma] %08X: playing through mixer voice %d (pulled, not packet-fed)\n", s->obj, voice); }
                return 1;
            }
    }
    return 0;
}

static wma_slot *slot_of(uint32_t obj)
{
    for (unsigned i = 0; i < 8; ++i) if (obj && g_wma[i].obj == obj) return &g_wma[i];
    return NULL;
}
static wma_slot *free_slot(void)
{
    for (unsigned i = 0; i < 8; ++i) if (!g_wma[i].obj && !g_wma[i].w) return &g_wma[i];
    return NULL;
}

/* r320 (the user's PROTOTYPE MUSIC, dev tools' devtools_music): with dpl_music_proto on, a track the game opens at
 * (archive Lnn, offset) that ux0:data/DPLVita/proto_music/mapping.tsv names, and whose file is there, plays from that
 * file (the user extracts it from their own prototype disc with proto_music.py); any other track stays retail's. From
 * the next track on (the menu's MUSIC row). */
int dpl_music_proto = 0;
#include "dpl_proto_files.h"                         /* port (12-24): the raw archives, or single files (DPL Vita Files) */
#define PROTO_DIR "ux0:data/DPLVita/proto_music/"
#define PROTO_RAW "ux0:data/DPLVita/proto/"          /* r321: the prototype's own archives (the raw disc files) */
static struct { char arch[4]; uint32_t off; char file[32]; char parch[4]; uint32_t poff; } g_pm[128];
static int g_pm_n = -1;                           /* -1: mapping.tsv not read yet */
static void pm_load(void)
{
    g_pm_n = 0;
    const char *where = PROTO_DIR;
    FILE *f = fopen(PROTO_DIR "mapping.tsv", "r");
    if (!f) { where = PROTO_RAW; f = fopen(PROTO_RAW "mapping_music.tsv", "r"); }   /* r322: proto_media.py's name */
    if (!f) f = fopen(PROTO_RAW "mapping.tsv", "r");
    if (!f) { XK_LOG("[wma] prototype music: no mapping.tsv in %s or %s - retail music\n", PROTO_DIR, PROTO_RAW); return; }
    char line[512];
    while (fgets(line, sizeof line, f) && g_pm_n < (int)(sizeof g_pm / sizeof g_pm[0])) {
        char *col[12]; int n = 0;
        for (char *p = line, *t; n < 12 && (t = strsep(&p, "\t\r\n")) != NULL; ) col[n++] = t;
        if (n < 11 || col[2][0] != 'L' || col[6][0] != 'L') continue;      /* the header, or a slot with no prototype track */
        strncpy(g_pm[g_pm_n].arch, col[2], 3); g_pm[g_pm_n].arch[3] = 0;
        g_pm[g_pm_n].off = (uint32_t)strtoul(col[3], NULL, 0);
        strncpy(g_pm[g_pm_n].parch, col[6], 3); g_pm[g_pm_n].parch[3] = 0;
        g_pm[g_pm_n].poff = (uint32_t)strtoul(col[7], NULL, 0);
        g_pm[g_pm_n].file[0] = 0;                         /* (mapping_music.tsv has no file column: its col 10 is a SHA-1) */
        if (strstr(col[10], ".wma")) strncpy(g_pm[g_pm_n].file, col[10], sizeof g_pm[0].file - 1);
        g_pm_n++;
    }
    fclose(f);
    XK_LOG("[wma] prototype music: %d tracks mapped (%smapping.tsv)\n", g_pm_n, where);
}
static int pm_exists(const char *p) { FILE *t = fopen(p, "rb"); if (!t) return 0; fclose(t); return 1; }
/* the prototype's copy for (path, offset): a path (malloc'd) and *poff, or NULL - the extracted file in proto_music/,
 * else (r321) the prototype's own archive in proto/ at its offset; the archive is the last 3 characters of the path's
 * name (L02 / L03) */
static char *pm_redirect(const char *path, uint32_t offset, uint32_t *poff)
{
    if (dpl_music_proto != 1 || !path) return NULL;   /* r331: 2 (RETAIL + PROTO) keeps retail's recordings */
    if (g_pm_n < 0) pm_load();
    const size_t n = strlen(path);
    if (n < 3) return NULL;
    const char *a = path + n - 3;
    for (int i = 0; i < g_pm_n; ++i)
        if (g_pm[i].off == offset && (a[0] == 'L' || a[0] == 'l') && !strcmp(a + 1, g_pm[i].arch + 1)) {
            char *p = (char *)malloc(96);
            if (!p) return NULL;
            if (g_pm[i].file[0]) {
                snprintf(p, 96, PROTO_DIR "%s", g_pm[i].file);
                if (pm_exists(p)) { *poff = 0; return p; }
            }
            if (dpl_proto_where(g_pm[i].parch, g_pm[i].poff, p, 96, poff)) return p;
            XK_LOG("[wma] prototype music: neither %s%s nor %sdriver4.%s nor its single file there - retail's track\n", PROTO_DIR, g_pm[i].file, PROTO_RAW, g_pm[i].parch);
            free(p);
            return NULL;
        }
    return NULL;
}

/* port (12-24, the user: "a toggle for that too, if the files are there"): DIALOGUE = PROTOTYPE. The missions' spoken lines are streams of the same kind
 * (LOCALE\\ENGLISH\\MUSIC\\*.XA): proto/list_music.tsv's rows of kind "speech" that both discs have (22 lines, two territories = 44 places). A line the
 * prototype does not have, or whose file is not there, stays retail's. Read at each stream's create: from the next line on. */
int dpl_dialog_proto = 0;                         /* the menu's DIALOGUE (key dialog, default RETAIL) */
static struct { char arch[4]; uint32_t off; char parch[4]; uint32_t poff; } g_ps[64];
static int g_ps_n = -1;
static void ps_load(void)
{
    g_ps_n = 0;
    FILE *f = fopen(PROTO_RAW "list_music.tsv", "r");
    if (!f) return;
    char line[800];
    while (fgets(line, sizeof line, f)) {
        char *col[9]; int n = 0;
        for (char *p = line, *t; n < 9 && (t = strsep(&p, "\t\r\n")) != NULL; ) col[n++] = t;
        if (n < 8 || strcmp(col[1], "speech") || col[2][0] != 'L' || col[6][0] != 'L') continue;
        if (g_ps_n == (int)(sizeof g_ps / sizeof g_ps[0])) { XK_LOG("[wma] [fail] dialogue: more than %d spoken lines in list_music.tsv, the rest stay retail's\n", g_ps_n); break; }
        snprintf(g_ps[g_ps_n].arch, sizeof g_ps[0].arch, "%.3s", col[2]);
        g_ps[g_ps_n].off = (uint32_t)strtoul(col[3], NULL, 0);
        snprintf(g_ps[g_ps_n].parch, sizeof g_ps[0].parch, "%.3s", col[6]);
        g_ps[g_ps_n].poff = (uint32_t)strtoul(col[7], NULL, 0);
        g_ps_n++;
    }
    fclose(f);
}
/* one of the prototype's spoken lines is there (the menus' rows show only then); looked at once a boot */
int dpl_dialog_have(void)
{
    static int have = -1;
    if (have < 0) {
        ps_load();
        have = 0;
        for (int i = 0; i < g_ps_n && !have; ++i) have = dpl_proto_have(g_ps[i].parch, g_ps[i].poff) != 0;
        XK_LOG("[wma] prototype dialogue: %d places listed, files %s\n", g_ps_n, have ? "there" : "not there");
    }
    return have;
}
static char *ps_redirect(const char *path, uint32_t offset, uint32_t *poff)
{
    if (!dpl_dialog_proto || !path) return NULL;
    if (g_ps_n < 0) ps_load();
    const size_t n = strlen(path);
    if (n < 3) return NULL;
    const char *a = path + n - 3;
    for (int i = 0; i < g_ps_n; ++i)
        if (g_ps[i].off == offset && (a[0] == 'L' || a[0] == 'l') && !strcmp(a + 1, g_ps[i].arch + 1)) {
            char *p = (char *)malloc(96);
            if (!p) return NULL;
            if (dpl_proto_where(g_ps[i].parch, g_ps[i].poff, p, 96, poff)) return p;
            XK_LOG("[wma] prototype dialogue: neither " PROTO_RAW "driver4.%s nor its single file there - retail's line\n", g_ps[i].parch);
            free(p);
            return NULL;
        }
    return NULL;
}

/* r331 (the user 10-26: MUSIC RETAIL + PROTO = dpl_music_proto 2): the prototype's cut songs in retail's free playlist
 * slots. Dev tools' row for the IMG lookup 0x1D7600 (dpl_music_cuttracks) answers the names no index entry has - 1978
 * MUSIC\17, 44..48 (dpl_music_cut_eras bit 0), 2006 MUSIC\93..96 (bit 1) - with archive 3 at dwFileOffset
 * dpl_music_cut_base + slot * 0x800 (past every archive's end), so the game plays them in its own order. Here such an
 * offset becomes one of that era's cut songs, from ux0:data/DPLVita/proto/cut_tracks.tsv (dev tools' devtools_cuttracks:
 * era order name source proto_archive proto_offset size seconds kind; columns found by the header's names, in the file's
 * order). Rules from dev tools' RE of the open 0x1D2A70:
 *   - a sentinel's create must not fail: a failed create leaves the stream state [0x375608] at 2 and every later track
 *     fails until teardown. So an era's bit is set only when one of its songs' archives is there, and an open that fails
 *     falls through to the era's next song;
 *   - the game opens the NEXT order entry on a pause / menu / restart; the same name again only on the jukebox's prev,
 *     select or the order's wrap. So a slot keeps its song until that song has played to its end (dpl_wma's end at the
 *     release), and only then does the slot's next open take the era's next song. */
extern uint32_t dpl_music_cut_base __attribute__((weak));
extern uint32_t dpl_music_cut_eras __attribute__((weak));
typedef struct { char name[40]; char arch[4]; uint32_t off; int ok; } cut_track;
static cut_track g_cut[2][32];
static int g_cut_n[2] = { -1, -1 }, g_cut_ok[2];
static unsigned g_cut_next[2];
static int g_slot_song[97];                       /* the slot's song + 1 (0: none picked) */
static int col_of(char **col, int n, const char *a, const char *b)
{
    for (int i = 0; i < n; ++i) if (!strcmp(col[i], a) || (b && !strcmp(col[i], b))) return i;
    return -1;
}
static void cut_load(void)
{
    g_cut_n[0] = g_cut_n[1] = 0; g_cut_ok[0] = g_cut_ok[1] = 0;
    const char *file = PROTO_RAW "cut_tracks.tsv";
    FILE *f = fopen(file, "r");
    if (!f) { XK_LOG("[wma] [fail] cut tracks: no %s - RETAIL + PROTO plays retail's songs only\n", file); return; }
    char line[700];
    int c_era = -1, c_arch = -1, c_off = -1, c_name = -1, c_src = -1, c_kind = -1, head = 1;
    while (fgets(line, sizeof line, f)) {
        char *col[16]; int n = 0;
        for (char *p = line, *t; n < 16 && (t = strsep(&p, "\t\r\n")) != NULL; ) col[n++] = t;
        if (head) {
            head = 0;
            c_era = col_of(col, n, "era", NULL); c_arch = col_of(col, n, "proto_archive", "archive");
            c_off = col_of(col, n, "proto_offset", "offset"); c_name = col_of(col, n, "name", NULL);
            c_src = col_of(col, n, "source", NULL); c_kind = col_of(col, n, "kind", NULL);
            if (c_era < 0 || c_arch < 0 || c_off < 0) { XK_LOG("[wma] [fail] cut tracks: %s has no era / archive / offset column\n", file); break; }
            continue;
        }
        if (c_era >= n || c_arch >= n || c_off >= n || col[c_arch][0] != 'L') continue;
        if (c_src >= 0 && (c_src >= n || strcmp(col[c_src], "proto"))) continue;
        if (c_kind >= 0 && c_kind < n && strcmp(col[c_kind], "song")) continue;
        const int era = strstr(col[c_era], "2006") ? 1 : strstr(col[c_era], "1978") ? 0 : -1;
        if (era < 0 || g_cut_n[era] >= 32) continue;
        cut_track *t = &g_cut[era][g_cut_n[era]++];
        snprintf(t->name, sizeof t->name, "%s", c_name >= 0 && c_name < n ? col[c_name] : "?");
        snprintf(t->arch, sizeof t->arch, "%.3s", col[c_arch]);
        t->off = (uint32_t)strtoul(col[c_off], NULL, 0);
        t->ok = dpl_proto_have(t->arch, t->off);
        if (t->ok) g_cut_ok[era]++;
        else XK_LOG("[wma] [fail] cut tracks: %s (%s) - neither " PROTO_RAW "driver4.%s nor its single file there\n", t->name, era ? "2006" : "1978", t->arch);
    }
    fclose(f);
    XK_LOG("[wma] cut tracks: 1978 %d of %d playable, 2006 %d of %d (%s)\n", g_cut_ok[0], g_cut_n[0], g_cut_ok[1], g_cut_n[1], file);
}
/* the menu's MUSIC row (dpl_menu.c ap_music, the frame boundary): which eras' free slots dev tools' row resolves */
void dpl_music_cut_refresh(void)
{
    if (dpl_music_proto == 2 && g_cut_n[0] < 0) cut_load();
    const uint32_t eras = dpl_music_proto == 2 ? (g_cut_ok[0] > 0 ? 1u : 0u) | (g_cut_ok[1] > 0 ? 2u : 0u) : 0u;
    if (&dpl_music_cut_eras) {
        if (dpl_music_cut_eras != eras) XK_LOG("[wma] cut tracks: era slots %s%s%s\n", eras & 1 ? "1978 " : "", eras & 2 ? "2006" : "", eras ? "" : "off");
        dpl_music_cut_eras = eras;
    }
}
static uint32_t cut_base(void) { return &dpl_music_cut_base ? dpl_music_cut_base : 0x7F000000u; }
/* the k-th try for a sentinel slot (k = 0 the slot's own song, then the era's others): the file and *poff, NULL when
 * the era has no more */
static char *cut_try(uint32_t slot, unsigned k, uint32_t *poff)
{
    const int era = slot <= 48 ? 0 : 1;
    if (g_cut_n[0] < 0) cut_load();
    const int n = g_cut_n[era];
    if (n <= 0 || (int)k >= n) return NULL;
    if (!g_slot_song[slot]) {                                     /* the era's next playable song */
        for (int i = 0; i < n; ++i) {
            const int j = (int)(g_cut_next[era]++ % (unsigned)n);
            if (g_cut[era][j].ok) { g_slot_song[slot] = j + 1; break; }
        }
        if (!g_slot_song[slot]) return NULL;
    }
    const cut_track *t = &g_cut[era][(g_slot_song[slot] - 1 + (int)k) % n];
    if (!t->ok) return NULL;
    char *p = (char *)malloc(96);
    if (!p) return NULL;
    if (!dpl_proto_where(t->arch, t->off, p, 96, poff)) {   /* (its single file is gone since cut_load) a path that does not open: the caller goes on to the era's next song */
        snprintf(p, 96, PROTO_RAW "driver4.%s", t->arch);
        *poff = t->off;
    }
    XK_LOG("[wma] cut track: slot %u (%s) -> %s, %s @%u\n", slot, era ? "2006" : "1978", t->name, p, *poff);
    return p;
}

/* HRESULT WmaCreate(const params *, XFileMediaObject **) */
void xv_hle_DplWmaCreate(xctx *c)
{
    uint32_t prm = X_ARG(0), pp = X_ARG(1);
    if (pp) X_W32(pp) = 0;
    uint32_t name = X_M32(prm), handle = X_M32(prm + 4), offset = X_M32(prm + 8);
    char *path = NULL;
    if (name) {
        char guest[260];
        x_guest_read(guest, name, sizeof guest - 1); guest[sizeof guest - 1] = 0;
        path = xk_path_translate(guest, 0);
    } else {
        xk_obj *o = xk_handle_get(handle);
        if (o && o->type == XO_FILE && o->u.file.path) path = strdup(o->u.file.path);
    }
    wma_slot *s = free_slot();
    if (!path || !s) { XK_LOG("[wma] create: %s\n", !path ? "no file for the handle" : "all 8 decoders in use"); free(path); c->r[0] = E_FAIL_; X_RET(2); }
    {   /* r320: the prototype's recording of this slot instead, when the user has it */
        uint32_t poff_ = 0;
        char *pp_ = pm_redirect(path, offset, &poff_);
        if (pp_) { XK_LOG("[wma] prototype music: %s @%u -> %s @%u\n", path, offset, pp_, poff_); free(path); path = pp_; offset = poff_; }
        else if ((pp_ = ps_redirect(path, offset, &poff_)) != NULL) {   /* port (12-24): DIALOGUE = PROTOTYPE */
            XK_LOG("[wma] prototype dialogue: %s @%u -> %s @%u\n", path, offset, pp_, poff_); free(path); path = pp_; offset = poff_; }
    }
    s->cut = 0;
    if (offset >= cut_base()) {   /* r331: a cut-track slot (dev tools' sentinel offset); never a failed create */
        const uint32_t slot = (offset - cut_base()) / 0x800u;
        for (unsigned k = 0; slot <= 96 && !s->w; ++k) {
            uint32_t poff_ = 0;
            char *pp_ = cut_try(slot, k, &poff_);
            if (!pp_) break;
            s->w = dpl_wma_open(pp_, poff_, &s->info);
            if (s->w) { free(path); path = pp_; offset = poff_; s->cut = (int)slot + 1; }
            else { XK_LOG("[wma] [fail] cut track: %s @%u is not a WMA file - the era's next\n", pp_, poff_); free(pp_); }
        }
        if (!s->w) XK_LOG("[wma] [fail] cut-track slot %u: nothing playable - the music stops (state [0x375608] stays 2)\n", slot);
    } else s->w = dpl_wma_open(path, offset, &s->info);
    if (!s->w) { XK_LOG("[wma] [fail] create: %s @%u is not a WMA file (the music stops: state [0x375608] stays 2)\n", path, offset); free(path); c->r[0] = E_FAIL_; X_RET(2); }
    uint32_t obj = xk_kalloc(WMA_OBJ_SIZE);
    if (!obj) { dpl_wma_close(s->w); s->w = NULL; free(path); c->r[0] = E_OUTOFMEMORY_; X_RET(2); }
    uint8_t zero[WMA_OBJ_SIZE] = {0};
    x_guest_write(obj, zero, sizeof zero);
    X_W32(obj) = WMA_VTBL;
    X_W32(obj + 4) = 1;
    s->obj = obj;
    s->bytes_out = 0;
    {   /* every change of track (the radio's up/down); the same track reopened only counts */
        static uint32_t last_off = 0xFFFFFFFFu; static unsigned same;
        if (offset != last_off) {
            XK_LOG("[wma] track %s @%u: WMA v%u %u Hz %u ch %u kbit/s, %u.%03u s -> %08X (previous track opened %u more times)\n", path, offset,
                   s->info.version, s->info.rate, s->info.channels, s->info.bitrate / 1000, s->info.duration_ms / 1000, s->info.duration_ms % 1000, obj, same);
            last_off = offset; same = 0;
        } else same++;
    }
    free(path);
    if (pp) X_W32(pp) = obj;
    c->r[0] = 0; X_RET(2);
}

void xv_hle_DplWmaAddRef(xctx *c)
{
    uint32_t obj = X_ARG(0), n = X_M32(obj + 4) + 1;
    X_W32(obj + 4) = n;
    c->r[0] = n; X_RET(1);
}

void xv_hle_DplWmaRelease(xctx *c)
{
    uint32_t obj = X_ARG(0), n = X_M32(obj + 4);
    n = n ? n - 1 : 0;
    X_W32(obj + 4) = n;
    if (!n) {
        wma_slot *s = slot_of(obj);
        { static unsigned k; if (k++ < 12) XK_LOG("[wma] %08X released after %llu KB, from %08X\n", obj,
              (unsigned long long)(s ? s->bytes_out >> 10 : 0), X_M32(c->r[4])); }
        if (s && s->cut && s->w && (WMA_FIXDT() ? wma_end_v(s) : dpl_wma_finished(s->w))) g_slot_song[s->cut - 1] = 0;   /* r331: played to its end: the slot moves on (R443 (port, 11-15): ON, its end on V) */
        if (s) { xk_audio_stream_drop_pull_ctx(s->w); dpl_wma_close(s->w); memset(s, 0, sizeof *s); }   /* the mixer lets go first */
        X_W32(obj) = 0;
        xk_kfree(obj);
    }
    c->r[0] = n; X_RET(1);
}

/* XMEDIAINFO as the original fills it: fixed sizes and alignment (3), 4096 bytes a channel out */
void xv_hle_DplWmaGetInfo(xctx *c)
{
    wma_slot *s = slot_of(X_ARG(0));
    uint32_t i = X_ARG(1);
    if (i) { X_W32(i) = 3; X_W32(i + 4) = 0; X_W32(i + 8) = (s ? s->info.channels : 2) << 12; X_W32(i + 12) = 0; }
    c->r[0] = 0; X_RET(2);
}

void xv_hle_DplWmaGetStatus(xctx *c)
{
    if (X_ARG(1)) X_W32(X_ARG(1)) = slot_of(X_ARG(0)) ? XMO_STATUSF_ACCEPT_OUTPUT_DATA : 0;
    c->r[0] = 0; X_RET(2);
}

static void signal_event(uint32_t h)
{
    xk_obj *o = h ? xk_handle_get_type(h, XO_EVENT) : NULL;
    if (o) { o->u.event.signaled = 1; xk_signal_check(); }
}

/* Process(this, pInputPacket (unused: the decoder reads its own file), pOutputPacket) */
void xv_hle_DplWmaProcess(xctx *c)
{
    wma_slot *s = slot_of(X_ARG(0));
    uint32_t pkt = X_ARG(2);
    if (!pkt) { c->r[0] = 0x80070057u; X_RET(3); }               /* E_INVALIDARG */
    uint32_t buf = X_M32(pkt), max = X_M32(pkt + 4), pdone = X_M32(pkt + 8), pstatus = X_M32(pkt + 12), ev = X_M32(pkt + 16);
    if (!s) {
        if (pdone) X_W32(pdone) = 0;
        if (pstatus) X_W32(pstatus) = E_FAIL_;
        c->r[0] = 0x8000FFFFu; X_RET(3);                          /* E_UNEXPECTED, as the original when not ready */
    }
    static uint8_t *tmp_of[2]; static uint32_t cap_of[2];      /* per host thread: core 0, the tick thread (xk_on_aux) */
    const int h = xk_on_aux();
    if (max > cap_of[h]) { free(tmp_of[h]); cap_of[h] = max; tmp_of[h] = (uint8_t *)malloc(cap_of[h]); }
    uint8_t *const tmp = tmp_of[h];
    uint32_t got;
    const int fx = WMA_FIXDT();                                    /* R443 (port, 11-15): FIXED DT (see wma_end_v) */
    s->calls++;
    {   /* every 5 s: what the music path is doing (for the "music stops" reports) */
        static uint64_t last; uint64_t now = xk_os_monotonic_us();
        if (now - last > 5000000u) {
            last = now; uint32_t buffered; int eof; dpl_wma_stats(s->w, &buffered, &eof);
            XK_LOG("[wma] status: %u KB decoded ahead, eof %d, voice %d playing %d, %u Process calls, %llu KB handed out, packet max %u\n",
                   buffered >> 10, eof, s->voice, s->bound ? xk_audio_voice_playing(s->voice) : -1, s->calls,
                   (unsigned long long)(s->bytes_out >> 10), max);
        }
    }
    if (s->bound || s->calls <= 32) {
        /* pulled by the mixer (or about to be: the first packets bind it): silence for the game, empty
         * once the track has played out */
        { unsigned k; for (k = 0; k < 32 && s->bufs[k] && s->bufs[k] != buf; ++k) {} if (k < 32 && !s->bufs[k]) s->bufs[k] = buf; }
        got = (fx ? wma_end_v(s) : dpl_wma_finished(s->w)) ? 0 : max - max % (s->info.channels * 2u);   /* R443 (port, 11-15): ON, the end on V */
        if (got && tmp) { memset(tmp, 0, got); x_guest_write(buf, tmp, got); }
    } else if (fx) {
        /* R443 (port, 11-15): FIXED DT: the decoded PCM exactly (the game thread waits for the decoder); short = the track's end */
        got = tmp ? wma_read_v(s, tmp, max) : 0;
        if (got < max - max % (s->info.channels * 2u)) s->v_end = 1;
        if (got) x_guest_write(buf, tmp, got);
    } else {
        /* never bound (no mixer voice): the packets carry the music. At most 20 ms on the guest's thread:
         * the worker is several times faster than real time; behind that, silence instead of a stall. */
        got = tmp ? dpl_wma_read(s->w, tmp, max, 20) : 0;
        if (got) x_guest_write(buf, tmp, got);
    }
    s->bytes_out += got;
    if (pdone) X_W32(pdone) = got;
    if (pstatus) X_W32(pstatus) = 0;                               /* XMEDIAPACKET_STATUS_SUCCESS */
    signal_event(ev);
    if (!got) { static unsigned n; if (n++ < 16) XK_LOG("[wma] %08X: end of the track after %llu KB of PCM\n", s->obj, (unsigned long long)(s->bytes_out >> 10)); }
    c->r[0] = 0; X_RET(3);
}

void xv_hle_DplWmaDiscontinuity(xctx *c) { c->r[0] = 0; X_RET(1); }

/* R443 (port, 11-15): FIXED DT: back at the start, the track's end counts from here */
static void wma_rewound_v(wma_slot *s)
{
    if (!WMA_FIXDT()) return;
    s->v_end = 0;
    if (s->bound) xd3d_ds_voice_played(s->voice, &s->v_base);
}
void xv_hle_DplWmaFlush(xctx *c)
{
    wma_slot *s = slot_of(X_ARG(0));
    if (s) { dpl_wma_rewind(s->w); s->bytes_out = 0; wma_rewound_v(s); }
    c->r[0] = 0; X_RET(1);
}

/* Seek(this, lOffset, dwOrigin, pdwAbsolutePosition): back to the start is all the game could want of a
 * music track; anything else is logged and answered with the current position. */
void xv_hle_DplWmaSeek(xctx *c)
{
    wma_slot *s = slot_of(X_ARG(0));
    int32_t off = (int32_t)X_ARG(1);
    uint32_t origin = X_ARG(2), pabs = X_ARG(3);
    if (s && off == 0 && origin == 0) { dpl_wma_rewind(s->w); s->bytes_out = 0; wma_rewound_v(s); }
    else { static unsigned n; if (n++ < 8) XK_LOG("[wma] Seek(%d, origin %u) not supported\n", off, origin); }
    if (pabs) X_W32(pabs) = s ? (uint32_t)s->bytes_out : 0;
    c->r[0] = 0; X_RET(4);
}

/* GetLength(this, pdwLength): the decoded length in bytes */
void xv_hle_DplWmaGetLength(xctx *c)
{
    wma_slot *s = slot_of(X_ARG(0));
    if (X_ARG(1)) X_W32(X_ARG(1)) = s ? (uint32_t)((uint64_t)s->info.duration_ms * s->info.rate / 1000u) * s->info.channels * 2u : 0;
    c->r[0] = 0; X_RET(2);
}

void xv_hle_DplWmaDoWork(xctx *c) { c->r[0] = 0; X_RET(1); }

void xv_hle_DplWmaGetFileHeader(xctx *c)
{
    wma_slot *s = slot_of(X_ARG(0));
    uint32_t h = X_ARG(1);
    if (!s || !h) { c->r[0] = E_FAIL_; X_RET(2); }
    X_W32(h) = s->info.version; X_W32(h + 4) = s->info.rate; X_W32(h + 8) = s->info.channels;
    X_W32(h + 12) = s->info.duration_ms; X_W32(h + 16) = s->info.bitrate;
    c->r[0] = 0; X_RET(2);
}

/* GetFileContentDescription(this, pContentDesc): the original copies the title and author strings into
 * the caller's buffers; the game never asks. Not provided. */
void xv_hle_DplWmaGetContentDesc(xctx *c)
{
    { static unsigned n; if (n++ < 2) XK_LOG("[wma] GetFileContentDescription not provided\n"); }
    c->r[0] = 0x80004001u; X_RET(2);                               /* E_NOTIMPL */
}
