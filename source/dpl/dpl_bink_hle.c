/* dpl_bink_hle.c - the retail game's seven Bink calls, answered by FFmpeg (dpl_movie.c) instead of the
 * lifted RAD library. The profile (games/dpl_5849/profile.json, function_overrides) sends each call here:
 *
 *   BinkOpen          0x002CE370  (file handle, flags) -> HBINK        DplBinkOpen
 *   BinkWait          0x002CF800  (hbink) -> 1 while the frame isn't due  DplBinkWait
 *   BinkSetVolume     0x002CFB60  (hbink, track, volume)               DplBinkSetVolume
 *   BinkCopyToBuffer  0x002CFCF0  (hbink, dest, pitch, height, x, y, flags)  DplBinkCopyToBuffer
 *   BinkDoFrame       0x002CFD30  (hbink)                              DplBinkDoFrame
 *   BinkNextFrame     0x002D02F0  (hbink)                              DplBinkNextFrame
 *   BinkClose         0x002D0490  (hbink)                              DplBinkClose
 *
 * All stdcall. The names differ from RAD's because Xita's Halo layer already defines xv_hle_BinkOpen.
 *
 * What the retail movie player does (open 0x001D2960): it seeks the archive holding the movie to it and
 * calls BinkOpen(handle, BINKFILEHANDLE), reads the track count at +0xD0, closes it, BinkSetSoundTrack(1,
 * &track) with the track it wants when the movie has that many (0 otherwise), seeks back and opens again
 * with BINKFILEHANDLE | BINKSNDTRACK, then BinkSetVolume. (The prototype passed BINKFILEHANDLE alone and
 * always played track 0.) Per frame: BinkWait, BinkDoFrame, lock its YUY2 texture, BinkCopyToBuffer,
 * BinkNextFrame. Of the HBINK the game reads Width +0, Height +4, Frames +8, FrameNum +0xC and the track
 * count +0xD0; ours is a guest block with those and RAD's neighbouring header fields.
 *
 * BinkSetSoundSystem and BinkSetSoundTrack stay lifted: they only store globals. RAD's surface helpers are
 * reached only through a table in BINKDATA that only RAD reads.
 *
 *   DPL_BINK_MUTE=1   no movie sound */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xk.h"
#include "xk_os.h"
#include "xk_fixdt.h"   /* R443 (port, 11-15): FIXED DT: the replay clock V (weak until the package is linked) */
#include "dpl_movie.h"


#define HB_BYTES        0x400u
#define BINKSNDTRACK    0x00004000u
#define BINKFILEHANDLE  0x00800000u

/* HBINK fields (RAD's layout in this build of the library) */
#define HB_WIDTH        0x00
#define HB_HEIGHT       0x04
#define HB_FRAMES       0x08
#define HB_FRAMENUM     0x0C
#define HB_LASTFRAME    0x10
#define HB_FPS_NUM      0x14
#define HB_FPS_DEN      0x18
#define HB_OPENFLAGS    0x20
#define HB_SIZE         0x28    /* file size - 8 */
#define HB_INTFRAMES    0xCC
#define HB_TRACKS       0xD0
#define HB_SELF         0x10C

/* BinkSetSoundTrack's list (0x002CE080): the count at 0x003FD020 (at most 8), the track IDs after it */
#define RAD_TRACK_COUNT 0x003FD020u
#define RAD_TRACK_IDS   0x003FD024u

/* The game's sound manager, the object at [0x00339978]. The movie player multiplies its volumes for
 * categories 3 and 0 by 32768 for BinkSetVolume. Their getter (0x001CF530) returns the float at
 * +0x20318 + 4 * category, but only when the byte at +0x20330 says the sound system is up; otherwise
 * the constant at 0x002FCB38. */
#define DPL_SOUND_MANAGER   0x00339978u
#define DPL_SOUND_UP        0x20330u
#define DPL_SOUND_VOLUMES   0x20318u

/* R443 (port, 11-15): FIXED DT. With Recchain's virtual clock on (dpl_fixdt_hz != 0: the pad-replay mode) BinkWait
 * answers from V, the clock the guest's QueryPerformanceCounter 0x23F99F returns, read on the game thread inside the
 * guest's own call: frame k of the movie is due at V at BinkOpen + (k - 1) frame periods (733,333,333 x fps_den / fps_num
 * ticks; k counts on across loops: pass x frames + n). Not the movie's sound, not the wall clock, so an FMV takes the
 * same main-loop iterations in every run. V does move while a movie plays: the one BinkWait call (0x1CF7B0, one poll a
 * call) is made by two script nodes (0xFA900, node type 0x5C; 0x103C00, type 0x53) that poll once and return, inside
 * the main loop, which adds the fixed step every timed iteration (R440: 57-68 iterations per 5 s during the 44 s intro
 * movie). The POLL RULE (coordinator 11-15; it replaced a backstop of 256 waits on a standing V): a frame also goes on
 * its 32nd poll (FIXDT_POLLS) within one main-loop iteration - the polls of that frame since dpl_fixdt_frame_now() (Vloop,
 * V at the main loop's last advance) last changed - and the movie is timed on from there. A guest loop that polls the
 * movie with no main-loop step between (V standing still, or moving only by its QPC calls' 733 ticks each: ~40,000 polls
 * for a 25 fps frame) then shows a frame every 32 polls instead of stalling. The count is the guest's own calls, so it
 * repeats run to run. In the main loop it should not fire: the nodes run at the game's 120 Hz tick, so a fixed step makes
 * up to 2 x ceil(120 / rate) polls of one frame (8 at 1/30 S, 12 at 1/20 S); the first cut, 4 polls, fired on normal steps
 * and paced movies by polls instead of V (R442 review, wf_53df7028-656). BinkClose logs, per
 * movie, the most polls one iteration saw and the frames the rule let go ([fixdt] [bink] movie n). The movie's sound
 * plays on by itself (host pacing only: it runs dry or fills its ring when V runs slower or faster than real time). Off,
 * or without the package: dpl_movie_wait as before; the new work is the switch test. The Windows host build has no fixed
 * dt (xk_fixdt.h: always off there). */
typedef struct {
    uint8_t on;                     /* the rest belongs to the movie in this slot */
    uint32_t k, n, pass;            /* the frame the guest asked for last: k = pass x frames + n */
    uint32_t movie;                 /* its number among the movies timed on V (the close lines) */
    uint32_t ipolls, fpolls;        /* polls in this main-loop iteration; of them, the ones on frame k */
    uint32_t ipolls_max, kgoes, novloop;   /* the most in one iteration; frames the poll rule let go; polls with Vloop 0 */
    uint32_t waits, goes, rebased;  /* for the close line */
    int64_t base;                   /* V at which k = 1 is due */
    uint64_t period, v_open, v_last, vloop;   /* vloop: dpl_fixdt_frame_now() at the last poll */
} bink_fixdt;

typedef struct { uint32_t hb; dpl_movie *m; xk_obj *file; xk_file *own; bink_fixdt fx; } bink_slot;   /* own: a prototype archive (r322) */
static bink_slot s_slot[8];

#define FIXDT_TICKS 733333333ull    /* guest ticks a second (QueryPerformanceFrequency) */
#define FIXDT_POLLS 32u             /* polls of one frame in one main-loop iteration before it goes anyway (the poll rule;
                                     * above a normal step's 2 x ceil(120 / rate), far below a stall's ~40,000) */
static uint32_t s_fixdt_movies;     /* movies timed on V so far: the close lines' number */

/* ticks a frame, from the HBINK's frame rate (BinkOpen wrote it; 25 fps if unset) */
static uint64_t fixdt_period(uint32_t hb)
{
    uint64_t num = X_M32(hb + HB_FPS_NUM), den = X_M32(hb + HB_FPS_DEN), p;
    if (!num || !den) num = 25, den = 1;
    p = FIXDT_TICKS * den / num;
    return p < 1 ? 1 : p > 60 * FIXDT_TICKS ? 60 * FIXDT_TICKS : p;
}
/* the clock set so frame k is due at V = v */
static void fixdt_rebase(bink_fixdt *f, uint32_t hb, uint32_t k, uint64_t v)
{
    f->period = fixdt_period(hb);
    f->base = (int64_t)v - (int64_t)((uint64_t)(k - 1) * f->period);
}
/* BinkOpen with the switch on: frame 1 due now */
static void fixdt_open(bink_fixdt *f, uint32_t hb)
{
    static int told;
    const uint64_t v = xk_fixdt_now();
    memset(f, 0, sizeof *f);
    f->on = 1;
    f->k = f->n = 1;
    fixdt_rebase(f, hb, 1, v);
    f->v_open = f->v_last = v;
    f->vloop = xk_fixdt_frame_now();                    /* (BinkOpen's main-loop iteration) */
    f->movie = ++s_fixdt_movies;
    if (!told++) XK_LOG("[bink] FIXED DT: movie frames timed by the virtual clock (frame k due at V at BinkOpen + (k - 1) "
                        "frame periods), not by the movie's sound or the wall clock\n");
}
/* BinkWait's answer with the switch on: 1 while frame n is not due by V and this is not its 32nd poll (FIXDT_POLLS) in this main-loop
 * iteration */
static uint32_t fixdt_wait(bink_fixdt *f, uint32_t hb, uint32_t n)
{
    const uint64_t v = xk_fixdt_now(), vl = xk_fixdt_frame_now();
    uint32_t frames = X_M32(hb + HB_FRAMES), wait;
    if (!frames) frames = 1;
    if (!n) return 0;                                   /* (frame 0 is not a frame: go on) */
    if (!f->on) {                                       /* the switch came on during this movie: frame n due now */
        memset(f, 0, sizeof *f);
        f->on = 1;
        f->k = f->n = n;
        f->rebased = 1;
        f->movie = ++s_fixdt_movies;
        fixdt_rebase(f, hb, n, v);
        f->v_open = v;
        f->vloop = vl;                                  /* (this poll's main-loop iteration) */
    } else {
        uint32_t k;
        if (n < f->n) f->pass++;                        /* BinkNextFrame went back to frame 1 after the last */
        f->n = n;
        k = f->pass * frames + n;
        if (k != f->k && k != f->k + 1) {               /* the guest moved on while the switch was off */
            fixdt_rebase(f, hb, k, v);
            f->rebased++;
        }
        if (k != f->k) f->k = k, f->fpolls = 0;        /* a new frame: its own polls */
    }
    if (vl != f->vloop) {                               /* a new main-loop iteration: the counts start again */
        f->vloop = vl;
        f->ipolls = f->fpolls = 0;
    }
    if (++f->ipolls > f->ipolls_max) f->ipolls_max = f->ipolls;
    f->fpolls++;
    f->novloop += !vl;
    wait = (int64_t)v < f->base + (int64_t)((uint64_t)(f->k - 1) * f->period);
    if (wait && f->fpolls >= FIXDT_POLLS) {             /* the poll rule: go, and time the movie on from here */
        wait = 0;
        f->kgoes++;
        fixdt_rebase(f, hb, f->k, v);
    }
    f->v_last = v;
    f->waits++;
    f->goes += !wait;
    return wait;
}
/* BinkClose of a movie that was timed on V: one line (the first 32 movies); the poll rule's line always, and a [fail]
 * one when some of its polls saw no main-loop clock */
static void fixdt_close(bink_fixdt *f)
{
    static unsigned told;
    if (told < 32) {
        char again[80] = "";
        told++;
        if (f->rebased) snprintf(again, sizeof again, "; clock set again %u time(s) (the switch changed during it)", f->rebased);
        XK_LOG("[bink] fixed dt: %u waits, %u of them due; last frame %u (%u loop(s)); frame period %llu ticks; V %.3f s "
               "at the start, %.3f s at the last wait%s\n", f->waits, f->goes, f->n, f->pass,
               (unsigned long long)f->period, (double)f->v_open / FIXDT_TICKS, (double)f->v_last / FIXDT_TICKS, again);
    }
    XK_LOG("[fixdt] [bink] movie %u: max %u polls in one main-loop iteration, %u frames let go by the poll rule (%u polls)\n",
           f->movie, f->ipolls_max, f->kgoes, FIXDT_POLLS);
    if (f->novloop)
        XK_LOG("[fixdt] [fail] [bink] movie %u: %u of its polls saw no main-loop clock (dpl_fixdt_frame_now() 0: before the "
               "main loop's first step, or a package without it), so the poll rule counted them as one main-loop "
               "iteration\n", f->movie, f->novloop);
    memset(f, 0, sizeof *f);
}

/* r322 (the user's PROTOTYPE VIDEOS, dev tools' devtools_media): with dpl_video_proto on, a movie the game opens at
 * (archive Lnn, offset) that ux0:data/DPLVita/proto/mapping_fmv.tsv names plays the prototype's cut of it from the
 * prototype's own archive ux0:data/DPLVita/proto/driver4.L<nn> at its offset (the user copies the archives from their
 * own prototype disc); any other movie stays retail's. The prototype's CREDITS (a 20 s silent placeholder) is never
 * used. From the next movie on (the menu's VIDEOS row, or SETTINGS). */
int dpl_video_proto = 0;
#include "dpl_proto_files.h"                         /* port (12-24): the raw archives, or single files (DPL Vita Files) */
#define PROTO_RAW_V "ux0:data/DPLVita/proto/"
static struct { char arch[4]; uint32_t off; char parch[4]; uint32_t poff; } g_pv[96];
static int g_pv_n = -1;
static void pv_load(void)
{
    g_pv_n = 0;
    FILE *f = fopen(PROTO_RAW_V "mapping_fmv.tsv", "r");
    if (!f) { XK_LOG("[bink] prototype videos: no %smapping_fmv.tsv - retail movies\n", PROTO_RAW_V); return; }
    char line[640];
    while (fgets(line, sizeof line, f) && g_pv_n < (int)(sizeof g_pv / sizeof g_pv[0])) {
        char *col[13]; int n = 0;
        for (char *p = line, *t; n < 13 && (t = strsep(&p, "\t\r\n")) != NULL; ) col[n++] = t;
        if (n < 8 || col[2][0] != 'L' || col[6][0] != 'L' || strstr(col[0], "CREDITS")) continue;
        strncpy(g_pv[g_pv_n].arch, col[2], 3); g_pv[g_pv_n].arch[3] = 0;
        g_pv[g_pv_n].off = (uint32_t)strtoul(col[3], NULL, 0);
        strncpy(g_pv[g_pv_n].parch, col[6], 3); g_pv[g_pv_n].parch[3] = 0;
        g_pv[g_pv_n].poff = (uint32_t)strtoul(col[7], NULL, 0);
        g_pv_n++;
    }
    fclose(f);
    XK_LOG("[bink] prototype videos: %d movies mapped\n", g_pv_n);
}
/* the prototype archive for the movie at (path, pos): opened, with *poff; NULL to play retail's */
static xk_file *pv_redirect(const char *path, uint64_t pos, uint64_t *poff)
{
    if (!dpl_video_proto || !path) return NULL;
    if (g_pv_n < 0) pv_load();
    const size_t n = strlen(path);
    if (n < 3) return NULL;
    const char *a = path + n - 3;
    for (int i = 0; i < g_pv_n; ++i)
        if ((uint64_t)g_pv[i].off == pos && (a[0] == 'L' || a[0] == 'l') && !strcmp(a + 1, g_pv[i].arch + 1)) {
            char p[96]; int missing = 0; uint32_t po = 0;
            if (!dpl_proto_where(g_pv[i].parch, g_pv[i].poff, p, sizeof p, &po)) {
                XK_LOG("[bink] prototype videos: neither " PROTO_RAW_V "driver4.%s nor the single file there - retail's movie\n", g_pv[i].parch); return NULL; }
            xk_file *f = xk_os_open(p, 0, 0, 0, &missing);
            if (!f) { XK_LOG("[bink] prototype videos: %s missing - retail's movie\n", p); return NULL; }
            *poff = po;
            XK_LOG("[bink] prototype videos: %s @%llu -> %s @%u\n", path, (unsigned long long)pos, p, po);
            return f;
        }
    return NULL;
}

static bink_slot *slot_of(uint32_t hb)
{
    if (!hb) return NULL;
    for (int i = 0; i < 8; i++)
        if (s_slot[i].hb == hb) return &s_slot[i];
    return NULL;
}
static dpl_movie *ours(uint32_t hb) { bink_slot *s = slot_of(hb); return s ? s->m : NULL; }

/* BinkOpen(handle, flags) -> HBINK. The movie starts at the handle's file pointer (the game seeked it). */
void xv_hle_DplBinkOpen(xctx *c)
{
    uint32_t handle = X_ARG(0), flags = X_ARG(1), hb = 0;
    xk_obj *o = xk_handle_get(handle);
    dpl_movie_info info;
    dpl_movie *m = NULL;
    int track = 0, i;

    if (!(flags & BINKFILEHANDLE) || !o || o->type != XO_FILE || !o->u.file.f) {
        XK_LOG("[bink] BinkOpen(%08X, %08X): not an open file handle\n", handle, flags);
        c->r[0] = 0;
        X_RET(2);
    }
    if ((flags & BINKSNDTRACK) && X_M32(RAD_TRACK_COUNT)) track = (int)X_M32(RAD_TRACK_IDS);
    for (i = 0; i < 8 && s_slot[i].hb; i++)
        ;
    xk_file *own = NULL;
    if (i < 8) {
        uint64_t poff = 0;
        own = pv_redirect(o->u.file.path, o->u.file.pos, &poff);   /* r322: the prototype's cut, when the user has it */
        if (own) {
            m = dpl_movie_open(own, poff, 0, &info);   /* (the prototype's own track list: its first track) */
            if (!m) { XK_LOG("[bink] prototype videos: that movie did not open - retail's\n"); xk_os_close(own); own = NULL; }
        }
        if (!m) m = dpl_movie_open(o->u.file.f, o->u.file.pos, track, &info);
    }
    else XK_LOG("[bink] no room for another movie\n");
    if (m && (hb = xk_kalloc(HB_BYTES)) != 0) {          /* zeroed */
        X_W32(hb + HB_WIDTH) = (uint32_t)info.width;
        X_W32(hb + HB_HEIGHT) = (uint32_t)info.height;
        X_W32(hb + HB_FRAMES) = (uint32_t)info.frames;
        X_W32(hb + HB_FRAMENUM) = 1;
        X_W32(hb + HB_FPS_NUM) = (uint32_t)info.fps_num;
        X_W32(hb + HB_FPS_DEN) = (uint32_t)info.fps_den;
        X_W32(hb + HB_OPENFLAGS) = flags;
        X_W32(hb + HB_SIZE) = info.size - 8;
        X_W32(hb + HB_INTFRAMES) = (uint32_t)info.frames;
        X_W32(hb + HB_TRACKS) = (uint32_t)info.tracks;
        X_W32(hb + HB_SELF) = hb;
        xk_obj_ref(o);                                    /* the movie reads the file until BinkClose */
        s_slot[i].hb = hb;
        s_slot[i].m = m;
        s_slot[i].file = o;
        s_slot[i].own = own;
        if (xk_fixdt_on()) fixdt_open(&s_slot[i].fx, hb);   /* R443 (port, 11-15): FIXED DT, frame 1 due at V now */
    } else {
        if (m) dpl_movie_close(m);
        if (own) xk_os_close(own);
    }
    c->r[0] = hb;
    X_RET(2);
}

/* BinkWait(hbink) -> 1 while the current frame isn't due */
void xv_hle_DplBinkWait(xctx *c)
{
    uint32_t hb = X_ARG(0);
    if (xk_fixdt_on()) {                   /* R443 (port, 11-15): FIXED DT, the answer from V (above) */
        bink_slot *s = slot_of(hb);
        c->r[0] = s ? fixdt_wait(&s->fx, hb, X_M32(hb + HB_FRAMENUM)) : 0;
        X_RET(1);
    }
    dpl_movie *m = ours(hb);
    c->r[0] = m ? (uint32_t)dpl_movie_wait(m, (int)X_M32(hb + HB_FRAMENUM)) : 0;
    X_RET(1);
}

/* BinkDoFrame(hbink): decode the current frame */
void xv_hle_DplBinkDoFrame(xctx *c)
{
    uint32_t hb = X_ARG(0);
    dpl_movie *m = ours(hb);
    if (m) {
        int n = (int)X_M32(hb + HB_FRAMENUM);
        dpl_movie_goto(m, n);
        X_W32(hb + HB_LASTFRAME) = (uint32_t)n;
    }
    c->r[0] = 0;
    X_RET(1);
}

/* A host pointer to guest [a, a + n) when those pages are contiguous in g_xram, else NULL. */
static uint8_t *guest_span(uint32_t a, uint32_t n)
{
    uint32_t first = a >> 12, last = (a + n - 1) >> 12;
    for (uint32_t p = first + 1; p <= last; ++p)
        if (g_xpt[p] != g_xpt[first] + ((p - first) << 12)) return NULL;
    return (uint8_t *)X_GWN(a, n);
}

/* BinkCopyToBuffer(hbink, dest, pitch, height, x, y, flags) -> 0 (copied). Always the whole picture: the
 * dirty-rectangle mode (no 0x80000000) only saves work. */
void xv_hle_DplBinkCopyToBuffer(xctx *c)
{
    static int warned;
    static uint8_t row_buf[4096];
    uint32_t hb = X_ARG(0), dest = X_ARG(1), pitch = X_ARG(2), height = X_ARG(3);
    uint32_t x = X_ARG(4), y = X_ARG(5), type = X_ARG(6) & 0xF;
    dpl_movie *m = ours(hb);
    int w, h;

    { static unsigned n; if (n++ < 3) XK_LOG("[bink] copy to %08X pitch %u height %u at %u,%u type %u%s\n", dest, pitch, height, x, y, type,
                                           m && dpl_movie_picture(m, &w, &h) ? "" : " (no picture yet)"); }
    if (m && dest && (type == 13 || type == 14) && dpl_movie_picture(m, &w, &h)) {   /* YUY2, UYVY */
        uint32_t bytes = (uint32_t)w * 2;
        int rows = (int)height < h ? (int)height : h;
        if (bytes > sizeof row_buf) bytes = sizeof row_buf, w = (int)(sizeof row_buf / 2);
        /* On the Vita the renderer shows this texture from its own uncached planar YUV 4:2:0 buffer (the GPU
         * would read stale lines of guest RAM out from under the CPU's caches, and samples GXM's packed
         * YUYV as constant green): the decoder's planes go there as they are, no interleaving. The texture
         * is pitch / 2 texels wide and a power of two high (512 for the 480-line movies). */
        uint8_t *py = NULL, *pu = NULL, *pv = NULL;
#ifdef __vita__
        if (x == 0 && y == 0 && type == 13) {
            extern uint8_t *dpl_render_movie_planes(uint32_t guest, uint32_t w, uint32_t h, uint8_t **u, uint8_t **v);
            uint32_t lines = 1;
            while (lines < (uint32_t)rows) lines <<= 1;
            py = dpl_render_movie_planes(dest, pitch / 2, lines, &pu, &pv);
        }
#endif
        if (py) {
            dpl_movie_copy_planes(m, py, (int)(pitch / 2), pu, pv, (int)(pitch / 4), rows);
            { static unsigned n; if (n++ % 50 == 0 && n < 400) { uint32_t sy = 0, su = 0; for (unsigned i = 0; i < 512u * 64; ++i) sy += py[512u * 200 + i];
                for (unsigned i = 0; i < 256u * 32; ++i) su += pu[256u * 100 + i];
                XK_LOG("[bink] planes at %p: Y rows 200..263 average %u, U rows 100..131 average %u (frame %d)\n", py, sy / (512u * 64), su / (256u * 32), (int)X_M32(hb + 0x0C)); } }
        } else {
            for (int row = 0; row < rows; row++) {
                uint32_t a = dest + (uint32_t)(row + (int)y) * pitch + x * 2;
                uint8_t *d = guest_span(a, bytes);
                if (d) dpl_movie_row_422(m, row, d, type == 14);
                else { dpl_movie_row_422(m, row, row_buf, type == 14); x_guest_write(a, row_buf, bytes); }
            }
        }
#if defined(__arm__)
        __asm__ volatile("dsb sy" ::: "memory");      /* the stores before the draw that shows them */
#endif
    } else if (m && dest && !(type == 13 || type == 14) && !warned++) {
        XK_LOG("[bink] copy to surface type %u not supported\n", type);
    }
    c->r[0] = 0;
    X_RET(7);
}

/* BinkNextFrame(hbink): on to the next frame; after the last, frame 1 */
void xv_hle_DplBinkNextFrame(xctx *c)
{
    uint32_t hb = X_ARG(0);
    if (ours(hb)) {
        uint32_t n = X_M32(hb + HB_FRAMENUM);
        X_W32(hb + HB_FRAMENUM) = n >= X_M32(hb + HB_FRAMES) ? 1 : n + 1;
    }
    X_RET(1);
}

/* BinkSetVolume(hbink, track, volume): 32768 is full volume. Movie sound has its own output, so when the
 * game's sound system is down its verdict (the getter's fallback) is ignored: the volume is computed as the
 * movie player would with the sound system up, from the stored category volumes, or full if those were
 * never set. */
void xv_hle_DplBinkSetVolume(xctx *c)
{
    uint32_t hb = X_ARG(0);
    int volume = (int)X_ARG(2);
    dpl_movie *m = ours(hb);
    uint32_t mgr = X_M32(DPL_SOUND_MANAGER);
    if (m) {
        if (mgr && !X_M8(mgr + DPL_SOUND_UP)) {
            float v = X_MF32(mgr + DPL_SOUND_VOLUMES + 3 * 4) * X_MF32(mgr + DPL_SOUND_VOLUMES);
            int was = volume;
            volume = (v > 0.0f && v <= 1.0f) ? (int)(v * 32768.0f) : 32768;
            XK_LOG("[bink] the game's sound system is down (it asked for volume %d); playing at %d\n", was, volume);
        }
        dpl_movie_set_volume(m, volume);
    }
    c->r[0] = 0;
    X_RET(3);
}

/* BinkClose(hbink) */
void xv_hle_DplBinkClose(xctx *c)
{
    uint32_t hb = X_ARG(0);
    bink_slot *s = slot_of(hb);
    if (s) {
        if (s->fx.on) fixdt_close(&s->fx);   /* R443 (port, 11-15): FIXED DT */
        dpl_movie_close(s->m);
        if (s->own) { xk_os_close(s->own); s->own = NULL; }
        xk_obj_deref(s->file);
        s->hb = 0;
        s->m = NULL;
        s->file = NULL;
        xk_kfree(hb);
    }
    X_RET(1);
}
